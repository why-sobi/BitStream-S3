"""Paced UDP sender for the ESP32-S3 receive benchmark (firmware/components/net_bench).

Sends packets the size of real stream chunks at a series of rising rates, one step at a time. Each packet carries
the step number, the step's offered rate and a sequence number, so the ESP can report received rate and loss per step.

Usage: python tests/udp_blast.py --ip <esp ip> [--port 5001] [--rates 5,10,15,20,25,30,40,50] [--seconds 10]
"""
import argparse
import socket
import struct
import time

HEADER = struct.Struct("<2sBBHHI")  # magic "UB", step, reserved, rate in tenths of Mbps, reserved, seq
PACKET_BYTES = 1208                 # = protocol.hpp's 8-byte header + a 1200-byte chunk


def send_step(sock, dest, step, mbps, seconds):
    interval = PACKET_BYTES * 8 / (mbps * 1e6)  # seconds between packets
    payload = bytearray(PACKET_BYTES)
    start = time.perf_counter()
    seq = 0
    while True:
        due = start + seq * interval
        now = time.perf_counter()
        if now - start >= seconds:
            break
        if now < due:
            continue  # busy-wait: Windows sleep granularity (~1-15 ms) is far coarser than the packet interval
        HEADER.pack_into(payload, 0, b"UB", step, 0, round(mbps * 10), 0, seq)
        try:
            sock.sendto(payload, dest)
        except OSError:
            pass  # local buffer full: counts as loss on the ESP side
        seq += 1
    elapsed = time.perf_counter() - start
    print(f"step {step:2d}: offered {mbps:5.1f} Mbps, sent {seq} packets = {seq * PACKET_BYTES * 8 / elapsed / 1e6:5.1f} Mbps")


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--ip", required=True)
    parser.add_argument("--port", type=int, default=5001)
    parser.add_argument("--rates", default="5,10,15,20,25,30,40,50", help="Mbps per step, comma-separated")
    parser.add_argument("--seconds", type=float, default=10)
    parser.add_argument("--pause", type=float, default=3, help="quiet seconds between steps")
    args = parser.parse_args()

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 1 << 20)
    for step, mbps in enumerate(float(r) for r in args.rates.split(",")):
        send_step(sock, (args.ip, args.port), step, mbps, args.seconds)
        time.sleep(args.pause)


if __name__ == "__main__":
    main()
