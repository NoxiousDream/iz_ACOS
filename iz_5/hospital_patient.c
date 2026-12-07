/*
 * hospital_patient.c — независимый UDP-клиент «пациент».
 *
 * Поддерживает ВОЗОБНОВЛЕНИЕ по --tag: после падения и перезапуска
 * сервер узнаёт пациента и доставляет накопленные уведомления
 * (направление / выписку). Пациент не покидает очередь при отключении.
 *
 * Компиляция: gcc -std=c99 -Wall -Wextra -o hospital_patient hospital_patient.c
 * Запуск: ./hospital_patient --port 5555 --tag 3 --seed 103 --reconnect
 */
#include "hospital_udp.h"

static volatile sig_atomic_t run = 1;
static void on_sig(int s) { (void)s; run = 0; }

int main(int argc, char *argv[]) {
    const char *host = "127.0.0.1";
    int port = 5555, tag = 1, urgent = -1, exam = 0, treat = 0, reconnect = 0;
    for (int i = 1; i < argc; ++i) {
        if      (!strcmp(argv[i], "--host") && i + 1 < argc) host = argv[++i];
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--tag")  && i + 1 < argc) tag  = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--urgent") && i + 1 < argc) urgent = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--exam") && i + 1 < argc) exam = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--treat")&& i + 1 < argc) treat= atoi(argv[++i]);
        else if (!strcmp(argv[i], "--reconnect")) reconnect = 1;
    }
    parse_net_args(argc, argv);
    if (exam == 0)  exam  = 150 + rand() % 350;
    if (treat == 0) treat = 250 + rand() % 550;
    if (urgent < 0) urgent = (rand() % 100) < 20;

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT,  on_sig);
    signal(SIGTERM, on_sig);
    g_t0 = now_ms();

    char ln[128];
    snprintf(ln, sizeof ln, "patient_%d.log", tag);
    g_logfd = open(ln, O_WRONLY | O_CREAT | O_TRUNC, 0644);

    struct sockaddr_in srv;
    if (resolve_host(host, port, &srv) != 0) {
        logmsg("Не удалось разрешить %s:%d\n", host, port); return 1;
    }

    int myid = -1, done = 0, arrived_sent = 0;

    while (run && !done) {
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0) break;
        set_nonblock(fd);

        Chan ch; chan_init(&ch);
        uint32_t sid = 0;
        double last_hb = 0, last_seen = now_ms();

        chan_send(&ch, fd, &srv, 0, "HELLO PATIENT %d", tag);
        logmsg("Пациент tag=%d: подключение к %s:%d\n", tag, host, port);

        while (run && !done) {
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
                        int id = 0, st = 0, resumed = 0;
                        sscanf(m.rest, "PATIENT %d %d %d", &id, &st, &resumed);
                        myid = id;
                        logmsg("Я пациент %d (tag=%d), состояние=%d, возобновление=%d\n",
                               myid, tag, st, resumed);
                        if (!resumed && !arrived_sent) {
                            chan_send(&ch, fd, &srv, sid, "ARRIVE %d %d %d",
                                      urgent, exam, treat);
                            arrived_sent = 1;
                            logmsg("Пациент %d поступил в приёмное отделение%s "
                                   "(осмотр %d мс, лечение %d мс)\n",
                                   myid, urgent ? " [СРОЧНЫЙ]" : "", exam, treat);
                        } else if (resumed) {
                            arrived_sent = 1;
                            logmsg("Пациент %d ВОЗОБНОВИЛ обслуживание\n", myid);
                        }
                    }
                    else if (!strcmp(m.type, "QUEUED")) {
                        logmsg("Пациент %d встал в очередь к дежурным врачам\n", myid);
                    }
                    else if (!strcmp(m.type, "REFERRAL")) {
                        int id = 0, sp = 0;
                        sscanf(m.rest, "%d %d", &id, &sp);
                        if (sp >= 0 && sp < SPEC_COUNT)
                            logmsg("Пациент %d получил направление к %s, "
                                   "переходит в его очередь\n", myid, SPEC_NAME[sp]);
                    }
                    else if (!strcmp(m.type, "DISCHARGED")) {
                        logmsg("Пациент %d ВЫПИСАН. Время в системе: %.3f с\n",
                               myid, (now_ms() - g_t0) / 1000.0);
                        done = 1;
                    }
                    else if (!strcmp(m.type, "SHUTDOWN")) {
                        logmsg("Пациент %d: больница закрывается — выходим\n", myid);
                        chan_send(&ch, fd, &srv, sid, "BYE");
                        run = 0;
                    }
                    else if (!strcmp(m.type, "REJECT")) {
                        logmsg("Пациент tag=%d: отказ: %s\n", tag, m.rest);
                        run = 0;
                    }
                }
            }

            if (chan_tick(&ch, fd, &srv, sid, now) < 0) {
                logmsg("Пациент %d: сервер не подтверждает (ARQ исчерпан)\n", myid);
                break;
            }
            if (now - last_hb >= HB_MS) {
                last_hb = now;
                send_unrel(fd, &srv, chan_ackno(&ch), sid, "HB");
            }
            if (now - last_seen > SESS_TO_MS) {
                logmsg("Пациент %d: связь с сервером потеряна\n", myid);
                break;
            }
        }
        /* BYE отправляем ВСЕГДА, включая штатную выписку —
           иначе сервер держит сессию до таймаута heartbeat */
        send_unrel(fd, &srv, chan_ackno(&ch), sid, "BYE");
        send_unrel(fd, &srv, chan_ackno(&ch), sid, "BYE");   /* дубль: BYE ненадёжен */
        close(fd);
        if (done || !run || !reconnect) break;
        logmsg("Пациент tag=%d: переподключение через 0.7 с...\n", tag);
        usleep(700000);
    }

    logmsg("Пациент tag=%d завершил работу (выписан=%d)\n", tag, done);
    if (g_logfd >= 0) close(g_logfd);
    return 0;
}