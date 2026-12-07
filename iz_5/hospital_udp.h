/*
 * hospital_udp.h — общий протокол UDP-взаимодействия и слой надёжности (ARQ).
 *
 * ФОРМАТ ДАТАГРАММЫ (текстовый, одна строка):
 *   HS1 <seq> <ack> <sid> <TYPE> [аргументы...]
 *
 *   seq — порядковый номер сообщения отправителя.
 *         seq == 0  =>  сообщение НЕНАДЁЖНОЕ (телеметрия/HB), ACK не требуется.
 *         seq >= 1  =>  сообщение НАДЁЖНОЕ, требует подтверждения.
 *   ack — попутное подтверждение: наибольший непрерывно принятый seq от пира.
 *   sid — идентификатор сессии, выдаваемый сервером (0 в первом HELLO).
 *
 * НАДЁЖНОСТЬ: stop-and-wait на проводе + очередь передатчика.
 * Ретрансмитится только самый старый неподтверждённый кадр, поэтому
 * получатель видит сообщения строго по порядку, и дедупликация
 * сводится к сравнению seq == rx_expect.
 */
#ifndef HOSPITAL_UDP_H
#define HOSPITAL_UDP_H

#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <poll.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

#define MAXLINE     1200
#define MAXPAY      1000
#define SPEC_COUNT  3

#define TXQ         16      /* очередь неподтверждённых сообщений на сессию */
#define RTO_MS      250     /* таймаут ретрансмита */
#define MAXTRY      14      /* попыток до признания пира мёртвым (~3.5 с)   */
#define HB_MS       300     /* период heartbeat клиента                     */
#define SESS_TO_MS  2500    /* таймаут неактивности сессии на сервере       */
#define SNAP_MS     500     /* период рассылки SNAPSHOT мониторам           */

/* Роли клиентов */
enum { R_NONE = 0, R_PATIENT = 1, R_DOCTOR = 2, R_MONITOR = 3 };
/* Профили специалистов */
enum { SPEC_DENTIST = 0, SPEC_SURGEON = 1, SPEC_THERAPIST = 2 };

static const char *SPEC_NAME[SPEC_COUNT] = {"Стоматолог", "Хирург", "Терапевт"};

/* ---------- параметры эмуляции ненадёжности сети ---------- */
static int g_loss = 0;   /* процент теряемых датаграмм */
static int g_dup  = 0;   /* процент дублируемых датаграмм */

/* ---------- монотонное время в миллисекундах ---------- */
static inline double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

/* ---------- журнал: только системные вызовы write() ---------- */
static int    g_logfd = -1;
static double g_t0    = 0;

static inline void logmsg(const char *fmt, ...) {
    char ts[40], pay[MAXPAY], out[MAXLINE + 64];
    snprintf(ts, sizeof ts, "[%8.3f] ", (now_ms() - g_t0) / 1000.0);
    va_list ap; va_start(ap, fmt);
    vsnprintf(pay, sizeof pay, fmt, ap);
    va_end(ap);
    int n = snprintf(out, sizeof out, "%s%s", ts, pay);
    if (n > 0) {
        ssize_t w = write(STDOUT_FILENO, out, (size_t)n); (void)w;
        if (g_logfd >= 0) { w = write(g_logfd, out, (size_t)n); (void)w; }
    }
}

/* ---------- отправка датаграммы с эмуляцией потери/дубля ---------- */
static inline int udp_send(int fd, const struct sockaddr_in *to,
                           const char *buf, size_t len) {
    if (g_loss && (rand() % 100) < g_loss) return 0;      /* «потеряли» */
    ssize_t n = sendto(fd, buf, len, 0,
                       (const struct sockaddr *)to, sizeof(*to));
    if (n < 0) return -1;
    if (g_dup && (rand() % 100) < g_dup)                  /* «продублировали» */
        sendto(fd, buf, len, 0, (const struct sockaddr *)to, sizeof(*to));
    return 0;
}

/* ---------- форматирование заголовка протокола ---------- */
static inline int fmt_msg(char *out, size_t cap, uint32_t seq, uint32_t ack,
                          uint32_t sid, const char *fmt, ...) {
    char pay[MAXPAY];
    va_list ap; va_start(ap, fmt);
    vsnprintf(pay, sizeof pay, fmt, ap);
    va_end(ap);
    return snprintf(out, cap, "HS1 %u %u %u %s",
                    (unsigned)seq, (unsigned)ack, (unsigned)sid, pay);
}

/* ---------- разобранное сообщение ---------- */
typedef struct {
    uint32_t seq, ack, sid;
    char     type[32];
    char    *rest;          /* остаток строки после TYPE */
} Msg;

/* Разбор на месте (модифицирует buf). 0 — успех, -1 — брак. */
static inline int parse_msg(char *buf, Msg *m) {
    if (strncmp(buf, "HS1 ", 4) != 0) return -1;
    char *p = buf + 4, *tok[4];
    for (int i = 0; i < 4; ++i) {
        tok[i] = p;
        char *sp = strchr(p, ' ');
        if (sp) { *sp = '\0'; p = sp + 1; }
        else if (i < 3) return -1;
        else p = strchr(p, '\0');
    }
    m->seq = (uint32_t)strtoul(tok[0], NULL, 10);
    m->ack = (uint32_t)strtoul(tok[1], NULL, 10);
    m->sid = (uint32_t)strtoul(tok[2], NULL, 10);
    snprintf(m->type, sizeof m->type, "%s", tok[3]);
    m->rest = p;
    return 0;
}

/* ==================== КАНАЛ НАДЁЖНОСТИ ==================== */
typedef struct {
    uint32_t seq;
    char     text[MAXLINE];
    double   last;      /* время последней отправки */
    int      tries;
} TxItem;

typedef struct {
    TxItem   q[TXQ];
    int      qn;
    uint32_t tx_next;    /* следующий выдаваемый seq */
    uint32_t rx_expect;  /* следующий ожидаемый seq от пира */
} Chan;

static inline void chan_init(Chan *c) {
    memset(c, 0, sizeof *c);
    c->tx_next = 1;
    c->rx_expect = 1;
}

/* Попутный ACK: наибольший непрерывно принятый seq */
static inline uint32_t chan_ackno(const Chan *c) {
    return c->rx_expect ? c->rx_expect - 1 : 0;
}

/* Поставить надёжное сообщение в очередь и сразу отправить */
static inline int chan_send(Chan *c, int fd, const struct sockaddr_in *to,
                            uint32_t sid, const char *fmt, ...) {
    if (c->qn >= TXQ) return -1;                 /* очередь переполнена */
    char text[MAXLINE];
    va_list ap; va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);

    TxItem *it = &c->q[c->qn++];
    it->seq   = c->tx_next++;
    it->last  = now_ms();
    it->tries = 1;
    snprintf(it->text, sizeof it->text, "%s", text);

    char buf[MAXLINE];
    int n = fmt_msg(buf, sizeof buf, it->seq, chan_ackno(c), sid, "%s", text);
    return udp_send(fd, to, buf, (size_t)n);
}

/* Явный ACK (ненадёжный, seq=0) */
static inline void chan_ack(Chan *c, int fd, const struct sockaddr_in *to,
                            uint32_t sid) {
    char buf[MAXLINE];
    int n = fmt_msg(buf, sizeof buf, 0, chan_ackno(c), sid, "ACK");
    udp_send(fd, to, buf, (size_t)n);
}

/* Обработка попутного ACK: удалить всё подтверждённое */
static inline void chan_on_ack(Chan *c, uint32_t ack) {
    int keep = 0;
    for (int i = 0; i < c->qn; ++i)
        if (c->q[i].seq > ack) c->q[keep++] = c->q[i];
    c->qn = keep;
}

/* Приём надёжного сообщения: 1 — новое, 0 — дубликат/не по порядку */
static inline int chan_on_rx(Chan *c, uint32_t seq) {
    if (seq == c->rx_expect) { c->rx_expect++; return 1; }
    return 0;
}

/* Таймер: ретрансмит старейшего кадра. -1 — пир признан мёртвым */
static inline int chan_tick(Chan *c, int fd, const struct sockaddr_in *to,
                            uint32_t sid, double now) {
    if (c->qn == 0) return 0;
    TxItem *it = &c->q[0];
    if (now - it->last >= RTO_MS) {
        if (it->tries >= MAXTRY) return -1;
        it->tries++;
        it->last = now;
        char buf[MAXLINE];
        int n = fmt_msg(buf, sizeof buf, it->seq, chan_ackno(c), sid, "%s", it->text);
        udp_send(fd, to, buf, (size_t)n);
    }
    return 0;
}

/* Ненадёжная отправка (телеметрия, heartbeat) */
static inline void send_unrel(int fd, const struct sockaddr_in *to,
                             uint32_t ack, uint32_t sid, const char *fmt, ...) {
    char pay[MAXPAY], buf[MAXLINE];
    va_list ap; va_start(ap, fmt);
    vsnprintf(pay, sizeof pay, fmt, ap);
    va_end(ap);
    int n = fmt_msg(buf, sizeof buf, 0, ack, sid, "%s", pay);
    udp_send(fd, to, buf, (size_t)n);
}

/* ==================== СОКЕТЫ ==================== */
static inline int set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    return fl < 0 ? -1 : fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static inline int udp_bind(int port) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family      = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);   /* доступен из сети */
    a.sin_port        = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) { close(fd); return -1; }
    set_nonblock(fd);
    return fd;
}

static inline int resolve_host(const char *host, int port,
                               struct sockaddr_in *out) {
    char ps[16];
    snprintf(ps, sizeof ps, "%d", port);
    struct addrinfo h, *r = NULL;
    memset(&h, 0, sizeof h);
    h.ai_family   = AF_INET;
    h.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(host, ps, &h, &r) != 0) return -1;
    memcpy(out, r->ai_addr, sizeof *out);
    freeaddrinfo(r);
    return 0;
}

static inline int addr_eq(const struct sockaddr_in *a,
                          const struct sockaddr_in *b) {
    return a->sin_port == b->sin_port &&
           a->sin_addr.s_addr == b->sin_addr.s_addr;
}

/* Разбор общих аргументов эмуляции сети */
static inline void parse_net_args(int argc, char **argv) {
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--loss") && i + 1 < argc) g_loss = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--dup") && i + 1 < argc) g_dup = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--seed") && i + 1 < argc) srand((unsigned)atoi(argv[++i]));
    }
    if (g_loss < 0) g_loss = 0; if (g_loss > 90) g_loss = 90;
    if (g_dup  < 0) g_dup  = 0; if (g_dup  > 90) g_dup  = 90;
}

#endif /* HOSPITAL_UDP_H */