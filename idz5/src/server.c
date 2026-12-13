#include "model.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

typedef struct {
    Peer peer;
    int role, job, drop;
    long long ping;
} Client;
static Client clients[MAX_CLIENTS];
static int log_fd = -1;
static long long started;
static int stopping;
static void record(const char *text) {
    print_text(text);
    if (log_fd >= 0 && write_all(log_fd, text)) output_error = 1;
}
static void queue_text(int i, const char *text) {
    Client *c = &clients[i];
    if (!c->drop && enqueue(&c->peer, text)) c->drop = 1;
}
static void message(int i, const char *format, ...) {
    char text[LINE_SIZE]; va_list args;
    va_start(args, format); int n = vsnprintf(text, sizeof(text), format, args); va_end(args);
    if (n < 0 || n >= (int)sizeof(text)) { model_error = 1; return; }
    queue_text(i, text);
}
static const char *stage_name(int stage) {
    static const char *names[] = {
        "new", "source", "input", "scan", "sort_queue", "sort",
        "belt_queue", "belt", "output", "manual", "delivered", "rejected"
    };
    if (stage < NEW || stage > REJECTED) return "none";
    return names[stage];
}
void event(const char *name, int parcel, int job, int queue, int result) {
    char text[LINE_SIZE];
    Parcel *p = parcel >= 0 ? &parcels[parcel] : NULL;
    snprintf(text, sizeof(text),
        "E seq=%llu ms=%lld event=%s parcel=%d stage=%d job=%d queue=%d count=%d direction=%d attempts=%d result=%d role=%s index=%d state=%s\n",
        ++sequence, now_ms() - started, name, p ? p->id : 0, p ? p->stage : -1,
        job, queue, queue >= 0 ? queues[queue].count : -1, p ? p->direction + 1 : 0,
        p ? p->attempts : 0, result, job >= 0 ? role_name(jobs[job].role) : "none", job >= 0 ? jobs[job].index : 0,
        stage_name(p ? p->stage : -1));
    record(text);
    for (int i = 0; i < MAX_CLIENTS; i++) if (clients[i].role == 2) queue_text(i, text);
    if (config.check && model_check()) model_error = 1;
}
void send_job(int index) {
    Job *j = &jobs[index];
    if (j->client < 0 || j->parcel < 0 || j->finished) return;
    message(j->client, "JOB %u %d %lld %d\n", j->token, j->parcel + 1, j->duration, j->result);
}
static void disconnect_client(int i) {
    Client *c = &clients[i];
    if (!c->role) return;
    clear_peer(&c->peer);
    int job = c->job, role = c->role;
    c->role = 0;
    if (role == 1 && jobs[job].client == i) jobs[job].client = -1;
    if (!stopping) event("DISCONNECT", -1, job, -1, role);
}
static void snapshot(int i) {
    message(i, "BEGIN seq=%llu total=%d directions=%d jobs=%d\n", sequence, config.parcels, config.directions, job_count);
    for (int q = 0; q < queue_count; q++)
        message(i, "QUEUE id=%d count=%d limit=%d stage=%d\n", q, queues[q].count, queues[q].limit, queues[q].stage);
    // один раз отмечаем место каждой посылки для нового наблюдателя
    int qid[MAX_PARCELS], pos[MAX_PARCELS], owner[MAX_PARCELS];
    for (int n = 0; n < config.parcels; n++) qid[n] = pos[n] = owner[n] = -1;
    for (int q = 0; q < queue_count; q++) {
        for (int k = 0; k < queues[q].count; k++) {
            int n = queues[q].items[(queues[q].head + k) % MAX_PARCELS];
            qid[n] = q;
            pos[n] = k;
        }
    }
    for (int j = 0; j < job_count; j++) {
        if (jobs[j].parcel >= 0) owner[jobs[j].parcel] = j;
    }
    for (int n = 0; n < config.parcels; n++) {
        Parcel *p = &parcels[n];
        message(i, "PARCEL id=%d stage=%d direction=%d recognized=%d attempts=%d queue=%d position=%d job=%d state=%s\n",
                p->id, p->stage, p->direction + 1, p->recognized, p->attempts,
                qid[n], pos[n], owner[n], stage_name(p->stage));
    }
    for (int j = 0; j < job_count; j++)
        message(i, "WORKER job=%d role=%s index=%d online=%d parcel=%d finished=%d token=%u\n",
                j, role_name(jobs[j].role), jobs[j].index, jobs[j].client >= 0,
                jobs[j].parcel + 1, jobs[j].finished, jobs[j].token);
    char text[LINE_SIZE]; model_summary(text, sizeof(text), "snapshot"); queue_text(i, text);
    message(i, "END seq=%llu\n", sequence);
}
static void handle_line(int i, char *text) {
    Client *c = &clients[i];
    char *words[6], *save = NULL; int count = 0;
    for (char *s = strtok_r(text, " ", &save); s; s = strtok_r(NULL, " ", &save)) {
        if (count == 6) { c->drop = 1; return; } words[count++] = s;
    }
    if (!count) { c->drop = 1; return; }
    if (!c->role) {
        if (count < 3 || strcmp(words[0], "HELLO") || strcmp(words[1], "1")) { c->drop = 1; return; }
        if (count == 3 && !strcmp(words[2], "observer")) {
            c->role = 2; queue_text(i, "WELCOME observer\n"); snapshot(i);
            event("CONNECT", -1, -1, -1, 2);
        } else if (count == 5 && !strcmp(words[2], "worker")) {
            int index, j;
            if (number(words[4], 1, MAX_DEVICES + 1, &index) || (j = find_job(words[3], index)) < 0 || jobs[j].client >= 0) {
                c->drop = 1; return;
            }
            c->role = 1; c->job = j; jobs[j].client = i;
            message(i, "WELCOME worker %s %d\n", words[3], index);
            event("CONNECT", -1, j, -1, 1); send_job(j);
        } else c->drop = 1;
    } else if (count == 1 && !strcmp(words[0], "PONG")) {
        c->peer.heard = now_ms();
    } else if (count == 1 && !strcmp(words[0], "BYE")) {
        c->drop = 1;
    } else if (c->role == 1 && count == 3 && !strcmp(words[0], "DONE")) {
        int token, result;
        if (number(words[1], 1, 1000000000, &token) || number(words[2], 0, 1, &result)) { c->drop = 1; return; }
        Job *j = &jobs[c->job];
        if ((unsigned int)token == j->token && result != j->result) { c->drop = 1; return; }
        model_complete(c->job, (unsigned int)token, result);
        message(i, "ACK %d\n", token);
    } else c->drop = 1;
    c->peer.heard = now_ms();
}
static void receive_clients(int fd) {
    // ограничиваем пачку, чтобы оставалось время на модель и таймеры
    for (int k = 0; k < 64; k++) {
        Packet p;
        int ok = receive_packet(fd, &p);
        if (ok < 0) break;
        if (!ok) continue;
        int i, slot = -1;
        for (i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].role && same_peer(&clients[i].peer, &p)) break;
            if (!clients[i].role && slot < 0) slot = i;
        }
        if (i == MAX_CLIENTS) {
            if (stopping || slot < 0 || p.ack || p.seq != 1 ||
                strncmp(p.body, "HELLO ", 6) || strchr(p.body, '\n')[1]) continue;
            i = slot;
            Client *c = &clients[i];
            memset(c, 0, sizeof(*c));
            c->peer.id = p.id;
            c->peer.addr = p.addr;
            c->job = -1;
            c->ping = now_ms();
            *strchr(p.body, '\n') = 0;
            handle_line(i, p.body);
            // если роль занята, клиент повторит регистрацию позднее
            if (!c->role) continue;
            accept_packet(fd, &c->peer, &p);
            continue;
        }
        Client *c = &clients[i];
        if (!accept_packet(fd, &c->peer, &p) || stopping) continue;
        char *save = NULL;
        for (char *line = strtok_r(p.body, "\n", &save); line && !c->drop; line = strtok_r(NULL, "\n", &save))
            handle_line(i, line);
        if (c->drop) disconnect_client(i);
    }
}

static int poll_server(int fd) {
    struct pollfd sock = {fd, POLLIN, 0};
    if (poll(&sock, 1, 10) < 0) return errno == EINTR ? 0 : -1;
    if (sock.revents & POLLIN) receive_clients(fd);
    return sock.revents & (POLLERR | POLLNVAL) ? -1 : 0;
}

int main(int argc, char **argv) {
    int port;
    if (argc == 2 && !strcmp(argv[1], "--help")) { read_config(argc, argv); return 0; }
    if (argc < 3 || number(argv[2], 1, 65535, &port)) {
        fprintf(stderr, "Запуск: center_server IPv4 PORT [параметры модели]\n"); return 2;
    }
    int result = read_config(argc - 2, argv + 2);
    if (result) return result == 1 ? 0 : 2;
    if (setup_signals()) { perror("sigaction"); return 1; }
    if (config.log_path[0]) {
        log_fd = open(config.log_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (log_fd < 0) { perror("log"); return 1; }
    }
    int fd = udp_socket(argv[1], port, NULL);
    if (fd < 0) { perror("udp bind"); if (log_fd >= 0) close(log_fd); return 1; }
    model_init(); started = now_ms();
    char text[LINE_SIZE];
    snprintf(text, sizeof(text), "READY ip=%s port=%d total=%d directions=%d jobs=%d seed=%u\n", argv[1], port, config.parcels, config.directions, job_count, config.seed);
    record(text);
    for (int j = 0; j < job_count; j++) {
        snprintf(text, sizeof(text), "PLAN job=%d role=%s index=%d\n", j, role_name(jobs[j].role), jobs[j].index); record(text);
    }
    const char *reason = "complete"; int code = 0, work_started = 0;
    while (delivered + rejected < config.parcels) {
        if (caught_signal) { reason = "signal"; code = 128 + caught_signal; break; }
        if (output_error || model_error) { reason = "error"; code = 1; break; }
        // не завершаем законную долгую обработку по таймеру простоя
        int running = 0;
        for (int j = 0; j < job_count; j++) if (jobs[j].parcel >= 0 && !jobs[j].finished && jobs[j].client >= 0) running = 1;
        if (!running && now_ms() - last_progress > (long long)config.startup_timeout * 1000) {
            reason = "idle_timeout"; code = 1; break;
        }
        if (poll_server(fd)) { reason = "poll_error"; code = 1; break; }
        long long now = now_ms();
        for (int i = 0; i < MAX_CLIENTS; i++) {
            Client *c = &clients[i];
            if (!c->role) continue;
            if (now - c->peer.heard > 1800 || (c->peer.retry && now - c->peer.since > 1800))
                c->drop = 1;
            if (now - c->ping >= 400) {
                if (!c->peer.pending) queue_text(i, "PING\n");
                c->ping = now;
            }
            if (c->drop) disconnect_client(i);
        }
        if (!work_started) {
            int online = 0;
            for (int j = 0; j < job_count; j++) if (jobs[j].client >= 0) online++;
            if (online == job_count) {
                work_started = 1; last_progress = now_ms(); event("RUN", -1, -1, -1, online);
            }
        }
        if (work_started) model_step();
        for (int i = 0; i < MAX_CLIENTS; i++)
            if (clients[i].role) flush(fd, &clients[i].peer);
    }
    if (model_check() || model_error || output_error) { reason = "error"; code = 1; }
    stopping = 1;
    model_summary(text, sizeof(text), reason);
    record(text);
    for (int i = 0; i < MAX_CLIENTS; i++) if (clients[i].role) {
        queue_text(i, text);
        message(i, "STOP %s\n", reason);
    }
    // оставляем сокет открытым до подтверждения итогов или тайм-аута
    long long end = now_ms() + 2000;
    while (now_ms() < end) {
        int pending = 0;
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].role && clients[i].peer.pending) {
                flush(fd, &clients[i].peer);
                pending++;
            }
        }
        if (!pending || poll_server(fd)) break;
    }
    for (int i = 0; i < MAX_CLIENTS; i++) disconnect_client(i);
    close(fd);
    record("CLEANUP sockets_closed=1\n");
    if (log_fd >= 0 && close(log_fd)) output_error = 1;
    return output_error ? 1 : code;
}
