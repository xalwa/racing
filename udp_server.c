#define _POSIX_C_SOURCE 200809L
#include "display.h"
#include "udp.h"
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { MAX_WATCHERS = 16, MAX_ROLES = MAX_CARS + MAX_WATCHERS, HISTORY = MAX_CARS + MAX_STEPS + 4 };
enum { JOINING, RUNNING, DRAINING };

typedef struct {
    UdpAddress address;
    uint64_t key;
    int64_t expiry;
    int online, terminal_ack;
} Peer;

static struct {
    Race race;
    Peer peers[MAX_ROLES];
    int index[MAX_CARS], places[MAX_CARS], teams[MAX_TEAMS];
    uint32_t last_move[MAX_CARS], draws[MAX_CARS], session, turn;
    unsigned char turn_body[UDP_MAX - UDP_HEADER];
    size_t turn_size;
    int fd, phase, exit_code, reason, round_open, next, active_driver;
    int awaiting, paused, budget, last_cost, turn_timeout, reconnect;
    int64_t deadline, retry, frame_at;
    uint32_t produced, published;
    ViewPacket history[HISTORY], final;
} judge;

static void send_peer(const Peer *peer, unsigned type, uint32_t seq, const void *body, size_t size) {
    udp_send(judge.fd, &peer->address, judge.session, peer->key, seq, type, body, size);
}

static void send_code(const Peer *peer, unsigned type, uint32_t code) {
    unsigned char body[4];
    tcp_put_word(body, 0, code);
    send_peer(peer, type, 0, body, sizeof(body));
}

static int peer_index(const UdpAddress *from, uint64_t key) {
    for (int i = 0; i < MAX_ROLES; i++) {
        const Peer *peer = &judge.peers[i];
        if (peer->online && peer->key == key && udp_same(from, &peer->address)) return i;
    }
    return -1;
}

static void capture(const Race *race, const Car *car, const char *event,
                    int step, int count, int used, int limit, const Route *route) {
    ViewPacket *frame = &judge.history[++judge.produced % HISTORY];
    udp_pack_view(frame, race, car, event, step, count, used, limit, route);
}

static void send_view(const Peer *peer) {
    const ViewPacket *frame = &judge.history[judge.published % HISTORY];
    if (judge.published) send_peer(peer, TCP_VIEW, judge.published, frame->data, frame->size);
}

static void publish(int64_t now) {
    while (judge.published < judge.produced && now >= judge.frame_at) {
        judge.published++;
        judge.frame_at = now + judge.race.config.delay_ms;
        for (int i = MAX_CARS; i < MAX_ROLES; i++)
            if (judge.peers[i].online) send_view(&judge.peers[i]);
    }
}

static void start_draining(int reason, int exit_code, int64_t now) {
    judge.phase = DRAINING;
    judge.reason = reason;
    judge.exit_code = exit_code;
    judge.deadline = now + UDP_FINISH_MS;
    judge.retry = now;
}

static void finish_race(int reason, int64_t now) {
    Race *race = &judge.race;
    for (int i = 0; i < race->car_count; i++)
        if (race->cars[i].status == ACTIVE) race->cars[i].status = UNFINISHED;
    int order[MAX_CARS], team_count = 0;
    create_results(race, order);
    for (int i = 0; i < race->car_count; i++) {
        const Car *car = &race->cars[order[i]];
        judge.places[car->id - 1] = i + 1;
        if (!judge.teams[car->team - 1]) judge.teams[car->team - 1] = ++team_count;
    }
    udp_pack_view(&judge.final, race, NULL, reason == TCP_COMPLETED ?
                  "все машины финишировали или сошли" : "достигнут предел раундов", 0, 0, 0, 0, NULL);
    start_draining(reason, 0, now);
}

static unsigned terminal_type(int index) {
    if (judge.reason == TCP_INTERRUPTED || judge.reason == TCP_ABORTED) return TCP_STOP;
    return index < MAX_CARS ? TCP_RESULT : TCP_STANDINGS;
}

static void send_terminal(int index) {
    Peer *peer = &judge.peers[index];
    switch (terminal_type(index)) {
        case TCP_STOP: send_code(peer, TCP_STOP, (uint32_t)judge.reason); break;
        case TCP_STANDINGS:
            send_peer(peer, TCP_STANDINGS, 0, judge.final.data, judge.final.size);
            break;
        default: {
            const Car *car = &judge.race.cars[judge.index[index]];
            uint32_t fields[] = {judge.reason, judge.race.rounds, judge.places[index],
                                 judge.teams[car->team - 1], car->status, car->distance};
            unsigned char body[sizeof(fields)];
            for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) tcp_put_word(body, i, fields[i]);
            send_peer(peer, TCP_RESULT, 0, body, sizeof(body));
            break;
        }
    }
}

static void lost_peer(int index, int64_t now) {
    judge.peers[index].online = 0;
    if (index >= MAX_CARS) {
        puts("Наблюдатель отключился.");
        return;
    }
    printf("Машина %d отключилась.\n", index + 1);
    const Car *car = &judge.race.cars[judge.index[index]];
    if (judge.phase != RUNNING || car->status != ACTIVE || car->zero_move) return;
    if (!judge.reconnect) start_draining(TCP_ABORTED, 1, now);
    else if (judge.awaiting && judge.active_driver == index && !judge.paused) {
        judge.paused = 1;
        judge.deadline = now + 1000 * judge.reconnect;
        printf("Ход %u ждёт возврата машины %d.\n", (unsigned)judge.turn, index + 1);
    }
}

static void register_peer(const UdpAddress *from, const UdpPacket *packet, int existing, int64_t now) {
    Peer requester = {.address = *from, .key = packet->key, .expiry = now + UDP_LEASE_MS, .online = 1};
    if (judge.phase == DRAINING) {
        if (existing >= 0) send_terminal(existing);
        return;
    }
    int index;
    if (packet->type == TCP_HELLO && packet->size == 4) {
        uint32_t id = tcp_get_word(packet->body, 0);
        if (!id || id > (uint32_t)judge.race.car_count) { send_code(&requester, TCP_ERROR, TCP_BAD_ID); return; }
        index = (int)id - 1;
        if (existing >= 0 && existing != index) return;
        if (existing < 0 && judge.peers[index].online) { send_code(&requester, TCP_ERROR, TCP_ID_BUSY); return; }
        if (existing < 0 && judge.phase == RUNNING && !judge.reconnect) {
            send_code(&requester, TCP_ERROR, TCP_ALREADY_STARTED);
            return;
        }
    } else if (packet->type == TCP_WATCH && packet->size == 0) {
        if (existing >= 0 && existing < MAX_CARS) return;
        index = existing;
        if (index < 0) {
            for (index = MAX_CARS; index < MAX_ROLES && judge.peers[index].online; index++) {}
            if (index == MAX_ROLES) { send_code(&requester, TCP_ERROR, TCP_WATCH_FULL); return; }
        }
    } else return;
    judge.peers[index] = requester;
    if (index >= MAX_CARS) {
        if (existing < 0) puts("Наблюдатель подключился.");
        send_view(&judge.peers[index]);
    } else {
        unsigned char body[16];
        tcp_put_word(body, 0, (uint32_t)index + 1);
        tcp_put_word(body, 1, judge.race.config.seed);
        tcp_put_word(body, 2, (uint32_t)judge.race.config.strategy);
        tcp_put_word(body, 3, judge.draws[index]);
        send_peer(&judge.peers[index], TCP_WELCOME, 0, body, sizeof(body));
        if (existing < 0) printf("Машина %d %s.\n", index + 1, judge.phase == RUNNING ? "вернулась" : "подключилась");
    }
}

static void receive_move(int index, const UdpPacket *packet, int64_t now) {
    Peer *peer = &judge.peers[index];
    if (!packet->seq || packet->size > MAX_STEPS) return;
    if (packet->seq == judge.last_move[index]) {
        send_peer(peer, UDP_ACK, packet->seq, NULL, 0);
        return;
    }
    if (!judge.awaiting || judge.paused || index != judge.active_driver || packet->seq != judge.turn) return;
    Race *race = &judge.race;
    Route route = {.count = (int)packet->size};
    for (size_t i = 0; i < packet->size; i++) route.directions[i] = packet->body[i];
    int car = judge.index[index], blocked;
    if (!validate_route(race, &race->cars[car], judge.budget, &route, &blocked)) {
        send_code(peer, TCP_ERROR, TCP_BAD_ROUTE);
        start_draining(TCP_ABORTED, 1, now);
        return;
    }
    judge.last_cost = apply_turn(race, car, judge.budget, &route, blocked);
    judge.last_move[index] = packet->seq;
    if (race->config.strategy == RANDOM) judge.draws[index] += (uint32_t)route.count;
    judge.next++;
    judge.awaiting = 0;
    judge.deadline = 0;
    send_peer(peer, UDP_ACK, packet->seq, NULL, 0);
    printf("Ход %u получен от машины %d. Шагов: %d, стоимость: %d.\n",
           (unsigned)packet->seq, index + 1, route.count, route.cost);
}

static void receive_packet(const UdpAddress *from, const UdpPacket *packet, int64_t now) {
    if (!packet->key || (packet->session && packet->session != judge.session)) return;
    int index = peer_index(from, packet->key);
    if (!packet->session) {
        if (packet->seq == 0) register_peer(from, packet, index, now);
        return;
    }
    if (index < 0) return;
    Peer *peer = &judge.peers[index];
    if (judge.phase == DRAINING) {
        if (packet->type == UDP_ACK && !packet->seq && packet->size == 1 &&
            packet->body[0] == terminal_type(index)) peer->terminal_ack = 1;
        return;
    }
    peer->expiry = now + UDP_LEASE_MS;
    if (packet->type == UDP_BYE && !packet->size) lost_peer(index, now);
    if (packet->type == UDP_PING && !packet->size) {
        send_peer(peer, UDP_PONG, 0, NULL, 0);
        if (index >= MAX_CARS) send_view(peer);
    }
    if (packet->type == TCP_MOVE && index < MAX_CARS && judge.phase == RUNNING) receive_move(index, packet, now);
}

static void tick_race(int64_t now) {
    Race *race = &judge.race;
    if (judge.phase == JOINING) {
        for (int i = 0; i < race->car_count; i++) {
            if (!judge.peers[i].online) {
                if (now >= judge.deadline) {
                    fputs("Истекло время ожидания состава.\n", stderr);
                    start_draining(TCP_ABORTED, 1, now);
                }
                return;
            }
        }
        judge.phase = RUNNING;
        judge.deadline = 0;
    }
    if (!judge.awaiting && judge.published == judge.produced) {
        if (!judge.round_open) {
            int active = active_count(race);
            if (!active || race->rounds >= race->config.max_rounds) {
                finish_race(active ? TCP_ROUND_LIMIT : TCP_COMPLETED, now);
                return;
            }
            begin_round(race);
            judge.round_open = 1;
            judge.next = 0;
            return;
        }
        if (judge.next == race->order_count) {
            end_round(race);
            judge.round_open = 0;
            return;
        }
        Car *car = &race->cars[race->order[judge.next]];
        judge.budget = judge.next == 0 ? 4 : judge.last_cost + (judge.next == 1 ? 2 : 1);
        judge.active_driver = car->id - 1;
        judge.turn++;
        judge.awaiting = 1;
        judge.paused = !judge.peers[judge.active_driver].online;
        judge.deadline = now + 1000 * (judge.paused ? judge.reconnect : judge.turn_timeout);
        judge.retry = now;
        judge.turn_size = pack_turn(judge.turn_body, race, car, judge.turn, judge.budget);
        printf("Ход %u назначен машине %d. Раунд: %d, бюджет: %d.\n",
               (unsigned)judge.turn, car->id, race->rounds, judge.budget);
    }
    if (!judge.awaiting) return;
    Peer *peer = &judge.peers[judge.active_driver];
    if (now >= judge.deadline) {
        if (!judge.paused && judge.reconnect) {
            lost_peer(judge.active_driver, now);
        } else {
            fputs(judge.paused ? "Истекло время ожидания возврата.\n" : "Истекло время ожидания хода.\n", stderr);
            start_draining(TCP_ABORTED, 1, now);
        }
        return;
    }
    if (judge.paused && peer->online) {
        judge.paused = 0;
        judge.deadline = now + 1000 * judge.turn_timeout;
        judge.retry = now;
        printf("Ход %u выдан повторно машине %d.\n", (unsigned)judge.turn, judge.active_driver + 1);
    }
    if (!judge.paused && now >= judge.retry) {
        send_peer(peer, TCP_TURN, judge.turn, judge.turn_body, judge.turn_size);
        judge.retry = now + UDP_RETRY_MS;
    }
}

static int run_server(void) {
    for (;;) {
        int64_t now = tcp_now_ms();
        if (judge.phase != DRAINING && interruption_requested())
            start_draining(TCP_INTERRUPTED, 128 + interruption_requested(), now);
        if (judge.phase != DRAINING) {
            for (int i = 0; i < MAX_ROLES && judge.phase != DRAINING; i++)
                if (judge.peers[i].online && now >= judge.peers[i].expiry) lost_peer(i, now);
        }
        if (judge.phase != DRAINING) {
            publish(now);
            tick_race(now);
        }
        if (judge.phase == DRAINING) {
            int remaining = 0;
            for (int i = 0; i < MAX_ROLES; i++) {
                if (!judge.peers[i].online || judge.peers[i].terminal_ack) continue;
                remaining++;
                if (now >= judge.retry) send_terminal(i);
            }
            if (!remaining || now >= judge.deadline) return judge.exit_code;
            if (now >= judge.retry) judge.retry = now + UDP_RETRY_MS;
        }
        int64_t wake = now + 50;
        if (judge.phase != DRAINING && judge.published < judge.produced && judge.frame_at < wake)
            wake = judge.frame_at;
        struct pollfd pfd = {.fd = judge.fd, .events = POLLIN};
        int ready = poll(&pfd, 1, wake > now ? (int)(wake - now) : 0);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0 || (pfd.revents & POLLNVAL)) return 1;
        for (int i = 0; ready > 0 && i < 64; i++) {
            UdpAddress address;
            UdpPacket packet;
            int status = udp_receive(judge.fd, &address, &packet);
            if (status <= 0) break;
            if (status == 1) receive_packet(&address, &packet, tcp_now_ms());
        }
    }
}

static int parse_options(int argc, char **argv, Config *config, int *join, int *turn, int *reconnect) {
    struct { const char *name; int *value; uint32_t min, max; } options[] = {
        {"--teams", &config->teams, 1, MAX_TEAMS}, {"--cars", &config->cars_per_team, 1, MAX_CARS_PER_TEAM},
        {"--lanes", &config->lanes, 1, MAX_LANES}, {"--length", &config->length, 3, MAX_LENGTH},
        {"--laps", &config->laps, 1, 100}, {"--rounds", &config->max_rounds, 1, 10000},
        {"--wait", join, 1, 60}, {"--turn-timeout", turn, 1, 60},
        {"--reconnect", reconnect, 0, 60}, {"--delay", &config->delay_ms, 0, 5000}
    };
    uint32_t number;
    if (argc < 3 || !tcp_number(argv[2], 1, 65535, &number) || (argc - 3) % 2) return 0;
    for (int i = 3; i < argc; i += 2) {
        const char *key = argv[i], *value = argv[i + 1];
        if (!strcmp(key, "--strategy")) {
            if (!strcmp(value, "greedy")) config->strategy = GREEDY;
            else if (!strcmp(value, "random")) config->strategy = RANDOM;
            else return 0;
        } else if (!strcmp(key, "--seed")) {
            if (!tcp_number(value, 0, UINT32_MAX, &number)) return 0;
            config->seed = number;
        } else {
            size_t j = 0, count = sizeof(options) / sizeof(options[0]);
            while (j < count && strcmp(key, options[j].name)) j++;
            if (j == count || !tcp_number(value, options[j].min, options[j].max, &number)) return 0;
            *options[j].value = (int)number;
        }
    }
    return config->length > config->teams * config->cars_per_team;
}

static void usage(FILE *stream, const char *name) {
    fprintf(stream, "Судья UDP (ИДЗ 5): %s IP PORT [параметры]\n"
        "  --teams 1..8  --cars 1..4  --lanes 1..6  --length 3..120\n"
        "  --laps 1..100  --rounds 1..10000  --seed N  --strategy greedy|random\n"
        "  --wait 1..60  --turn-timeout 1..60 (секунды, по умолчанию 10)\n"
        "  --delay 0..5000 мс на кадр (по умолчанию 120)\n"
        "  --reconnect 0..60 с на возврат машины (0 отключает, по умолчанию 0)\n"
        "Длина дорожки должна быть больше общего числа машин.\n", name);
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--help")) { usage(stdout, argv[0]); return 0; }
    Config config = {.teams = 3, .cars_per_team = 2, .lanes = 4, .length = 24,
        .laps = 2, .max_rounds = 100, .strategy = GREEDY, .seed = 1, .delay_ms = 120};
    int join = 10, turn = 10, reconnect = 0;
    if (!parse_options(argc, argv, &config, &join, &turn, &reconnect)) { usage(stderr, argv[0]); return 1; }
    struct sigaction action = {.sa_handler = handle_interrupt};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) < 0 || sigaction(SIGTERM, &action, NULL) < 0) {
        perror("sigaction"); return 1;
    }
    uint64_t nonce = udp_nonce();
    if (!nonce) { perror("Идентификатор сессии"); return 1; }
    judge.session = (uint32_t)nonce;
    if (!judge.session) judge.session = (uint32_t)(nonce >> 32);
    judge.fd = udp_open(argv[1], argv[2], 1);
    if (judge.fd < 0) { perror("Сокет судьи UDP"); return 1; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    quiet = 1;
    srand(config.seed);
    judge.turn_timeout = turn;
    judge.reconnect = reconnect;
    judge.deadline = tcp_now_ms() + 1000 * join;
    initialize_race(&judge.race, config);
    for (int i = 0; i < judge.race.car_count; i++) judge.index[judge.race.cars[i].id - 1] = i;
    frame_sink = capture;
    capture(&judge.race, NULL, "Стартовая расстановка", 0, 0, 0, 0, NULL);
    printf("Судья UDP слушает %s, порт %s. Ожидается машин: %d.\n", argv[1], argv[2], judge.race.car_count);
    int status = run_server();
    close(judge.fd);
    return status;
}
