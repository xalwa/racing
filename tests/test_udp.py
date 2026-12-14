"""Проверки UDP на localhost. Посредники изменяют только пакеты тестовой гонки."""
import errno
import os
from pathlib import Path
import pty
import re
import select
import signal
import socket
import struct
import subprocess
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
HEADER = struct.Struct("!2sBBIQII")
HELLO, WELCOME, TURN, MOVE, RESULT, ERROR, WATCH, VIEW, STANDINGS, STOP, ACK, PING, _, BYE = range(1, 15)


def wait_for(predicate, seconds=6):
    limit = time.monotonic() + seconds
    while time.monotonic() < limit:
        if predicate():
            return
        time.sleep(0.01)
    raise AssertionError("Истекло время проверки")


class Game:
    def __init__(self, path, *options, address="127.0.0.1", tcp=False):
        self.address, self.options, self.tcp = address, options, tcp
        self.family = socket.AF_INET6 if ":" in address else socket.AF_INET
        self.prefix = "race-" if tcp else "race-udp-"
        self.path = path
        self.children = []
        self.sockets = []
        self.relays = []
        with socket.socket(self.family, socket.SOCK_STREAM if tcp else socket.SOCK_DGRAM) as probe:
            probe.bind((address, 0))
            self.port = probe.getsockname()[1]

    def __enter__(self):
        try:
            self.server = self.run("server", "--delay", "0", *self.options)
            wait_for(lambda: "Ожидается машин:" in self.output(self.server) or self.server.poll() is not None)
            assert self.server.poll() is None, self.error(self.server)
            return self
        except BaseException:
            self.__exit__()
            raise

    def __exit__(self, *exc):
        for relay in self.relays:
            relay.stop.set()
            relay.thread.join(1)
        for peer in self.sockets:
            peer.close()
        for child in self.children:
            if child.poll() is None:
                child.kill()
            child.wait(timeout=5)

    def run(self, role, *args, port=None, tty=None):
        out_name = self.path / f"{self.port}-{len(self.children)}.out"
        err_name = out_name.with_suffix(".err")
        with out_name.open("w") as out, err_name.open("w") as err:
            child = subprocess.Popen([ROOT / (self.prefix + role), self.address, str(port or self.port), *args],
                                     stdout=out if tty is None else tty, stderr=err,
                                     env={**os.environ, "TERM": "xterm"})
        child.output_path, child.error_path = out_name, err_name
        self.children.append(child)
        return child

    def output(self, child):
        return child.output_path.read_text(errors="replace")

    def error(self, child):
        return child.error_path.read_text(errors="replace")

    def expect(self, child, status=0):
        assert child.wait(timeout=15) == status, (self.output(child)[-2500:], self.error(child))

    def peer(self):
        peer = socket.socket(self.family, socket.SOCK_DGRAM)
        self.sockets.append(peer)
        peer.connect((self.address, self.port))
        peer.settimeout(4)
        return peer

    def relay(self, change):
        result = Relay(self, change)
        self.relays.append(result)
        return result


def pack(kind, key, session=0, seq=0, body=b""):
    return HEADER.pack(b"RU", 1, kind, session, key, seq, len(body)) + body


def fields(data):
    magic, version, kind, session, key, seq, length = HEADER.unpack_from(data)
    assert magic == b"RU" and version == 1 and len(data) == HEADER.size + length and len(data) <= 1200
    return kind, session, key, seq, data[HEADER.size:]


def receive(peer, *accepted):
    for _i in range(160):
        kind, session, key, seq, body = fields(peer.recv(4096))
        if kind in accepted:
            return kind, session, key, seq, body
    raise AssertionError("Не пришло ожидаемое сообщение")


class Relay:
    def __init__(self, game, change):
        self.socket = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        game.sockets.append(self.socket)
        self.socket.bind(("127.0.0.1", 0))
        self.port = self.socket.getsockname()[1]
        self.stop = threading.Event()
        self.thread = threading.Thread(target=self.forward, args=((game.address, game.port), change), daemon=True)
        self.thread.start()

    def forward(self, server, change):
        self.socket.settimeout(0.06)
        client = None
        while not self.stop.is_set():
            try:
                data, source = self.socket.recvfrom(4096)
            except TimeoutError:
                continue
            if source != server:
                client = source
            downstream = source == server
            target = client if downstream else server
            for packet in change(downstream, data):
                self.socket.sendto(packet, target)


def summary(game, watcher, drivers):
    game.expect(game.server)
    for client in (watcher, *drivers):
        game.expect(client)
    output = game.output(game.server)
    turns = re.findall(r"Ход (\d+) назначен машине (\d+)\. Раунд: (\d+), бюджет: (\d+)", output)
    moves = re.findall(r"Ход (\d+) получен от машины (\d+)\. Шагов: (\d+), стоимость: (\d+)", output)
    ranks = game.output(watcher).partition("Результаты машин:")[2]
    assert ranks and len(moves) == len(turns)
    return turns, moves, ranks


def equivalent(folder, options, cars, address="127.0.0.1"):
    results = []
    for tcp in (True, False):
        with Game(folder, *options, tcp=tcp, address=address) as game:
            watcher = game.run("watch", "--no-animation")
            wait_for(lambda: "Наблюдатель подключился." in game.output(game.server))
            drivers = [game.run("driver", str(i)) for i in range(cars, 0, -1)]
            results.append(summary(game, watcher, drivers))
    assert results[0] == results[1]
    count = len(results[1][0])
    print(f"TCP и UDP, {address}: {cars} машин, {count} ходов, результаты совпали.")
    return results[1]


def fault_test(folder, reference):
    seen = set()
    saved = {}

    def impair(downstream, data):
        kind, _session, _key, seq, body = fields(data)
        if ((downstream and kind in (WELCOME, TURN, RESULT)) or (not downstream and kind in (HELLO, MOVE))
                or (downstream and kind == ACK and seq) or (not downstream and kind == ACK and not seq)):
            key = downstream, kind
            if key not in seen:
                seen.add(key)
                return []
        if not downstream and kind == MOVE:
            if "first" not in saved:
                saved["first"] = data
                return [data, data]
            if data != saved["first"] and "reordered" not in saved:
                saved["reordered"] = data
                return [data, saved["first"]]
        return [data]

    with Game(folder) as game:
        watcher = game.run("watch", "--no-animation")
        wait_for(lambda: "Наблюдатель подключился." in game.output(game.server))
        relay = game.relay(impair)
        drivers = [game.run("driver", "1", port=relay.port)] + [game.run("driver", str(i)) for i in range(2, 7)]
        assert summary(game, watcher, drivers) == reference
        assert {(True, WELCOME), (True, TURN), (True, ACK), (True, RESULT),
                (False, HELLO), (False, MOVE), (False, ACK)} <= seen and saved.get("reordered")
    print("Потери регистрации, хода, подтверждения и результата, дубли и поздний ход не изменили итог.")


def observe(folder):
    with Game(folder, "--teams", "1", "--cars", "1", "--rounds", "1", "--delay", "40") as game:
        first = game.peer()
        first.send(pack(WATCH, 51))
        _, session, _, start, _ = receive(first, VIEW)
        driver = game.peer()
        driver.send(pack(HELLO, 77, body=struct.pack("!I", 1)))
        receive(driver, WELCOME)
        receive(driver, TURN)
        _, _, _, current, _ = receive(first, VIEW)
        assert current > start
        first.send(pack(BYE, 51, session))
        wait_for(lambda: "Наблюдатель отключился." in game.output(game.server))
        second = game.peer()
        second.send(pack(WATCH, 52))
        _, _, _, fresh, view = receive(second, VIEW)
        assert fresh >= current and struct.unpack_from("!I", view)[0] == 1
        master, slave = pty.openpty()
        held = []

        def reorder(downstream, data):
            if downstream and fields(data)[0] == VIEW:
                seq = fields(data)[3]
                if seq == fresh + 1 and not held:
                    held.append(data)
                    return []
                if seq == fresh + 2 and held:
                    return [data, data, held[0]]
            return [data]

        try:
            relay = game.relay(reorder)
            watcher = game.run("watch", port=relay.port, tty=slave)
            os.close(slave)
            slave = -1
            wait_for(lambda: game.output(game.server).count("Наблюдатель подключился.") == 3)
            driver.send(pack(MOVE, 77, session, 1, bytes(4)))
            positions = []
            while True:
                kind, _, key, _, view = receive(second, VIEW, STANDINGS)
                if kind == STANDINGS:
                    second.send(pack(ACK, key, session, 0, bytes([STANDINGS])))
                    break
                values = struct.unpack_from("!17I", view)
                if values[8] == 1 and values[9] > 0:
                    positions.append((values[9], struct.unpack_from("!I", view, 19 * 4)[0]))
            assert positions == [(1, 0), (2, 1), (3, 2), (4, 3)]
            receive(driver, RESULT)
            driver.send(pack(ACK, 77, session, 0, bytes([RESULT])))
            rendered = bytearray()
            until = time.monotonic() + 5
            while time.monotonic() < until:
                if not select.select([master], [], [], 0.1)[0]:
                    continue
                try:
                    rendered.extend(os.read(master, 16384))
                except OSError:
                    break
            game.expect(watcher)
            game.expect(game.server)
            text = rendered.decode()
            assert held and text.count("Шаг 1/4") == 1 and "Шаг 4/4" in text
            assert "\x1b[?1049h" in text and "\x1b[?1049l" in text
        finally:
            os.close(master)
            if slave >= 0:
                os.close(slave)
    print("Два зрителя, выход и повторный вход, четыре позиции по клеткам и кадры не по порядку проверены.")


def reconnect_and_stop(folder):
    with Game(folder, "--teams", "1", "--cars", "1", "--rounds", "2", "--reconnect", "5") as game:
        old = game.peer()
        old.send(pack(HELLO, 70, body=struct.pack("!I", 1)))
        _, session, _, _, _ = receive(old, WELCOME)
        receive(old, TURN)
        old.send(pack(MOVE, 70, session, 1, bytes(4)))
        _, _, _, seq, pending = receive(old, TURN)
        assert seq == 2
        old.close()  # Никакого BYE: сервер должен заметить истечение срока активности.
        wait_for(lambda: "ждёт возврата машины 1" in game.output(game.server))
        new = game.peer()
        new.send(pack(HELLO, 71, body=struct.pack("!I", 1)))
        receive(new, WELCOME)
        assert receive(new, TURN)[3:] == (2, pending)
        new.send(pack(MOVE, 71, session, 2, bytes(4)))
        receive(new, RESULT)
        new.send(pack(ACK, 71, session, 0, bytes([RESULT])))
        game.expect(game.server)
        assert game.output(game.server).count("Ход 1 получен") == game.output(game.server).count("Ход 2 получен") == 1

    with Game(folder, "--teams", "1", "--cars", "2", "--wait", "30") as game:
        dropped = []
        def drop_stop(downstream, data):
            if downstream and fields(data)[0] == STOP and not dropped:
                dropped.append(True)
                return []
            return [data]
        relay = game.relay(drop_stop)
        driver = game.run("driver", "1", port=relay.port)
        watcher = game.run("watch", "--no-animation")
        wait_for(lambda: "подключена по UDP" in game.output(driver) and "Наблюдатель подключился." in game.output(game.server))
        game.server.send_signal(signal.SIGINT)
        game.expect(game.server, 130)
        for child in (driver, watcher):
            game.expect(child)
            assert "Судья остановил гонку." in game.output(child)
        assert dropped
    print("Возврат после молчания клиента, прежний TURN и повтор STOP после потери проверены.")


with tempfile.TemporaryDirectory() as name:
    folder = Path(name)
    reference = equivalent(folder, [], 6)
    equivalent(folder, ["--strategy", "random", "--seed", "7"], 6)
    equivalent(folder, ["--teams", "8", "--cars", "4", "--lanes", "6", "--length", "120",
                        "--laps", "1", "--rounds", "1"], 32)
    try:
        equivalent(folder, ["--teams", "1", "--cars", "2", "--length", "3", "--laps", "1"], 2, "::1")
    except OSError as error:
        if error.errno not in (errno.EAFNOSUPPORT, errno.EADDRNOTAVAIL):
            raise
        print("IPv6 пропущен: ::1 недоступен.")
    fault_test(folder, reference)
    observe(folder)
    reconnect_and_stop(folder)
