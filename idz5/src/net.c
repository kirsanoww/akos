#include "center.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
volatile sig_atomic_t caught_signal;
int output_error;
static void on_signal(int sig) { caught_signal = sig; }
int setup_signals(void) {
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = on_signal;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) || sigaction(SIGTERM, &action, NULL)) return -1;
    action.sa_handler = SIG_IGN;
    return sigaction(SIGPIPE, &action, NULL);
}
int write_all(int fd, const char *text) {
    size_t left = strlen(text);
    while (left) {
        ssize_t n = write(fd, text, left);
        if (n > 0) { text += n; left -= (size_t)n; }
        else if (n < 0 && errno == EINTR) continue;
        else return -1;
    }
    return 0;
}
void print_text(const char *text) { if (write_all(STDOUT_FILENO, text)) output_error = 1; }
long long now_ms(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return 0;
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
int number(const char *text, int min, int max, int *value) {
    if (!text[0]) return -1;
    for (int i = 0; text[i]; i++) if (text[i] < '0' || text[i] > '9') return -1;
    errno = 0;
    long n = strtol(text, NULL, 10);
    if (errno || n < min || n > max) return -1;
    *value = (int)n;
    return 0;
}
static int nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

// строки одного блока целиком помещаются в одну дейтаграмму
struct Block {
    char text[PAYLOAD];
    int length;
    Block *next;
};

int udp_socket(const char *ip, int port, Peer *server) {
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        errno = EINVAL;
        return -1;
    }
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    if (nonblock(fd) || (!server && bind(fd, (struct sockaddr *)&addr, sizeof(addr)))) {
        close(fd);
        return -1;
    }
    if (server) server->addr = addr;
    return fd;
}

int receive_packet(int fd, Packet *p) {
    socklen_t size = sizeof(p->addr);
    ssize_t n = recvfrom(fd, p->data, sizeof(p->data), 0, (struct sockaddr *)&p->addr, &size);
    if (n < 0) return -1;
    if (n < 6 || n > DATAGRAM || p->data[n-1] != '\n') return 0;
    p->data[n] = 0;
    int length = 0;
    for (int i = 0; i < n; i++) {
        char ch = p->data[i];
        if (ch == '\n') {
            if (!length) return 0;
            length = 0;
        } else if (ch < 32 || ch > 126 || ++length >= LINE_SIZE) return 0;
    }
    char *end = strchr(p->data, '\n');
    *end = 0;
    p->body = end + 1;
    if (p->data[1] != ' ' || (p->data[0] != 'D' && p->data[0] != 'A')) return 0;
    p->ack = p->data[0] == 'A';
    char *seq = strchr(p->data + 2, ' ');
    if (!seq) return 0;
    *seq++ = 0;
    if (number(p->data + 2, 1, 1000000000, &p->id) || number(seq, 1, 1000000000, &p->seq)) return 0;
    if (p->ack) return !*p->body;
    return *p->body && strlen(p->body) <= PAYLOAD;
}

int same_peer(const Peer *peer, const Packet *p) {
    return peer->id == p->id && peer->addr.sin_port == p->addr.sin_port &&
           peer->addr.sin_addr.s_addr == p->addr.sin_addr.s_addr;
}

int accept_packet(int fd, Peer *peer, const Packet *p) {
    if (p->ack) {
        if (peer->retry && p->seq == peer->sent) {
            Block *old = peer->first;
            peer->first = old->next;
            if (!peer->first) peer->last = NULL;
            free(old);
            peer->pending--;
            peer->retry = 0;
            peer->heard = now_ms();
        }
        return 0;
    }
    // на дубликат снова отвечаем, но повторно команду не выполняем
    if (p->seq > peer->received + 1) return 0;
    char ack[40];
    int n = snprintf(ack, sizeof(ack), "A %d %d\n", peer->id, p->seq);
    sendto(fd, ack, (size_t)n, 0, (struct sockaddr *)&peer->addr, sizeof(peer->addr));
    if (p->seq <= peer->received) return 0;
    peer->received++;
    peer->heard = now_ms();
    return 1;
}

int enqueue(Peer *peer, const char *line) {
    int n = (int)strlen(line);
    if (n < 1 || n > PAYLOAD || line[n-1] != '\n') return -1;
    Block *b = peer->last;
    // после первой отправки содержимое блока нельзя менять до подтверждения
    if (!b || (b == peer->first && peer->retry) || b->length + n > PAYLOAD) {
        if (peer->pending >= 2048) return -1;
        b = calloc(1, sizeof(*b));
        if (!b) return -1;
        if (peer->last) peer->last->next = b;
        else peer->first = b;
        peer->last = b;
        peer->pending++;
    }
    memcpy(b->text + b->length, line, (size_t)n);
    b->length += n;
    return 0;
}

void flush(int fd, Peer *peer) {
    long long now = now_ms();
    if (!peer->first || now < peer->retry) return;
    if (!peer->retry) {
        peer->sent++;
        peer->since = now;
    }
    char data[DATAGRAM];
    int n = snprintf(data, sizeof(data), "D %d %d\n", peer->id, peer->sent);
    memcpy(data + n, peer->first->text, (size_t)peer->first->length);
    n += peer->first->length;
    sendto(fd, data, (size_t)n, 0, (struct sockaddr *)&peer->addr, sizeof(peer->addr));
    peer->retry = now + 60;
}

void clear_peer(Peer *peer) {
    while (peer->first) {
        Block *b = peer->first;
        peer->first = b->next;
        free(b);
    }
    memset(peer, 0, sizeof(*peer));
}
