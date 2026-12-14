#define _GNU_SOURCE
#include "udp.h"
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/random.h>
#include <unistd.h>

int udp_open(const char *host, const char *port, int server) {
    uint32_t number;
    if (!tcp_number(port, 1, 65535, &number)) { errno = EINVAL; return -1; }
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_DGRAM,
        .ai_flags = AI_NUMERICHOST | AI_NUMERICSERV};
    struct addrinfo *addr;
    if (getaddrinfo(host, port, &hints, &addr) != 0) { errno = EINVAL; return -1; }
    int fd = socket(addr->ai_family, addr->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, addr->ai_protocol);
    if (fd >= 0) {
        int ok = server ? bind(fd, addr->ai_addr, addr->ai_addrlen) : connect(fd, addr->ai_addr, addr->ai_addrlen);
        if (ok < 0) { int error = errno; close(fd); fd = -1; errno = error; }
    }
    freeaddrinfo(addr);
    return fd;
}

int udp_same(const UdpAddress *a, const UdpAddress *b) {
    if (a->address.ss_family != b->address.ss_family) return 0;
    if (a->address.ss_family == AF_INET) {
        const struct sockaddr_in *x = (const struct sockaddr_in *)&a->address;
        const struct sockaddr_in *y = (const struct sockaddr_in *)&b->address;
        return x->sin_port == y->sin_port && x->sin_addr.s_addr == y->sin_addr.s_addr;
    }
    if (a->address.ss_family == AF_INET6) {
        const struct sockaddr_in6 *x = (const struct sockaddr_in6 *)&a->address;
        const struct sockaddr_in6 *y = (const struct sockaddr_in6 *)&b->address;
        return x->sin6_port == y->sin6_port && x->sin6_scope_id == y->sin6_scope_id &&
               !memcmp(&x->sin6_addr, &y->sin6_addr, sizeof(x->sin6_addr));
    }
    return 0;
}

uint64_t udp_nonce(void) {
    uint64_t value;
    ssize_t n;
    do n = getrandom(&value, sizeof(value), 0); while (n < 0 && errno == EINTR);
    if (n != (ssize_t)sizeof(value)) return 0;
    return value ? value : 1;
}

// Один recvfrom соответствует одной датаграмме. MSG_TRUNC возвращает её полный размер.
int udp_receive(int fd, UdpAddress *from, UdpPacket *packet) {
    unsigned char data[UDP_MAX];
    if (from) from->size = sizeof(from->address);
    ssize_t size = recvfrom(fd, data, sizeof(data), MSG_TRUNC,
        from ? (struct sockaddr *)&from->address : NULL, from ? &from->size : NULL);
    if (size < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? 0 : -1;
    if (size < UDP_HEADER || size > UDP_MAX || data[0] != 'R' || data[1] != 'U' || data[2] != 1 ||
        tcp_get_word(data, 5) != (uint32_t)(size - UDP_HEADER)) return 2;
    packet->type = data[3];
    packet->session = tcp_get_word(data, 1);
    packet->key = ((uint64_t)tcp_get_word(data, 2) << 32) | tcp_get_word(data, 3);
    packet->seq = tcp_get_word(data, 4);
    packet->size = (size_t)size - UDP_HEADER;
    memcpy(packet->body, data + UDP_HEADER, packet->size);
    return 1;
}

void udp_send(int fd, const UdpAddress *to, uint32_t session, uint64_t key, uint32_t seq,
              unsigned type, const void *body, size_t size) {
    unsigned char data[UDP_MAX] = {'R', 'U', 1, (unsigned char)type};
    if (size > sizeof(data) - UDP_HEADER) return;
    tcp_put_word(data, 1, session);
    tcp_put_word(data, 2, (uint32_t)(key >> 32));
    tcp_put_word(data, 3, (uint32_t)key);
    tcp_put_word(data, 4, seq);
    tcp_put_word(data, 5, (uint32_t)size);
    if (size) memcpy(data + UDP_HEADER, body, size);
    // Временный отказ отправки обрабатывается так же, как потеря пакета.
    sendto(fd, data, UDP_HEADER + size, MSG_NOSIGNAL,
           to ? (const struct sockaddr *)&to->address : NULL, to ? to->size : 0);
}

enum { VIEW_HEADER_BYTES = 17 * 4, VIEW_CAR_BYTES = 6 * 4 };
_Static_assert(MAX_CARS <= 32, "Для списка занятости используется одно 32-битное слово");
_Static_assert(UDP_HEADER + VIEW_HEADER_BYTES + VIEW_CAR_BYTES * MAX_CARS + 4 +
               MAX_CARS + MAX_STEPS + VIEW_TEXT <= UDP_MAX, "Снимок должен помещаться в одну датаграмму");

void udp_pack_view(ViewPacket *packet, const Race *race, const Car *car, const char *event,
                   int step, int count, int used, int limit, const Route *route) {
    pack_view(packet, race, car, event, step, count, used, limit, route);
    // Клетки восстанавливаются по координатам машин и маске занятости.
    size_t prefix = VIEW_HEADER_BYTES + VIEW_CAR_BYTES * (size_t)race->car_count;
    size_t grid = (size_t)race->config.lanes * race->config.length;
    uint32_t occupied = 0;
    for (int i = 0; i < race->car_count; i++) {
        const Car *c = &race->cars[i];
        if (race->track[c->lane][c->position] == c->id) occupied |= UINT32_C(1) << i;
    }
    memmove(packet->data + prefix + 4, packet->data + prefix + grid, packet->size - prefix - grid);
    tcp_put_word(packet->data + prefix, 0, occupied);
    packet->size = packet->size - grid + 4;
}

int udp_unpack_view(const UdpPacket *packet, RaceView *view) {
    if (packet->size < VIEW_HEADER_BYTES + 4) return 0;
    uint32_t teams = tcp_get_word(packet->body, 2), per_team = tcp_get_word(packet->body, 3);
    uint32_t lanes = tcp_get_word(packet->body, 4), length = tcp_get_word(packet->body, 5);
    if (!teams || teams > MAX_TEAMS || !per_team || per_team > MAX_CARS_PER_TEAM ||
        !lanes || lanes > MAX_LANES || length < 3 || length > MAX_LENGTH) return 0;
    size_t count = teams * per_team, prefix = VIEW_HEADER_BYTES + VIEW_CAR_BYTES * count;
    size_t grid = lanes * length;
    if (packet->size < prefix + 4 || packet->size - 4 + grid > TCP_MAX_PAYLOAD) return 0;
    ViewPacket expanded;
    memcpy(expanded.data, packet->body, prefix);
    memset(expanded.data + prefix, 0, grid);
    uint32_t occupied = tcp_get_word(packet->body + prefix, 0);
    for (size_t i = 0; i < count; i++) {
        if (!(occupied & (UINT32_C(1) << i))) continue;
        const unsigned char *fields = packet->body + VIEW_HEADER_BYTES + VIEW_CAR_BYTES * i;
        uint32_t id = tcp_get_word(fields, 0), lane = tcp_get_word(fields, 1), cell = tcp_get_word(fields, 2);
        if (!id || id > count || lane >= lanes || cell >= length) return 0;
        unsigned char *slot = expanded.data + prefix + lane * length + cell;
        if (*slot) return 0;
        *slot = (unsigned char)id;
    }
    memcpy(expanded.data + prefix + grid, packet->body + prefix + 4, packet->size - prefix - 4);
    TcpFrame frame = {packet->type, packet->size - 4 + grid, expanded.data};
    return unpack_view(&frame, view);
}
