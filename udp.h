#ifndef RACE_UDP_H
#define RACE_UDP_H

#include "race_wire.h"
#include <sys/socket.h>

enum { UDP_ACK = 11, UDP_PING, UDP_PONG, UDP_BYE };
enum { UDP_HEADER = 24, UDP_MAX = 1200, UDP_RETRY_MS = 150,
       UDP_PING_MS = 500, UDP_LEASE_MS = 3000, UDP_FINISH_MS = 2000 };

typedef struct {
    struct sockaddr_storage address;
    socklen_t size;
} UdpAddress;

typedef struct {
    unsigned type;
    uint32_t session, seq;
    uint64_t key;
    size_t size;
    unsigned char body[UDP_MAX - UDP_HEADER];
} UdpPacket;

int udp_open(const char *host, const char *port, int server);
int udp_same(const UdpAddress *a, const UdpAddress *b);
uint64_t udp_nonce(void);
int udp_receive(int fd, UdpAddress *from, UdpPacket *packet);
void udp_send(int fd, const UdpAddress *to, uint32_t session, uint64_t key, uint32_t seq,
              unsigned type, const void *body, size_t size);
void udp_pack_view(ViewPacket *packet, const Race *race, const Car *car, const char *event,
                   int step, int count, int used, int limit, const Route *route);
int udp_unpack_view(const UdpPacket *packet, RaceView *view);

#endif
