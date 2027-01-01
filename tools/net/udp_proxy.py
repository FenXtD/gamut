#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""A UDP proxy that delays, drops, reorders and duplicates datagrams on real sockets (ADR-2617).

Clients send to --listen; each client address gets its own upstream socket to --target, so the
server sees one peer per client, as through a NAT. Both directions get the same conditions,
drawn from one seeded random stream per direction, so runs repeat for a given packet order.

    udp_proxy.py --listen 127.0.0.1:47001 --target 127.0.0.1:47000 \
        --latency 50 --jitter 10 --loss 0.02 --reorder 0.01 --reorder-ms 30 --duplicate 0.005

On SIGTERM/SIGINT, or after --duration seconds, it writes its counters as JSON to --stats
(or stdout). The soak driver (tools/net/soak.py) starts it.
"""
from __future__ import annotations

import argparse
import heapq
import json
import random
import selectors
import signal
import socket
import sys
import time


def parse_addr(text: str) -> tuple[str, int]:
    host, _, port = text.rpartition(":")
    return (host or "127.0.0.1", int(port))


class Direction:
    def __init__(self, args: argparse.Namespace, seed: int):
        self.latency = args.latency / 1000.0
        self.jitter = args.jitter / 1000.0
        self.loss = args.loss
        self.reorder = args.reorder
        self.reorder_s = args.reorder_ms / 1000.0
        self.duplicate = args.duplicate
        self.rng = random.Random(seed)
        self.stats = {"received": 0, "sent": 0, "dropped": 0, "reordered": 0, "duplicated": 0, "bytes": 0}
        self.last_due = 0.0

    def schedule(self, now: float) -> list[float]:
        """Departure times for one datagram (empty when it is dropped)."""
        self.stats["received"] += 1
        if self.rng.random() < self.loss:
            self.stats["dropped"] += 1
            return []
        due = now + self.latency + self.rng.random() * self.jitter
        # Jitter alone must not reorder (a real link's queue keeps order); reordering is its own
        # probability: the datagram is held back so later ones overtake it.
        due = max(due, self.last_due)
        self.last_due = due
        if self.rng.random() < self.reorder:
            self.stats["reordered"] += 1
            due += self.reorder_s
        times = [due]
        if self.rng.random() < self.duplicate:
            self.stats["duplicated"] += 1
            times.append(due + self.rng.random() * 0.005)
        return times


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--listen", required=True, help="host:port clients send to")
    ap.add_argument("--target", required=True, help="host:port of the server")
    ap.add_argument("--latency", type=float, default=0.0, help="one-way delay, ms")
    ap.add_argument("--jitter", type=float, default=0.0, help="extra delay 0..jitter, ms")
    ap.add_argument("--loss", type=float, default=0.0, help="probability a datagram is dropped")
    ap.add_argument("--reorder", type=float, default=0.0, help="probability a datagram is held back")
    ap.add_argument("--reorder-ms", type=float, default=30.0, help="how long a reordered datagram is held back")
    ap.add_argument("--duplicate", type=float, default=0.0, help="probability a datagram is sent twice")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--duration", type=float, default=0.0, help="stop after this many seconds (0 = until signalled)")
    ap.add_argument("--stats", help="write the counters to this JSON file at exit")
    args = ap.parse_args()

    listen = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    listen.bind(parse_addr(args.listen))
    listen.setblocking(False)
    target = parse_addr(args.target)
    sel = selectors.DefaultSelector()
    sel.register(listen, selectors.EVENT_READ, None)
    up = Direction(args, args.seed)            # client -> server
    down = Direction(args, args.seed * 7919 + 1)  # server -> client
    upstream: dict[tuple[str, int], socket.socket] = {}
    queue: list[tuple[float, int, socket.socket, bytes, tuple[str, int], Direction]] = []
    order = 0
    stop = False

    def on_signal(*_):
        nonlocal stop
        stop = True

    signal.signal(signal.SIGTERM, on_signal)
    signal.signal(signal.SIGINT, on_signal)
    started = time.monotonic()
    while not stop:
        now = time.monotonic()
        if args.duration and now - started >= args.duration:
            break
        timeout = 0.05
        if queue:
            timeout = max(0.0, min(timeout, queue[0][0] - now))
        for key, _ in sel.select(timeout):
            sock: socket.socket = key.fileobj  # type: ignore[assignment]
            client = key.data
            while True:
                try:
                    data, addr = sock.recvfrom(65536)
                except (BlockingIOError, InterruptedError):
                    break
                except ConnectionError:
                    continue
                now = time.monotonic()
                if client is None:  # from a client: forward upstream through its own socket
                    s = upstream.get(addr)
                    if s is None:
                        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                        s.bind(("127.0.0.1" if target[0] in ("127.0.0.1", "localhost") else "", 0))
                        s.setblocking(False)
                        sel.register(s, selectors.EVENT_READ, addr)
                        upstream[addr] = s
                    for due in up.schedule(now):
                        heapq.heappush(queue, (due, order, s, data, target, up))
                        order += 1
                else:  # from the server to `client`
                    for due in down.schedule(now):
                        heapq.heappush(queue, (due, order, listen, data, client, down))
                        order += 1
        now = time.monotonic()
        while queue and queue[0][0] <= now:
            _, _, sock, data, dest, d = heapq.heappop(queue)
            try:
                sock.sendto(data, dest)
                d.stats["sent"] += 1
                d.stats["bytes"] += len(data)
            except OSError:
                d.stats["dropped"] += 1
    report = {
        "seconds": round(time.monotonic() - started, 3),
        "clients": len(upstream),
        "conditions": {k: getattr(args, k) for k in ("latency", "jitter", "loss", "reorder", "reorder_ms", "duplicate", "seed")},
        "to_server": up.stats,
        "to_clients": down.stats,
    }
    text = json.dumps(report, indent=2)
    if args.stats:
        with open(args.stats, "w", encoding="utf-8") as f:
            f.write(text + "\n")
    else:
        print(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
