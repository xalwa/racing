#define _POSIX_C_SOURCE 200809L
#include "display.h"
#include "udp.h"
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef RACE_WATCH
#define RACE_WATCH 0
#endif

typedef struct {
    int fd, ready, pending, result;
    uint64_t key;
    uint32_t session, id, seq;
    int64_t last_seen, control_at, retry, done_at;
    Race race;
    Car car;
    Route route;
} Client;

static void send_packet(const Client *client, unsigned type, uint32_t seq, const void *body, size_t size) {
    udp_send(client->fd, NULL, client->session, client->key, seq, type, body, size);
}

static void send_move(Client *client, int64_t now) {
    unsigned char body[MAX_STEPS];
    for (int i = 0; i < client->route.count; i++) body[i] = (unsigned char)client->route.directions[i];
    send_packet(client, TCP_MOVE, client->seq, body, (size_t)client->route.count);
    client->retry = now + UDP_RETRY_MS;
}

static int welcome(Client *client, const UdpPacket *packet) {
    if (packet->size != 16 || tcp_get_word(packet->body, 0) != client->id ||
        tcp_get_word(packet->body, 2) > RANDOM || tcp_get_word(packet->body, 3) > 10000 * MAX_STEPS) return 0;
    if (client->ready) return 1;
    client->ready = 1;
    client->session = packet->session;
    client->race.config.strategy = (int)tcp_get_word(packet->body, 2);
    srand(tcp_get_word(packet->body, 1) + client->id);
    uint32_t draws = tcp_get_word(packet->body, 3);
    for (uint32_t i = 0; i < draws; i++) rand();
    printf("Машина %u подключена по UDP.\n", (unsigned)client->id);
    return 1;
}

static void do_turn(Client *client, const UdpPacket *packet, int64_t now) {
    if (packet->seq < client->seq) return;
    if (packet->seq == client->seq && client->seq) {
        send_move(client, now);
        return;
    }
    const TcpFrame frame = {packet->type, packet->size, packet->body};
    uint32_t seq;
    int budget, blocked;
    if (!unpack_turn(&frame, &client->race, &client->car, &seq, &budget) || seq != packet->seq) return;
    client->seq = seq;
    client->route = choose_route(&client->race, &client->car, budget, &blocked);
    client->pending = 1;
    static const char *names[] = {"вперёд", "внутрь", "наружу"};
    printf("Ход %u, раунд %d, бюджет %d. Маршрут:", (unsigned)seq, client->race.rounds, budget);
    for (int i = 0; i < client->route.count; i++) printf(" %s", names[client->route.directions[i]]);
    if (!client->route.count) printf(" нулевой ход");
    printf(". Стоимость %d.\n", client->route.cost);
    send_move(client, now);
}

static void show_view(const RaceView *view) {
    const Race *race = &view->race;
    const Car *car = view->focus < 0 ? NULL : &race->cars[view->focus];
    if (animation) {
        draw_frame(race, car, view->event, view->step, view->count, view->used, view->limit, &view->route);
        return;
    }
    printf("Раунд %d. %s\n", race->rounds, view->event);
    if (car) printf("Машина %d, дорожка %d, клетка %d. Шаг %d/%d, потрачено %d из %d.\n",
                    car->id, car->lane + 1, car->position + 1, view->step, view->count, view->used, view->limit);
    print_positions(race);
}

static int print_terminal(Client *client, const UdpPacket *packet) {
    if (packet->type == TCP_STOP && packet->size == 4) {
        uint32_t reason = tcp_get_word(packet->body, 0);
        if (reason != TCP_INTERRUPTED && reason != TCP_ABORTED) return 0;
        stop_animation();
        puts(reason == TCP_INTERRUPTED ? "Судья остановил гонку." : "Судья завершил гонку с ошибкой.");
        client->result = reason == TCP_ABORTED;
        return 1;
    }
    if (RACE_WATCH && packet->type == TCP_STANDINGS) {
        RaceView view;
        if (!udp_unpack_view(packet, &view)) return 0;
        stop_animation();
        print_results(&view.race, view.event);
        return 1;
    }
    if (!RACE_WATCH && packet->type == TCP_RESULT && packet->size == 24) {
        uint32_t status = tcp_get_word(packet->body, 4);
        uint32_t reason = tcp_get_word(packet->body, 0);
        if (status < FINISHED || status > UNFINISHED || (reason != TCP_COMPLETED && reason != TCP_ROUND_LIMIT)) return 0;
        printf("Итог машины %u: %s, место %u, место команды %u, продвижение %d. Раундов: %u.\n",
               (unsigned)client->id, status_name((int)status), (unsigned)tcp_get_word(packet->body, 2),
               (unsigned)tcp_get_word(packet->body, 3), (int)tcp_get_signed(packet->body, 5),
               (unsigned)tcp_get_word(packet->body, 1));
        return 1;
    }
    return 0;
}

static int handle_packet(Client *client, const UdpPacket *packet, int64_t now) {
    if (!packet->session || packet->key != client->key ||
        (client->session && packet->session != client->session)) return 1;
    if (packet->type == TCP_STOP || packet->type == TCP_RESULT || packet->type == TCP_STANDINGS) {
        if (!client->done_at) {
            if (!print_terminal(client, packet)) return 1;
            client->session = packet->session;
            client->done_at = now + 3 * UDP_RETRY_MS;
        }
        unsigned char type = (unsigned char)packet->type;
        send_packet(client, UDP_ACK, 0, &type, 1);
        return 1;
    }
    if (client->done_at) return 1;
    if (packet->type == TCP_ERROR && packet->size == 4) {
        stop_animation();
        fprintf(stderr, "Судья отклонил запрос (код %u).\n", (unsigned)tcp_get_word(packet->body, 0));
        return 0;
    }
    if (RACE_WATCH && packet->type == TCP_VIEW && packet->seq > client->seq) {
        RaceView view;
        if (!udp_unpack_view(packet, &view)) return 1;
        client->ready = 1;
        client->session = packet->session;
        client->seq = packet->seq;
        show_view(&view);
    }
    if (!RACE_WATCH && packet->type == TCP_WELCOME && !welcome(client, packet)) return 1;
    if (!client->ready) return 1;
    client->last_seen = now;
    if (!RACE_WATCH && packet->type == TCP_TURN) do_turn(client, packet, now);
    if (packet->type == UDP_ACK && !packet->size && packet->seq == client->seq) client->pending = 0;
    return 1;
}

static int run_client(Client *client) {
    unsigned char hello[4];
    tcp_put_word(hello, 0, client->id);
    client->last_seen = tcp_now_ms();
    while (!interruption_requested()) {
        int64_t now = tcp_now_ms();
        if (client->done_at && now >= client->done_at) return client->result;
        if (!client->done_at) {
            if (now - client->last_seen >= 2 * UDP_LEASE_MS) {
                fputs("Судья UDP не отвечает.\n", stderr);
                return 1;
            }
            if (now >= client->control_at) {
                if (client->ready) send_packet(client, UDP_PING, 0, NULL, 0);
                else if (RACE_WATCH) send_packet(client, TCP_WATCH, 0, NULL, 0);
                else send_packet(client, TCP_HELLO, 0, hello, sizeof(hello));
                client->control_at = now + (client->ready ? UDP_PING_MS : UDP_RETRY_MS);
            }
            if (client->pending && now >= client->retry) send_move(client, now);
        }
        struct pollfd pfd = {.fd = client->fd, .events = POLLIN};
        int ready = poll(&pfd, 1, 50);
        if (ready < 0 || !ready) continue;
        for (int i = 0; i < 32; i++) {
            UdpPacket packet;
            int status = udp_receive(client->fd, NULL, &packet);
            if (status <= 0) break;
            if (status == 1 && !handle_packet(client, &packet, tcp_now_ms())) return 1;
        }
    }
    if (client->session && !client->done_at)
        for (int i = 0; i < 3; i++) send_packet(client, UDP_BYE, 0, NULL, 0);
    return 128 + interruption_requested();
}

int main(int argc, char **argv) {
    int help = argc == 2 && !strcmp(argv[1], "--help");
    uint32_t id = 0;
    if (help || (RACE_WATCH ? argc < 3 || argc > 4 || (argc == 4 && strcmp(argv[3], "--no-animation"))
                            : argc != 4 || !tcp_number(argv[3], 1, MAX_CARS, &id))) {
        fprintf(help ? stdout : stderr, RACE_WATCH ? "%s IP PORT [--no-animation]\n" : "%s IP PORT ID\n", argv[0]);
        return help ? 0 : 1;
    }
    struct sigaction action = {.sa_handler = handle_interrupt};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) < 0 || sigaction(SIGTERM, &action, NULL) < 0) {
        perror("sigaction"); return 1;
    }
    int fd = udp_open(argv[1], argv[2], 0);
    if (fd < 0) { perror("Сокет клиента UDP"); return 1; }
    uint64_t key = udp_nonce();
    if (!key) { perror("Идентификатор клиента"); close(fd); return 1; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *term = getenv("TERM");
    animation = RACE_WATCH && argc == 3 && isatty(STDOUT_FILENO) && (!term || strcmp(term, "dumb"));
    start_animation();
    Client client = {.fd = fd, .key = key, .id = id, .car = {.id = (int)id, .status = ACTIVE}};
    int status = run_client(&client);
    stop_animation();
    close(fd);
    return status;
}
