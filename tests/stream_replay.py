"""Replays the stored benchmark frames to the ESP32-S3 exactly as the host streams (stream benchmark, firmware
components/decode_bench stream_bench_run).

Same wire format as host/src/host.cpp: protocol.hpp header, 1200-byte chunks, one XOR parity packet per 8 chunks,
each frame's packets paced over half the frame interval. Frames are sent with a restart marker on every block row
(added once, losslessly, with jpegtran), as the Vkit encoder change would produce. Each phase plays one game's 4
frames in a loop at one quality; a phase packet before it tells the ESP the phase name and the frames' CRCs, so
it can check every frame it decodes.

Rate control like the host's at its quality floor: a frame is only sent while the bitrate credit (refilled at
--mbps, capped at two frames' worth) is positive, otherwise it is held back (the host would first lower quality;
stored frames can't be re-encoded, so heavy content shows up as fewer fps, as at the host's quality floor).

--modes plays each game in several ESP modes back to back: decode (normal), rx (receive and repair only, no
decoding) and core1 (decode on core 1 only). Alternating decode and rx on the same content separates losses caused by
decoding from losses on the link, even when the link's capacity drifts during the test.

Usage: python tests/stream_replay.py --ip <esp ip> [--fps 30] [--mbps 13.5] [--seconds 15] [--qualities 60,75] [--modes decode,rx] [--no-fec]
"""
import argparse
import os
import pathlib
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib

HEADER = struct.Struct("<BBHBBH")  # magic, msg_type, sequence_id, chunk_index, total_chunks, payload_len
MAGIC, MSG_VIDEO, MSG_VIDEO_FEC, MSG_BENCH_PHASE = 0xB3, 0x01, 0x04, 0x7F
CHUNK, FEC_GROUP = 1200, 8  # host's MAX_MTU_PAYLOAD, protocol.hpp's FEC_GROUP_SIZE
DEFAULT_JPEGTRAN = r"D:\Working\C++\Libraries\libjpeg-turbo\build\Release\jpegtran-static.exe"
FRAMES = pathlib.Path(__file__).resolve().parent.parent / "firmware" / "bench" / "frames"


def with_restart_markers(jpegtran, path):
    with tempfile.TemporaryDirectory() as tmp:
        out = pathlib.Path(tmp) / "rst.jpg"
        subprocess.run([jpegtran, "-restart", "1", "-outfile", str(out), str(path)], check=True)
        return out.read_bytes()


def packets(jpeg, seq, fec):
    """The frame's packets in the host's order: chunks, and after every group of 8 (or the last chunk) its parity."""
    chunks = [jpeg[i:i + CHUNK] for i in range(0, len(jpeg), CHUNK)]
    total = len(chunks)
    out = []
    for i, c in enumerate(chunks):
        out.append(HEADER.pack(MAGIC, MSG_VIDEO, seq, i, total, len(c)) + c)
        if fec and ((i + 1) % FEC_GROUP == 0 or i == total - 1):
            group = chunks[i - i % FEC_GROUP:i + 1]
            length = 0
            data = 0
            for g in group:
                length ^= len(g)
                data ^= int.from_bytes(g, "little")  # little-endian: shorter chunks act zero-padded
            width = max(len(g) for g in group)
            payload = struct.pack("<H", length) + data.to_bytes(width, "little")
            out.append(HEADER.pack(MAGIC, MSG_VIDEO_FEC, seq, i // FEC_GROUP, total, len(payload)) + payload)
    return out


MODES = {"decode": (0, ""), "core1": (1, " c1"), "rx": (2, " rx")}  # ESP mode byte, phase name suffix


def phase_packet(name, crcs, mode=0):
    # mode byte: 0 = normal, 1 = the ESP decodes on core 1 only, 2 = the ESP doesn't decode (diagnostics)
    payload = name.encode()[:23].ljust(24, b"\0") + struct.pack("<4IB", *(crcs + [0, 0, 0, 0])[:4], mode)
    return HEADER.pack(MAGIC, MSG_BENCH_PHASE, 0, 0, 0, len(payload)) + payload


def play(sock, dest, args, jpegs, crcs, name, mode, seq):
    """One phase: the frames in a loop for --seconds, the ESP in `mode`. Returns the next sequence number."""
    interval = 1 / args.fps
    window = interval * args.pace  # pacing window (the host uses half the interval)
    mode_byte, suffix = MODES[mode]
    name += suffix
    for _ in range(3):  # the phase packet is unprotected: send it a few times
        sock.sendto(phase_packet(name, crcs, mode_byte), dest)
    time.sleep(0.05)

    start = time.perf_counter()
    frames = sent = held = wire = 0
    rate = args.mbps * 1e6 / 8  # bytes per second
    credit, refilled = 2 * rate * interval, start
    while time.perf_counter() - start < args.seconds:
        frame_start = start + frames * interval
        while time.perf_counter() < frame_start:
            pass
        pkts = packets(jpegs[frames % len(jpegs)], seq & 0xFFFF, not args.no_fec)
        frames += 1
        if rate:
            now = time.perf_counter()
            credit = min(credit + (now - refilled) * rate, 2 * rate * interval)
            refilled = now
            if credit <= 0:
                held += 1
                continue
            credit -= sum(map(len, pkts))
        for i, p in enumerate(pkts):
            due = frame_start + window * i / len(pkts)
            while time.perf_counter() < due:
                pass  # busy-wait: Windows sleeps are ~1-15 ms, far coarser than the packet spacing
            try:
                sock.sendto(p, dest)
            except OSError:
                pass
            wire += len(p)
        sent += 1
        seq += 1
    secs = time.perf_counter() - start
    print(f"{name:16s} sent {sent} frames = {sent / secs:4.1f} fps, held back {held}, {wire * 8 / secs / 1e6:5.1f} Mbps "
          f"(avg frame {sum(map(len, jpegs)) / len(jpegs) / 1024:5.1f} KB)", flush=True)
    time.sleep(2)
    return seq


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--ip", required=True)
    parser.add_argument("--port", type=int, default=8080)
    parser.add_argument("--fps", type=float, default=30)
    parser.add_argument("--pace", type=float, default=0.5, help="fraction of the frame interval a frame's packets are spread over (host: 0.5)")
    parser.add_argument("--mbps", type=float, default=13.5, help="bitrate cap incl. FEC, like the host's -b; 0 = none")
    parser.add_argument("--seconds", type=float, default=15, help="per phase")
    parser.add_argument("--qualities", default="60,75")
    parser.add_argument("--games", default="darksouls3,eldenring,codbo6,tekken8")
    parser.add_argument("--modes", default="decode", help="ESP modes per game, played back to back: decode, rx (no decoding), core1 (decode on core 1 only)")
    parser.add_argument("--no-fec", action="store_true")
    parser.add_argument("--core1-only", action="store_true", help="same as --modes core1")
    parser.add_argument("--jpegtran", default=os.environ.get("JPEGTRAN", DEFAULT_JPEGTRAN))
    args = parser.parse_args()
    modes = ["core1"] if args.core1_only else args.modes.split(",")
    for m in modes:
        if m not in MODES:
            sys.exit(f"unknown mode {m!r}, use {', '.join(MODES)}")

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 1 << 20)
    dest = (args.ip, args.port)
    seq = 0

    for q in args.qualities.split(","):
        for game in args.games.split(","):
            files = sorted((FRAMES / game / f"q{q}").glob("frame_*.jpg"))
            if not files:
                sys.exit(f"no frames in {FRAMES / game / f'q{q}'}")
            jpegs = [with_restart_markers(args.jpegtran, f) for f in files]
            crcs = [zlib.crc32(j) for j in jpegs]
            for m in modes:
                seq = play(sock, dest, args, jpegs, crcs, f"{game}/q{q}", m, seq)


if __name__ == "__main__":
    main()
