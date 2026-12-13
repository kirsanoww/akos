#include "center.h"
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#ifndef OBSERVER
#define OBSERVER 0
#endif

// если подтверждение STOP потерялось, повторно отвечаем на тот же пакет
static void linger_stop(int fd, Peer *server) {
    long long end = now_ms() + 160;
    while (now_ms() < end) {
        struct pollfd sock = {fd, POLLIN, 0};
        Packet packet;
        if (poll(&sock, 1, 10) > 0 && receive_packet(fd, &packet) == 1 &&
            same_peer(server, &packet)) accept_packet(fd, server, &packet);
    }
}

static int session(int fd, Peer *server, const char *hello, long long deadline, int *accepted) {
    int active = 0, result = 0;
    unsigned int token = 0;
    long long due = 0;
    server->heard = now_ms();
    if (enqueue(server, hello)) return -1;
    while (!caught_signal && !output_error) {
        long long now = now_ms();
        if (!*accepted && now >= deadline) return -1;
        if (*accepted && (now - server->heard > 2400 ||
            (server->retry && now - server->since > 2400))) return -1;
        // продолжаем принимать пакеты даже во время долгой операции
        if (active && now >= due) {
            char done[80];
            snprintf(done, sizeof(done), "DONE %u %d\n", token, result);
            if (enqueue(server, done)) return -1;
            print_text(done);
            active = 0;
        }
        flush(fd, server);
        struct pollfd sock = {fd, POLLIN, 0};
        int wait = 10;
        if (active && due - now < wait) wait = (int)(due - now);
        if (poll(&sock, 1, wait) < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (!(sock.revents & POLLIN)) continue;
        Packet packet;
        if (receive_packet(fd, &packet) != 1 || !same_peer(server, &packet) ||
            !accept_packet(fd, server, &packet)) continue;
        char *save = NULL;
        for (char *line = strtok_r(packet.body, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            if (!strcmp(line, "PING")) {
                if (enqueue(server, "PONG\n")) return -1;
                continue;
            }
            print_text(line);
            print_text("\n");
            if (!strncmp(line, "WELCOME ", 8)) *accepted = 1;
            if (!strncmp(line, "STOP ", 5)) {
                linger_stop(fd, server);
                return output_error ? 1 : 0;
            }
            if (!strncmp(line, "JOB ", 4)) {
                unsigned int next;
                int parcel, answer;
                long long duration;
                char extra;
                if (OBSERVER || active || sscanf(line, "JOB %u %d %lld %d %c",
                    &next, &parcel, &duration, &answer, &extra) != 4 ||
                    !next || parcel < 1 || parcel > MAX_PARCELS ||
                    duration < 0 || duration > 6000000000LL || answer < 0 || answer > 1) return -1;
                token = next;
                result = answer;
                active = 1;
                due = now_ms() + duration;
            }
        }
    }
    if (*accepted && !enqueue(server, "BYE\n")) flush(fd, server);
    return caught_signal ? 128 + caught_signal : 1;
}

int main(int argc, char **argv) {
    int minimum = OBSERVER ? 3 : 5, port, index = 0, retries = 10;
    if (argc < minimum || number(argv[2], 1, 65535, &port)) {
        fprintf(stderr, "Запуск: %s IPv4 PORT %s[--retry-seconds N]\n", argv[0], OBSERVER ? "" : "ROLE INDEX "); return 2;
    }
    if (!OBSERVER && number(argv[4], 1, MAX_DEVICES + 1, &index)) return 2;
    if (!OBSERVER && strcmp(argv[3], "source") && strcmp(argv[3], "scanner") && strcmp(argv[3], "sorter") && strcmp(argv[3], "belt") && strcmp(argv[3], "unload")) return 2;
    if (argc != minimum) {
        if (argc != minimum + 2 || strcmp(argv[minimum], "--retry-seconds") || number(argv[minimum + 1], 0, 300, &retries)) return 2;
    }
    if (setup_signals()) return 1;
    char hello[100];
    if (OBSERVER) snprintf(hello, sizeof(hello), "HELLO 1 observer\n");
    else snprintf(hello, sizeof(hello), "HELLO 1 worker %s %d\n", argv[3], index);
    unsigned int id = (unsigned int)now_ms() ^ ((unsigned int)getpid() * 2654435761u);
    while (!caught_signal && !output_error) {
        Peer server = {0};
        server.id = (int)(id++ % 1000000000u) + 1;
        int fd = udp_socket(argv[1], port, &server);
        if (fd < 0) { perror("udp"); return 1; }
        int accepted = 0;
        long long deadline = now_ms() + (retries ? retries * 1000 : 300);
        int code = session(fd, &server, hello, deadline, &accepted);
        clear_peer(&server);
        close(fd);
        if (code >= 0) return code;
        print_text("DISCONNECTED\n");
        if (!accepted || !retries) break;
    }
    return caught_signal ? 128 + caught_signal : 1;
}
