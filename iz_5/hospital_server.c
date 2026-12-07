/*
 * hospital_server.c — UDP-сервер больницы (вариант 11).
 *
 * Единственный владелец состояния модели: очереди, конечные автоматы
 * пациентов, занятость врачей, статистика. Гарантирует все инварианты.
 *
 * Архитектура: ОДНОПОТОЧНЫЙ event-loop на poll().
 *   poll() слушает UDP-сокет И stdin (интерактивная консоль администратора).
 *   Отсутствие потоков => отсутствие мьютексов => отсутствие гонок.
 *
 * Компиляция: gcc -std=c99 -Wall -Wextra -o hospital_server hospital_server.c
 * Запуск: ./hospital_server --port 5555 --patients 10 --duty 2 --loss 15
 * Консоль: help | stat | list | drop <sid> | stop
 */
#include "hospital_udp.h"

#define MAXP     256
#define MAXDUTY  8
#define PERSPEC  4
#define MAXSPEC  (SPEC_COUNT * PERSPEC)
#define MAXSESS  320
#define MAXMON   32

/* ---------- конечный автомат пациента ---------- */
typedef enum {
    P_WAIT_PRIM = 0,   /* в очереди к дежурному            */
    P_IN_EXAM,         /* на первичном осмотре             */
    P_WAIT_SPEC,       /* в очереди к специалисту          */
    P_IN_TREAT,        /* на лечении                       */
    P_DONE             /* выписан                          */
} PState;

static const char *PSTATE_NAME[] =
    {"ожид_дежурного", "осмотр", "ожид_специалиста", "лечение", "выписан"};

typedef struct {
    int    used;
    int    tag;             /* внешний идентификатор от клиента (для resume) */
    PState st;
    int    urgent, exam_ms, treat_ms, spec;
    int    sess;            /* индекс сессии или -1 (отключён)               */
    int    doc;             /* индекс слота врача, обслуживающего пациента   */
    int    pending;         /* уведомление, ждущее переподключения: 0/1/2/3  */
    double t_arrive, t_done;
} Patient;

typedef struct {
    int kind;               /* 0 = дежурный, 1 = специалист */
    int type, num;
    int sess;               /* -1 = слот свободен */
    int busy_pid;           /* -1 = врач не занят */
} DocSlot;

typedef struct {
    int used;
    struct sockaddr_in addr;
    uint32_t sid;
    int    role;
    int    ref;             /* индекс пациента / слота врача / монитора */
    Chan   ch;
    double last_seen;
} Session;

/* ---------- состояние модели ---------- */
static Patient patients[MAXP];
static DocSlot duty[MAXDUTY], spec[MAXSPEC];
static Session sess[MAXSESS];
static int     mon_used[MAXMON];

static int q_prim[MAXP], q_prim_n;
static int q_spec[SPEC_COUNT][MAXP], q_spec_n[SPEC_COUNT];

static int duty_count = 2, per_spec = 1, target = 10;
static int arrived, discharged, detached_now, retrans_total;
static double max_time_s = 180.0;
static uint32_t sid_next = 1000;

static int sfd = -1;
static volatile sig_atomic_t running = 1;
static double t_start, t_last_snap;

/* ==================== ОЧЕРЕДИ ==================== */
static void qp_push(int pi, int urgent) {
    if (q_prim_n >= MAXP) return;
    int at = q_prim_n;
    if (urgent) at = 0;                       /* срочные — в начало */
    for (int i = q_prim_n; i > at; --i) q_prim[i] = q_prim[i - 1];
    q_prim[at] = pi; q_prim_n++;
}
static void qp_front(int pi) {
    if (q_prim_n >= MAXP) return;
    for (int i = q_prim_n; i > 0; --i) q_prim[i] = q_prim[i - 1];
    q_prim[0] = pi; q_prim_n++;
}
static int qp_pop(void) {
    if (!q_prim_n) return -1;
    int v = q_prim[0];
    for (int i = 0; i < q_prim_n - 1; ++i) q_prim[i] = q_prim[i + 1];
    q_prim_n--; return v;
}
static void qs_push(int s, int pi) {
    if (q_spec_n[s] >= MAXP) return;
    q_spec[s][q_spec_n[s]++] = pi;
}
static void qs_front(int s, int pi) {
    if (q_spec_n[s] >= MAXP) return;
    for (int i = q_spec_n[s]; i > 0; --i) q_spec[s][i] = q_spec[s][i - 1];
    q_spec[s][0] = pi; q_spec_n[s]++;
}
static int qs_pop(int s) {
    if (!q_spec_n[s]) return -1;
    int v = q_spec[s][0];
    for (int i = 0; i < q_spec_n[s] - 1; ++i) q_spec[s][i] = q_spec[s][i + 1];
    q_spec_n[s]--; return v;
}

/* ==================== ТЕЛЕМЕТРИЯ ==================== */
/* Событие всем мониторам. НЕНАДЁЖНО: потеря компенсируется SNAPSHOT. */
static void event(const char *fmt, ...) {
    char pay[MAXPAY];
    va_list ap; va_start(ap, fmt);
    vsnprintf(pay, sizeof pay, fmt, ap);
    va_end(ap);
    logmsg("%s\n", pay);
    for (int i = 0; i < MAXSESS; ++i)
        if (sess[i].used && sess[i].role == R_MONITOR)
            send_unrel(sfd, &sess[i].addr, chan_ackno(&sess[i].ch),
                       sess[i].sid, "EVENT %s", pay);
}

static void build_snapshot(char *out, size_t cap) {
    char ds[256] = "", ss[384] = "";
    size_t dl = 0, sl = 0;
    for (int i = 0; i < duty_count; ++i)
        dl += (size_t)snprintf(ds + dl, sizeof ds - dl, "%sD%d:%s", i ? "," : "", i,
            duty[i].sess < 0 ? "off" : (duty[i].busy_pid >= 0 ? "busy" : "free"));
    for (int i = 0; i < SPEC_COUNT * per_spec; ++i)
        sl += (size_t)snprintf(ss + sl, sizeof ss - sl, "%s%s%d:%s", i ? "," : "",
            SPEC_NAME[spec[i].type], spec[i].num,
            spec[i].sess < 0 ? "off" : (spec[i].busy_pid >= 0 ? "busy" : "free"));
    int nmon = 0;
    for (int i = 0; i < MAXSESS; ++i)
        if (sess[i].used && sess[i].role == R_MONITOR) nmon++;
    snprintf(out, cap,
        "SNAPSHOT prim=%d s0=%d s1=%d s2=%d duty=%s spec=%s "
        "arrived=%d discharged=%d detached=%d target=%d monitors=%d retx=%d",
        q_prim_n, q_spec_n[0], q_spec_n[1], q_spec_n[2], ds, ss,
        arrived, discharged, detached_now, target, nmon, retrans_total);
}

/* ==================== УВЕДОМЛЕНИЯ ПАЦИЕНТУ ==================== */
/* kind: 1 = QUEUED, 2 = REFERRAL, 3 = DISCHARGED */
static void notify_patient(int pi, int kind) {
    Patient *p = &patients[pi];
    if (p->sess < 0) { p->pending = kind; return; }   /* отключён — сохраним */
    Session *s = &sess[p->sess];
    if (kind == 1) chan_send(&s->ch, sfd, &s->addr, s->sid, "QUEUED %d", pi);
    if (kind == 2) chan_send(&s->ch, sfd, &s->addr, s->sid, "REFERRAL %d %d", pi, p->spec);
    if (kind == 3) chan_send(&s->ch, sfd, &s->addr, s->sid, "DISCHARGED %d", pi);
    p->pending = 0;
}

/* ==================== НАЗНАЧЕНИЕ ВРАЧУ (push-модель) ==================== */
static void try_assign_doc(int di) {
    DocSlot *slot;
    int is_duty;
    if (di < MAXDUTY) {
        if (di >= duty_count) return;
        slot = &duty[di]; is_duty = 1;
    } else {
        int si = di - MAXDUTY;
        if (si < 0 || si >= SPEC_COUNT * per_spec) return;
        slot = &spec[si]; is_duty = 0;
        if (slot->type < 0) return;               /* неактивный слот */
    }
    if (slot->sess < 0 || slot->busy_pid >= 0) return;

    int pi = is_duty ? qp_pop() : qs_pop(slot->type);
    if (pi < 0) return;

    Patient *p = &patients[pi];
    slot->busy_pid = pi;
    p->doc = di;
    p->st  = is_duty ? P_IN_EXAM : P_IN_TREAT;

    Session *s = &sess[slot->sess];
    if (is_duty)
        chan_send(&s->ch, sfd, &s->addr, s->sid, "ASSIGN_EXAM %d %d %d",
                  pi, p->exam_ms, p->urgent);
    else
        chan_send(&s->ch, sfd, &s->addr, s->sid, "ASSIGN_TREAT %d %d %d",
                  pi, p->treat_ms, slot->type);

    event("%s %d начал %s пациента %d (%d мс)",
          is_duty ? "Дежурный врач" : SPEC_NAME[slot->type], slot->num,
          is_duty ? "осмотр" : "лечение", pi,
          is_duty ? p->exam_ms : p->treat_ms);
}

static void try_assign_all(void) {
    for (int i = 0; i < duty_count; ++i) try_assign_doc(i);
    for (int i = 0; i < SPEC_COUNT * per_spec; ++i) try_assign_doc(MAXDUTY + i);
}

/* ==================== СЕССИИ ==================== */
static int sess_find(const struct sockaddr_in *a) {
    for (int i = 0; i < MAXSESS; ++i)
        if (sess[i].used && addr_eq(&sess[i].addr, a)) return i;
    return -1;
}

static void recount_detached(void) {
    detached_now = 0;
    for (int i = 0; i < MAXP; ++i)
        if (patients[i].used && patients[i].st != P_DONE && patients[i].sess < 0)
            detached_now++;
}

/* Освобождение сессии: корректная реакция на «исчезновение» клиента */
static void drop_session(int si, const char *why) {
    Session *s = &sess[si];
    if (!s->used) return;
    if (s->role == R_NONE || s->ref < 0) { s->used = 0; return; }  /* HELLO отклонён */

    if (s->role == R_DOCTOR) {
        int di = s->ref;
        DocSlot *slot = di < MAXDUTY ? &duty[di] : &spec[di - MAXDUTY];
        const char *nm = di < MAXDUTY ? "Дежурный врач" : SPEC_NAME[slot->type];
        int returned = -1;
        if (slot->busy_pid >= 0) {
            int pi = slot->busy_pid;
            Patient *p = &patients[pi];
            /* ИНВАРИАНТ: пациент возвращается в начало своей очереди */
            if (p->st == P_IN_EXAM)  { p->st = P_WAIT_PRIM; qp_front(pi); }
            if (p->st == P_IN_TREAT) { p->st = P_WAIT_SPEC; qs_front(p->spec, pi); }
            p->doc = -1;
            returned = pi;
            slot->busy_pid = -1;
        }
        slot->sess = -1;
        if (returned >= 0)
            event("%s %d ОТКЛЮЧЁН (%s): пациент %d возвращён в начало очереди",
                  nm, slot->num, why, returned);
        else
            event("%s %d отключён (%s)", nm, slot->num, why);
    }
    else if (s->role == R_PATIENT) {
        int pi = s->ref;
        patients[pi].sess = -1;
        if (patients[pi].st == P_DONE) {
            event("Пациент %d завершил сеанс (выписан), сессия закрыта", pi);
        } else {
            /* Пациент НЕ покидает очередь самовольно — остаётся в модели */
            event("Пациент %d отключён (%s), остаётся в модели (состояние: %s)",
                  pi, why, PSTATE_NAME[patients[pi].st]);
        }
    }
    else if (s->role == R_MONITOR) {
        mon_used[s->ref] = 0;
        event("Монитор #%d отключён (%s)", s->ref, why);
    }

    s->used = 0;
    recount_detached();
    try_assign_all();
}

static int sess_alloc(const struct sockaddr_in *a, int role, int ref) {
    for (int i = 0; i < MAXSESS; ++i)
        if (!sess[i].used) {
            Session *s = &sess[i];
            s->used = 1; s->addr = *a; s->sid = sid_next++;
            s->role = role; s->ref = ref;
            chan_init(&s->ch);
            s->last_seen = now_ms();
            return i;
        }
    return -1;
}

/* ==================== ОБРАБОТКА HELLO ==================== */
static void handle_hello(int si, Msg *m, const struct sockaddr_in *from) {
    Session *s = &sess[si];
    char role[24] = "";
    int  a1 = 0, a2 = 0;
    sscanf(m->rest, "%23s %d %d", role, &a1, &a2);

    if (!strcmp(role, "PATIENT")) {
        int tag = a1, pi = -1, resumed = 0;
        for (int i = 0; i < MAXP; ++i)
            if (patients[i].used && patients[i].tag == tag) { pi = i; resumed = 1; break; }
        if (pi < 0) {
            for (int i = 0; i < MAXP; ++i)
                if (!patients[i].used) {
                    pi = i;
                    memset(&patients[i], 0, sizeof(Patient));
                    patients[i].used = 1;
                    patients[i].tag  = tag;
                    patients[i].st   = P_WAIT_PRIM;
                    patients[i].sess = -1;
                    patients[i].doc  = -1;
                    break;
                }
        }
        if (pi < 0) { send_unrel(sfd, from, 0, s->sid, "REJECT no_slots"); return; }

        s->role = R_PATIENT; s->ref = pi;
        patients[pi].sess = si;
        Patient *p = &patients[pi];
        chan_send(&s->ch, sfd, from, s->sid, "WELCOME PATIENT %d %d %d",
                  pi, (int)p->st, resumed);
        if (resumed) {
            event("Пациент %d ПЕРЕПОДКЛЮЧИЛСЯ (tag=%d), состояние: %s",
                  pi, tag, PSTATE_NAME[p->st]);
            if (p->pending) notify_patient(pi, p->pending);
        }
    }
    else if (!strcmp(role, "DOCTOR")) {
        /* a1: kind (0 duty / 1 spec), a2: type*100+num — упаковка в 2 числа */
        int kind = a1, type = a2 / 100, num = a2 % 100;
        int di = -1;
        if (kind == 0) { if (num >= 0 && num < duty_count) di = num; }
        else if (type >= 0 && type < SPEC_COUNT && num >= 0 && num < per_spec)
            di = MAXDUTY + type * per_spec + num;

        if (di < 0) { send_unrel(sfd, from, 0, s->sid, "REJECT bad_slot"); return; }
        DocSlot *slot = di < MAXDUTY ? &duty[di] : &spec[di - MAXDUTY];
        if (slot->sess >= 0) {
            /* ИНВАРИАНТ: один слот — один врач. Ждём истечения старой сессии. */
            send_unrel(sfd, from, 0, s->sid, "REJECT slot_busy");
            return;
        }
        slot->sess = si; slot->busy_pid = -1;
        s->role = R_DOCTOR; s->ref = di;
        chan_send(&s->ch, sfd, from, s->sid, "WELCOME DOCTOR %d", di);
        event("%s %d подключился и готов к работе",
              kind == 0 ? "Дежурный врач" : SPEC_NAME[type], num);
        try_assign_doc(di);
    }
    else if (!strcmp(role, "MONITOR")) {
        int mi = -1;
        for (int i = 0; i < MAXMON; ++i) if (!mon_used[i]) { mi = i; break; }
        if (mi < 0) { send_unrel(sfd, from, 0, s->sid, "REJECT monitor_limit"); return; }
        mon_used[mi] = 1;
        s->role = R_MONITOR; s->ref = mi;
        chan_send(&s->ch, sfd, from, s->sid, "WELCOME MONITOR %d", mi);
        char snap[MAXLINE];
        build_snapshot(snap, sizeof snap);
        send_unrel(sfd, from, 0, s->sid, "%s", snap);
        event("Монитор #%d подключился", mi);
    }
    else {
        send_unrel(sfd, from, 0, s->sid, "REJECT unknown_role");
    }
    recount_detached();
}

/* ==================== ОБРАБОТКА СООБЩЕНИЙ ==================== */
static void apply_msg(int si, Msg *m) {
    Session *s = &sess[si];
    if (!strcmp(m->type, "HELLO")) { handle_hello(si, m, &s->addr); return; }
    /* все остальные сообщения требуют успешно назначенной роли */
    if (s->role == R_NONE || s->ref < 0) return;

    if (!strcmp(m->type, "HB")) {           /* heartbeat — отвечаем тем же */
        send_unrel(sfd, &s->addr, chan_ackno(&s->ch), s->sid, "HB");
        return;
    }
    if (!strcmp(m->type, "ACK")) return;    /* попутный ACK уже обработан */
    if (!strcmp(m->type, "BYE")) { drop_session(si, "корректный BYE"); return; }

    /* --- пациент сообщает о поступлении --- */
    if (!strcmp(m->type, "ARRIVE") && s->role == R_PATIENT) {
        int pi = s->ref;
        Patient *p = &patients[pi];
        if (p->t_arrive > 0) return;        /* уже зарегистрирован (дубль) */
        int u = 0, e = 0, t = 0;
        sscanf(m->rest, "%d %d %d", &u, &e, &t);
        if (e < 20) e = 20; if (e > 5000) e = 5000;
        if (t < 20) t = 20; if (t > 5000) t = 5000;
        p->urgent   = u ? 1 : 0;
        p->exam_ms  = e;
        p->treat_ms = t;
        p->spec     = rand() % SPEC_COUNT;  /* распределение заболеваний */
        p->st       = P_WAIT_PRIM;
        p->t_arrive = now_ms();
        arrived++;
        qp_push(pi, p->urgent);
        event("Пациент %d поступил%s, очередь к дежурным (позиция %d)",
              pi, p->urgent ? " [СРОЧНЫЙ]" : "", q_prim_n);
        notify_patient(pi, 1);
        try_assign_all();
        return;
    }

    /* --- дежурный завершил первичный осмотр --- */
    if (!strcmp(m->type, "EXAM_DONE") && s->role == R_DOCTOR) {
        int di = s->ref;
        DocSlot *slot = di < MAXDUTY ? &duty[di] : &spec[di - MAXDUTY];
        int pi = atoi(m->rest);
        if (slot->busy_pid != pi || di >= MAXDUTY) return;   /* защита инварианта */
        slot->busy_pid = -1;
        Patient *p = &patients[pi];
        p->doc = -1;
        p->st  = P_WAIT_SPEC;
        qs_push(p->spec, pi);
        event("Дежурный врач %d завершил осмотр пациента %d -> направление к %s (очередь %d)",
              slot->num, pi, SPEC_NAME[p->spec], q_spec_n[p->spec]);
        notify_patient(pi, 2);
        try_assign_all();
        return;
    }

    /* --- специалист завершил лечение --- */
    if (!strcmp(m->type, "TREAT_DONE") && s->role == R_DOCTOR) {
        int di = s->ref;
        DocSlot *slot = di < MAXDUTY ? &duty[di] : &spec[di - MAXDUTY];
        int pi = atoi(m->rest);
        if (slot->busy_pid != pi || di < MAXDUTY) return;
        slot->busy_pid = -1;
        Patient *p = &patients[pi];
        p->doc   = -1;
        p->st    = P_DONE;
        p->t_done = now_ms();
        discharged++;
        event("%s %d завершил лечение пациента %d — ВЫПИСАН (%d/%d)",
              SPEC_NAME[slot->type], slot->num, pi, discharged, target);
        notify_patient(pi, 3);
        recount_detached();
        try_assign_all();
        return;
    }
}

/* ==================== ПРИЁМ ДАТАГРАММ ==================== */
static void handle_dgram(double now) {
    for (int guard = 0; guard < 128; ++guard) {
        char buf[MAXLINE + 1];
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        ssize_t n = recvfrom(sfd, buf, MAXLINE, 0,
                             (struct sockaddr *)&from, &fl);
        if (n <= 0) return;
        buf[n] = '\0';
        /* отсекаем перевод строки, если есть */
        char *nl = strchr(buf, '\n'); if (nl) *nl = '\0';

        Msg m;
        if (parse_msg(buf, &m) != 0) continue;

        int si = sess_find(&from);

        if (si < 0) {
            /* Новая сессия допустима только по HELLO */
            if (strcmp(m.type, "HELLO") != 0) continue;
            si = sess_alloc(&from, R_NONE, -1);
            if (si < 0) continue;
            sess[si].ch.rx_expect = m.seq;   /* HELLO — первое сообщение */
        }

        Session *s = &sess[si];
        s->last_seen = now;

        /* Попутное подтверждение */
        chan_on_ack(&s->ch, m.ack);

        if (m.seq != 0) {
            int fresh = chan_on_rx(&s->ch, m.seq);
            chan_ack(&s->ch, sfd, &from, s->sid);
            if (!fresh) { retrans_total++; continue; }   /* дубликат — не применяем */
            if (m.sid != s->sid && strcmp(m.type, "HELLO") != 0) continue;
            apply_msg(si, &m);
        } else {
            apply_msg(si, &m);
        }
    }
}

/* ==================== ТАЙМЕРЫ ==================== */
static void tick_all(double now) {
    for (int i = 0; i < MAXSESS; ++i) {
        if (!sess[i].used) continue;
        if (chan_tick(&sess[i].ch, sfd, &sess[i].addr, sess[i].sid, now) < 0) {
            drop_session(i, "исчерпаны ретрансмиты");
            continue;
        }
        if (now - sess[i].last_seen > SESS_TO_MS) {
            drop_session(i, "таймаут heartbeat");
            continue;
        }
    }
    if (now - t_last_snap >= SNAP_MS) {
        t_last_snap = now;
        char snap[MAXLINE];
        build_snapshot(snap, sizeof snap);
        for (int i = 0; i < MAXSESS; ++i)
            if (sess[i].used && sess[i].role == R_MONITOR)
                send_unrel(sfd, &sess[i].addr, chan_ackno(&sess[i].ch),
                           sess[i].sid, "%s", snap);
    }
}

/* ==================== КОНСОЛЬ АДМИНИСТРАТОРА ==================== */
static void console_cmd(const char *line) {
    if (!strncmp(line, "help", 4)) {
        logmsg("Команды: stat | list | drop <sid> | stop\n");
    } else if (!strncmp(line, "stat", 4)) {
        char snap[MAXLINE];
        build_snapshot(snap, sizeof snap);
        logmsg("%s\n", snap);
    } else if (!strncmp(line, "list", 4)) {
        logmsg("--- Активные сессии ---\n");
        for (int i = 0; i < MAXSESS; ++i)
            if (sess[i].used)
                logmsg("sid=%u role=%d ref=%d addr=%s:%u unacked=%d\n",
                       (unsigned)sess[i].sid, sess[i].role, sess[i].ref,
                       inet_ntoa(sess[i].addr.sin_addr),
                       ntohs(sess[i].addr.sin_port), sess[i].ch.qn);
    } else if (!strncmp(line, "drop ", 5)) {
        uint32_t want = (uint32_t)strtoul(line + 5, NULL, 10);
        int found = 0;
        for (int i = 0; i < MAXSESS; ++i)
            if (sess[i].used && sess[i].sid == want) {
                send_unrel(sfd, &sess[i].addr, 0, sess[i].sid, "SHUTDOWN dropped_by_admin");
                drop_session(i, "отключён администратором");
                found = 1; break;
            }
        if (!found) logmsg("Сессия %u не найдена\n", (unsigned)want);
    } else if (!strncmp(line, "stop", 4)) {
        logmsg("Команда stop: завершаем работу\n");
        running = 0;
    }
}

static void handle_console(void) {
    char buf[256];
    ssize_t n = read(STDIN_FILENO, buf, sizeof buf - 1);
    if (n <= 0) return;
    buf[n] = '\0';
    char *nl = strchr(buf, '\n'); if (nl) *nl = '\0';
    if (buf[0]) console_cmd(buf);
}

/* ==================== ЗАВЕРШЕНИЕ ==================== */
static void on_sig(int s) { (void)s; running = 0; }

static void shutdown_all(void) {
    logmsg("=== ЗАВЕРШЕНИЕ: рассылка SHUTDOWN ===\n");
    int n = 0;
    for (int i = 0; i < MAXSESS; ++i) {
        if (!sess[i].used) continue;
        chan_send(&sess[i].ch, sfd, &sess[i].addr, sess[i].sid,
                  "SHUTDOWN server_stopping");
        /* дублирующая ненадёжная копия — страховка от потери */
        for (int k = 0; k < 3; ++k)
            send_unrel(sfd, &sess[i].addr, 0, sess[i].sid, "SHUTDOWN server_stopping");
        n++;
    }
    logmsg("SHUTDOWN отправлен %d клиентам\n", n);

    /* 800 мс работаем протоколом, чтобы дошли подтверждения */
    double until = now_ms() + 800;
    while (now_ms() < until) {
        struct pollfd p = { sfd, POLLIN, 0 };
        poll(&p, 1, 40);
        double now = now_ms();
        if (p.revents & POLLIN) handle_dgram(now);
        for (int i = 0; i < MAXSESS; ++i)
            if (sess[i].used)
                chan_tick(&sess[i].ch, sfd, &sess[i].addr, sess[i].sid, now);
    }
}

/* ==================== MAIN ==================== */
int main(int argc, char *argv[]) {
    int port = 5555;
    unsigned seed = 42;
    for (int i = 1; i < argc; ++i) {
        if      (!strcmp(argv[i], "--port")     && i + 1 < argc) port       = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--patients") && i + 1 < argc) target     = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--duty")     && i + 1 < argc) duty_count = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--per-spec") && i + 1 < argc) per_spec   = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--max-time") && i + 1 < argc) max_time_s = atof(argv[++i]);
        else if (!strcmp(argv[i], "--seed")     && i + 1 < argc) seed       = (unsigned)atoi(argv[++i]);
    }
    srand(seed);
    parse_net_args(argc, argv);          /* --loss / --dup / --seed */
    if (duty_count < 1) duty_count = 1;
    if (duty_count > MAXDUTY) duty_count = MAXDUTY;
    if (per_spec < 1) per_spec = 1;
    if (per_spec > PERSPEC) per_spec = PERSPEC;
    if (target < 1) target = 1;
    if (target > MAXP) target = MAXP;

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT,  on_sig);
    signal(SIGTERM, on_sig);
    g_t0 = now_ms(); t_start = g_t0;
    g_logfd = open("hospital_udp_server.log", O_WRONLY | O_CREAT | O_TRUNC, 0644);

    for (int i = 0; i < MAXDUTY; ++i) {
        duty[i].kind = 0; duty[i].num = i; duty[i].sess = -1; duty[i].busy_pid = -1;
    }

    /* ВАЖНО: индексация слотов специалистов должна совпадать с doc_find():
   di = MAXDUTY + type * per_spec + num.
   Поэтому делим на per_spec (актуальное значение), а НЕ на MAX_PER_SPEC. */
    for (int i = 0; i < SPEC_COUNT * PERSPEC; ++i) {
        spec[i].kind = 1; spec[i].type = -1;      /* -1 = слот неактивен */
        spec[i].num = 0; spec[i].sess = -1; spec[i].busy_pid = -1;
    }
    for (int t = 0; t < SPEC_COUNT; ++t)
        for (int n = 0; n < per_spec; ++n) {
            int i = t * per_spec + n;
            spec[i].kind = 1; spec[i].type = t; spec[i].num = n;
            spec[i].sess = -1; spec[i].busy_pid = -1;
        }

    for (int i = 0; i < MAXP; ++i) patients[i].sess = -1;

    sfd = udp_bind(port);
    if (sfd < 0) { perror("udp_bind"); return 1; }

    logmsg("=== UDP-СЕРВЕР БОЛЬНИЦЫ, порт %d ===\n", port);
    logmsg("Пациентов=%d дежурных=%d специалистов/профиль=%d seed=%u loss=%d%% dup=%d%%\n",
           target, duty_count, per_spec, seed, g_loss, g_dup);
    logmsg("Консоль: help | stat | list | drop <sid> | stop\n");

    while (running) {
        struct pollfd pf[2];
        pf[0].fd = sfd;           pf[0].events = POLLIN; pf[0].revents = 0;
        pf[1].fd = STDIN_FILENO;  pf[1].events = POLLIN; pf[1].revents = 0;
        int pr = poll(pf, 2, 40);
        double now = now_ms();
        if (pr > 0) {
            if (pf[0].revents & POLLIN) handle_dgram(now);
            if (pf[1].revents & POLLIN) handle_console();
        }
        tick_all(now);

        if (arrived >= target && discharged >= arrived && arrived > 0) {
            logmsg("Все пациенты обслужены — штатное завершение\n");
            break;
        }
        if ((now - t_start) / 1000.0 > max_time_s) {
            logmsg("Достигнут лимит времени %.0f с — завершение\n", max_time_s);
            break;
        }
    }

    shutdown_all();

    int wait_prim = q_prim_n, w0 = q_spec_n[0], w1 = q_spec_n[1], w2 = q_spec_n[2];
    double sum = 0; int cnt = 0;
    for (int i = 0; i < MAXP; ++i)
        if (patients[i].used && patients[i].st == P_DONE) {
            sum += (patients[i].t_done - patients[i].t_arrive) / 1000.0; cnt++;
        }

    logmsg("--- ИТОГОВАЯ СТАТИСТИКА ---\n");
    logmsg("Поступило пациентов:        %d из %d\n", arrived, target);
    logmsg("Выписано после лечения:     %d\n", discharged);
    logmsg("Отключено на момент финиша: %d\n", detached_now);
    logmsg("Осталось в очередях: дежурные=%d стоматолог=%d хирург=%d терапевт=%d\n",
           wait_prim, w0, w1, w2);
    logmsg("Обработано дубликатов ARQ:  %d\n", retrans_total);
    if (cnt) logmsg("Среднее время в системе:    %.3f с\n", sum / cnt);
    logmsg("Журнал: hospital_udp_server.log\n");

    close(sfd);
    if (g_logfd >= 0) close(g_logfd);
    return 0;
}