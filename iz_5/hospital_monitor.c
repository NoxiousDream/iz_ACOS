/*
 * hospital_monitor.c — UDP-клиент-наблюдатель (требования 6–8 баллов).
 *
 * Комплексное отображение системы: поток EVENT + панель SNAPSHOT.
 * Телеметрия НЕНАДЁЖНАЯ, но SNAPSHOT идемпотентен и приходит каждые 500 мс,
 * поэтому потеря датаграмм самолечится — это осознанное решение.
 *
 * Можно запустить сколько угодно экземпляров на разных компьютерах,
 * отключать и подключать в любой момент без влияния на сервер.
 *
 * Компиляция: gcc -std=c99 -Wall -Wextra -o hospital_monitor hospital_monitor.c
 * Запуск: ./hospital_monitor --port 5555 --reconnect
 */
#include "hospital_udp.h"

static volatile sig_atomic_t run = 1;
static void on_sig(int s) { (void)s; run = 0; }

static long ev_recv, ev_lost_est;
static long last_ev_seq_seen;

/* Отрисовка агрегированной панели состояния */
static void render(const char *s) {
    int prim=0,q0=0,q1=0,q2=0,ar=0,di=0,de=0,tg=0,mo=0,rx=0;
    char ds[256]="-", ss[384]="-";
    sscanf(s, "prim=%d s0=%d s1=%d s2=%d duty=%255s spec=%383s "
              "arrived=%d discharged=%d detached=%d target=%d monitors=%d retx=%d",
           &prim,&q0,&q1,&q2,ds,ss,&ar,&di,&de,&tg,&mo,&rx);
    char panel[1400];
    int n = snprintf(panel, sizeof panel,
        "\n+=============== СОСТОЯНИЕ БОЛЬНИЦЫ (UDP) ===============+\n"
        " Очередь к дежурным : %-4d   Стоматолог : %-4d\n"
        " Хирург             : %-4d   Терапевт   : %-4d\n"
        " Дежурные врачи     : %s\n"
        " Специалисты        : %s\n"
        " Прибыло: %-4d Выписано: %-4d Отключено: %-4d План: %-4d\n"
        " Мониторов: %-3d  Дубликатов ARQ: %-5d  Событий получено: %ld\n"
        "+========================================================+\n",
        prim,q0,q1,q2,ds,ss,ar,di,de,tg,mo,rx,ev_recv);
    if (n > 0) {
        ssize_t w = write(STDOUT_FILENO, panel, (size_t)n); (void)w;
        if (g_logfd >= 0) { w = write(g_logfd, panel, (size_t)n); (void)w; }
    }
    (void)ev_lost_est; (void)last_ev_seq_seen;
}

int main(int argc, char *argv[]) {
    const char *host = "127.0.0.1";
    int port = 5555, reconnect = 0, quiet = 0;
    for (int i = 1; i < argc; ++i) {
        if      (!strcmp(argv[i], "--host") && i + 1 < argc) host = argv[++i];
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--reconnect")) reconnect = 1;
        else if (!strcmp(argv[i], "--quiet")) quiet = 1;
    }
    parse_net_args(argc, argv);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT,  on_sig);
    signal(SIGTERM, on_sig);
    g_t0 = now_ms();
    g_logfd = open("monitor_udp.log", O_WRONLY | O_CREAT | O_APPEND, 0644);

    struct sockaddr_in srv;
    if (resolve_host(host, port, &srv) != 0) {
        logmsg("Не удалось разрешить %s:%d\n", host, port); return 1;
    }

    while (run) {
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0) break;
        set_nonblock(fd);

        Chan ch; chan_init(&ch);
        uint32_t sid = 0;
        double last_hb = 0, last_seen = now_ms();

        chan_send(&ch, fd, &srv, 0, "HELLO MONITOR");
        logmsg("МОНИТОР: подключение к %s:%d\n", host, port);

        while (run) {
            struct pollfd p = { fd, POLLIN, 0 };
            poll(&p, 1, 30);
            double now = now_ms();

            if (p.revents & POLLIN) {
                for (int g = 0; g < 64; ++g) {
                    char buf[MAXLINE + 1];
                    struct sockaddr_in from; socklen_t fl = sizeof from;
                    ssize_t n = recvfrom(fd, buf, MAXLINE, 0,
                                         (struct sockaddr *)&from, &fl);
                    if (n <= 0) break;
                    buf[n] = '\0';
                    Msg m;
                    if (parse_msg(buf, &m) != 0) continue;
                    if (!addr_eq(&from, &srv)) continue;
                    last_seen = now;
                    if (!sid && m.sid) sid = m.sid;
                    chan_on_ack(&ch, m.ack);
                    if (m.seq != 0) {
                        int fresh = chan_on_rx(&ch, m.seq);
                        chan_ack(&ch, fd, &srv, sid);
                        if (!fresh) continue;
                    }

                    if (!strcmp(m.type, "WELCOME")) {
                        logmsg("МОНИТОР зарегистрирован (%s)\n", m.rest);
                    } else if (!strcmp(m.type, "EVENT")) {
                        ev_recv++;
                        logmsg("%s\n", m.rest);
                    } else if (!strcmp(m.type, "SNAPSHOT")) {
                        if (!quiet) render(m.rest);
                    } else if (!strcmp(m.type, "SHUTDOWN")) {
                        logmsg("МОНИТОР: сервер завершает работу — выходим\n");
                        chan_send(&ch, fd, &srv, sid, "BYE");
                        run = 0;
                    } else if (!strcmp(m.type, "REJECT")) {
                        logmsg("МОНИТОР: отказ: %s\n", m.rest);
                        run = 0;
                    }
                }
            }

            if (chan_tick(&ch, fd, &srv, sid, now) < 0) break;
            if (now - last_hb >= HB_MS) {
                last_hb = now;
                send_unrel(fd, &srv, chan_ackno(&ch), sid, "HB");
            }
            if (now - last_seen > SESS_TO_MS) {
                logmsg("МОНИТОР: сервер молчит — связь потеряна\n");
                break;
            }
        }
        close(fd);
        if (!run || !reconnect) break;
        logmsg("МОНИТОР: переподключение через 0.7 с...\n");
        usleep(700000);
    }

    logmsg("МОНИТОР завершил работу, получено событий: %ld\n", ev_recv);
    if (g_logfd >= 0) close(g_logfd);
    return 0;
}