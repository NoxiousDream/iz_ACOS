/*
 * hospital_doctor.c — независимый UDP-клиент «врач».
 *
 * ВАЖНО: длительность процедуры НЕ блокирует протокол. Вместо usleep()
 * используется машина состояний с полем working_until, а цикл непрерывно
 * обслуживает heartbeat и ретрансмиты. Иначе сервер счёл бы врача мёртвым.
 *
 * Компиляция: gcc -std=c99 -Wall -Wextra -o hospital_doctor hospital_doctor.c
 * Запуск:
 *   ./hospital_doctor --port 5555 --role duty --num 0 --reconnect
 *   ./hospital_doctor --port 5555 --role spec --type 1 --num 0 --reconnect
 */
#include "hospital_udp.h"

static volatile sig_atomic_t run = 1;
static void on_sig(int s) { (void)s; run = 0; }

int main(int argc, char *argv[]) {
    const char *host = "127.0.0.1";
    int port = 5555, kind = 0, type = 0, num = 0, reconnect = 0;
    for (int i = 1; i < argc; ++i) {
        if      (!strcmp(argv[i], "--host") && i + 1 < argc) host = argv[++i];
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--role") && i + 1 < argc) kind = !strcmp(argv[++i], "spec");
        else if (!strcmp(argv[i], "--type") && i + 1 < argc) type = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--num")  && i + 1 < argc) num  = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--reconnect")) reconnect = 1;
    }
    parse_net_args(argc, argv);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT,  on_sig);
    signal(SIGTERM, on_sig);
    g_t0 = now_ms();

    char ln[128];
    snprintf(ln, sizeof ln, "doctor_%s%d_%d.log", kind ? "spec" : "duty", type, num);
    g_logfd = open(ln, O_WRONLY | O_CREAT | O_TRUNC, 0644);

    struct sockaddr_in srv;
    if (resolve_host(host, port, &srv) != 0) {
        logmsg("Не удалось разрешить адрес %s:%d\n", host, port);
        return 1;
    }
    const char *myname = kind ? SPEC_NAME[type] : "Дежурный врач";
    int served_total = 0;

    while (run) {
        /* Каждый цикл — новый сокет => новый порт => новая сессия на сервере.
           Именно так моделируется «перезапуск отключённого клиента». */
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0) break;
        set_nonblock(fd);

        Chan ch; chan_init(&ch);
        uint32_t sid = 0;
        int registered = 0, working = 0, work_pid = -1, work_spec = 0;
        double work_until = 0, last_hb = 0, last_seen = now_ms();

        chan_send(&ch, fd, &srv, 0, "HELLO DOCTOR %d %d", kind, type * 100 + num);
        logmsg("%s %d: подключение к %s:%d (loss=%d%% dup=%d%%)\n",
               myname, num, host, port, g_loss, g_dup);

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
                    if (!sid && m.sid) sid = m.sid;      /* приняли sid от сервера */
                    chan_on_ack(&ch, m.ack);
                    if (m.seq != 0) {
                        int fresh = chan_on_rx(&ch, m.seq);
                        chan_ack(&ch, fd, &srv, sid);
                        if (!fresh) continue;
                    }

                    if (!strcmp(m.type, "WELCOME")) {
                        registered = 1;
                        logmsg("%s %d: зарегистрирован (%s)\n", myname, num, m.rest);
                    }
                    else if (!strcmp(m.type, "REJECT")) {
                        logmsg("%s %d: отказ сервера: %s — повтор через 0.6 с\n",
                               myname, num, m.rest);
                        registered = 0;
                        last_seen = now - SESS_TO_MS;    /* форсируем переподключение */
                    }
                    else if (!strcmp(m.type, "ASSIGN_EXAM")) {
                        int pid = 0, ms = 0, u = 0;
                        sscanf(m.rest, "%d %d %d", &pid, &ms, &u);
                        working = 1; work_pid = pid; work_spec = 0;
                        work_until = now + ms;
                        logmsg("%s %d: НАЧАЛ ОСМОТР пациента %d%s (%d мс)\n",
                               myname, num, pid, u ? " [СРОЧНЫЙ]" : "", ms);
                    }
                    else if (!strcmp(m.type, "ASSIGN_TREAT")) {
                        int pid = 0, ms = 0, tp = 0;
                        sscanf(m.rest, "%d %d %d", &pid, &ms, &tp);
                        working = 1; work_pid = pid; work_spec = 1;
                        work_until = now + ms;
                        logmsg("%s %d: НАЧАЛ ЛЕЧЕНИЕ пациента %d (%d мс)\n",
                               myname, num, pid, ms);
                    }
                    else if (!strcmp(m.type, "SHUTDOWN")) {
                        logmsg("%s %d: сервер завершает работу — выходим\n", myname, num);
                        chan_send(&ch, fd, &srv, sid, "BYE");
                        run = 0;
                    }
                }
            }

            /* завершение процедуры — надёжное сообщение серверу */
            if (working && now >= work_until) {
                working = 0;
                if (work_spec) chan_send(&ch, fd, &srv, sid, "TREAT_DONE %d", work_pid);
                else           chan_send(&ch, fd, &srv, sid, "EXAM_DONE %d", work_pid);
                logmsg("%s %d: ЗАВЕРШИЛ %s пациента %d\n", myname, num,
                       work_spec ? "ЛЕЧЕНИЕ" : "ОСМОТР", work_pid);
                served_total++;
                work_pid = -1;
            }

            if (chan_tick(&ch, fd, &srv, sid, now) < 0) {
                logmsg("%s %d: сервер не подтверждает (ARQ исчерпан)\n", myname, num);
                break;
            }
            if (now - last_hb >= HB_MS) {
                last_hb = now;
                send_unrel(fd, &srv, chan_ackno(&ch), sid, "HB");
            }
            if (now - last_seen > SESS_TO_MS) {
                logmsg("%s %d: сервер молчит %d мс — связь потеряна\n",
                       myname, num, SESS_TO_MS);
                break;
            }
            (void)registered;
        }

        close(fd);
        logmsg("%s %d: сессия закрыта (обслужено за сессию/всего: %d)\n",
               myname, num, served_total);
        if (!run || !reconnect) break;
        logmsg("%s %d: переподключение через 0.7 с...\n", myname, num);
        usleep(700000);
    }

    logmsg("%s %d завершил работу, всего обслужено %d\n", myname, num, served_total);
    if (g_logfd >= 0) close(g_logfd);
    return 0;
}