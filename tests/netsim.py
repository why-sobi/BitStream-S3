"""UDP relay that emulates a bad network between the host and the receiver, on one machine.

    host  --UDP-->  netsim.py (:8080)  --UDP-->  ports.py (:8081)

Runs as its own process so nothing (e.g. JPEG decode holding the GIL) delays reading packets,
which would bunch them up and fake bursts that never happened.

Example (20 Mbps link with a 64 KB buffer, 1% random loss, 10 ms delay):
    python netsim.py --rate 20 --loss 1 --delay 10
    python ports.py --port 8081
"""
import argparse
import random
import socket
import time
from collections import deque

RCVBUF_SIZE = 8 * 1024 * 1024


class NetSim:
    """Random loss, a rate-limited bottleneck with a finite queue (overflow is dropped, like a
    router/Wi-Fi buffer), and a fixed one-way delay."""

    def __init__(self, loss_pct, rate_mbps, delay_ms, queue_kb):
        self.loss = loss_pct / 100.0
        self.rate = rate_mbps * 1_000_000 / 8 if rate_mbps > 0 else None  # bytes/sec
        self.delay = delay_ms / 1000.0
        self.queue_bytes = queue_kb * 1024
        self.link_free_at = 0.0  # when the bottleneck finishes sending what's already queued
        self.in_flight = deque()  # (deliver_at, packet), FIFO so deliver_at is non-decreasing

    def push(self, packet, now):
        """Returns None if the packet was accepted, otherwise the reason it was dropped."""
        if self.loss and random.random() < self.loss:
            return "loss"

        depart = now
        if self.rate:
            backlog = max(0.0, self.link_free_at - now) * self.rate
            if backlog + len(packet) > self.queue_bytes:
                return "queue"
            self.link_free_at = max(self.link_free_at, now) + len(packet) / self.rate
            depart = self.link_free_at

        self.in_flight.append((depart + self.delay, packet))
        return None

    def pop_ready(self, now):
        while self.in_flight and self.in_flight[0][0] <= now:
            yield self.in_flight.popleft()[1]

    def next_due(self):
        return self.in_flight[0][0] if self.in_flight else None


def main():
    parser = argparse.ArgumentParser(description="Bad-network UDP relay between BitStream host and receiver")
    parser.add_argument("--listen", type=int, default=8080, help="port the host sends to (default: 8080)")
    parser.add_argument("--forward", type=int, default=8081, help="port the receiver listens on (default: 8081)")
    parser.add_argument("--loss", type=float, default=0.0, metavar="PCT", help="randomly drop PCT%% of packets")
    parser.add_argument("--rate", type=float, default=0.0, metavar="MBPS", help="bottleneck bandwidth in Mbps (0 = unlimited)")
    parser.add_argument("--queue", type=float, default=64.0, metavar="KB",
                        help="bottleneck buffer size, packets beyond it are dropped (default: 64, only with --rate)")
    parser.add_argument("--delay", type=float, default=0.0, metavar="MS", help="one-way delay in ms")
    args = parser.parse_args()

    sim = NetSim(args.loss, args.rate, args.delay, args.queue)
    rate = f"{args.rate:g} Mbps, {args.queue:g} KB queue" if args.rate > 0 else "unlimited"
    print(f"[NetSim] :{args.listen} -> :{args.forward} | loss {args.loss:g}% | rate {rate} | delay {args.delay:g} ms", flush=True)

    rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    rx.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, RCVBUF_SIZE)
    rx.bind(("127.0.0.1", args.listen))
    tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    dest = ("127.0.0.1", args.forward)

    passed = 0
    drops = {"loss": 0, "queue": 0}
    max_backlog = 0.0
    stat_start = time.perf_counter()

    while True:
        due = sim.next_due()
        rx.settimeout(0.1 if due is None else min(0.1, max(0.0002, due - time.perf_counter())))
        try:
            data = rx.recv(2048)
        except (TimeoutError, BlockingIOError):
            data = None

        now = time.perf_counter()
        if data is not None:
            reason = sim.push(data, now)
            if reason:
                drops[reason] += 1
            elif sim.rate:
                max_backlog = max(max_backlog, (sim.link_free_at - now) * sim.rate)
        for packet in sim.pop_ready(now):
            tx.sendto(packet, dest)
            passed += 1

        if now - stat_start >= 1.0:
            total = passed + drops["loss"] + drops["queue"]
            pct = 100.0 * (drops["loss"] + drops["queue"]) / total if total else 0.0
            line = f"[NetSim] packets in: {total} | dropped: {drops['loss']} loss, {drops['queue']} queue ({pct:.1f}%)"
            if sim.rate:
                line += f" | peak queue: {max_backlog / 1024:.1f} KB"
            print(line, flush=True)
            passed = 0
            drops = {"loss": 0, "queue": 0}
            max_backlog = 0.0
            stat_start = now


if __name__ == "__main__":
    main()
