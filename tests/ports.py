import argparse
import pathlib
import socket
import struct
import threading
import time

import pygame
import simplejpeg

HEADER_FORMAT = "<BBHBBH"
HEADER_SIZE = struct.calcsize(HEADER_FORMAT)
PROTOCOL_MAGIC = 0xB3
MSG_VIDEO = 0x01
MSG_VIDEO_FEC = 0x04
FEC_GROUP_SIZE = 8  # must match protocol.hpp
RCVBUF_SIZE = 8 * 1024 * 1024  # Windows default (~64KB) overflows within a single frame


class Receiver(threading.Thread):
    """Drains the socket and reassembles frames, independent of decode/render speed.
    Only the newest complete JPEG is kept; older unconsumed ones are counted as skipped."""

    def __init__(self, sock):
        super().__init__(daemon=True)
        self.sock = sock
        self.running = True
        self.lock = threading.Lock()
        self.frame_ready = threading.Event()
        self.latest_jpeg = None

        # Reassembly state
        self.current_seq = -1
        self.total_chunks = 0
        self.chunks = {}       # chunk index -> payload
        self.parity = {}       # FEC group -> parity payload
        self.frame_done = False

        # Stats (reset by take_stats)
        self.bytes_received = 0
        self.frames_completed = 0
        self.frames_incomplete = 0  # seq moved on before all chunks arrived (packet loss)
        self.frames_missing = 0     # seq ids never seen at all
        self.frames_skipped = 0     # completed but overwritten before the renderer got to them
        self.chunks_recovered = 0   # lost chunks rebuilt from FEC parity

    def run(self):
        while self.running:
            try:
                data = self.sock.recv(2048)
            except TimeoutError:
                continue
            except OSError:
                break
            self.handle_packet(data)

    def handle_packet(self, data):
        if len(data) < HEADER_SIZE:
            return

        magic, msg_type, seq_id, index, n_chunks, payload_len = struct.unpack_from(HEADER_FORMAT, data)
        if magic != PROTOCOL_MAGIC or HEADER_SIZE + payload_len > len(data):
            return
        if msg_type not in (MSG_VIDEO, MSG_VIDEO_FEC):
            return

        with self.lock:
            self.bytes_received += len(data)

        if seq_id != self.current_seq:
            if self.current_seq != -1:
                diff = (seq_id - self.current_seq) & 0xFFFF  # sequence_id is uint16 and wraps
                if diff >= 0x8000:
                    return  # late packet from an older frame
                with self.lock:
                    self.frames_missing += diff - 1
                    if not self.frame_done and (self.chunks or self.parity):
                        self.frames_incomplete += 1
            self.current_seq = seq_id
            self.total_chunks = n_chunks
            self.chunks.clear()
            self.parity.clear()
            self.frame_done = False

        if self.frame_done:
            return  # e.g. the last group's parity, arriving after the frame was already complete

        payload = data[HEADER_SIZE:HEADER_SIZE + payload_len]
        if msg_type == MSG_VIDEO:
            self.chunks[index] = payload
            group = index // FEC_GROUP_SIZE
        else:
            self.parity[index] = payload  # for FEC packets, index is the group number
            group = index

        self.try_recover(group)

        if len(self.chunks) == self.total_chunks:
            jpeg = b"".join(self.chunks[i] for i in range(self.total_chunks))
            self.frame_done = True
            with self.lock:
                if self.latest_jpeg is not None:
                    self.frames_skipped += 1
                self.latest_jpeg = jpeg
                self.frames_completed += 1
            self.frame_ready.set()

    def try_recover(self, group):
        """Rebuild the one missing chunk of `group` from its XOR parity, if possible.

        parity = C0 ^ C1 ^ ... ^ Cn, so XOR-ing it with every chunk that did arrive leaves only the
        missing one. Only works with exactly one chunk missing (format: FEC notes in protocol.hpp)."""
        first = group * FEC_GROUP_SIZE
        last = min(first + FEC_GROUP_SIZE, self.total_chunks)
        missing = [i for i in range(first, last) if i not in self.chunks]
        if len(missing) != 1 or group not in self.parity:
            return

        parity = self.parity[group]
        length = parity[0] | (parity[1] << 8)  # XOR of every chunk length in the group
        width = len(parity) - 2

        # Python ints XOR whole buffers at once; little-endian makes a shorter chunk act zero-padded
        data = int.from_bytes(parity[2:], "little")
        for i in range(first, last):
            if i != missing[0]:
                length ^= len(self.chunks[i])
                data ^= int.from_bytes(self.chunks[i], "little")

        if length > width:
            return  # corrupted parity, leave the frame incomplete
        self.chunks[missing[0]] = data.to_bytes(width, "little")[:length]
        with self.lock:
            self.chunks_recovered += 1

    def take_frame(self, timeout):
        if not self.frame_ready.wait(timeout):
            return None
        with self.lock:
            jpeg, self.latest_jpeg = self.latest_jpeg, None
            self.frame_ready.clear()
        return jpeg

    def take_stats(self):
        with self.lock:
            stats = (self.bytes_received, self.frames_completed, self.frames_incomplete,
                     self.frames_missing, self.frames_skipped, self.chunks_recovered)
            self.bytes_received = self.frames_completed = self.frames_incomplete = 0
            self.frames_missing = self.frames_skipped = self.chunks_recovered = 0
        return stats


def main():
    parser = argparse.ArgumentParser(description="BitStream MJPEG receiver (stands in for the ESP32-S3)")
    parser.add_argument("--bind", default="0.0.0.0", help="address to listen on (default: all interfaces)")
    parser.add_argument("--port", type=int, default=8080, help="UDP port (default: 8080, use 8081 behind netsim.py)")
    parser.add_argument("--save", metavar="DIR", help="also write received frames that decode cleanly to DIR as .jpg")
    parser.add_argument("--save-every", type=float, default=0.0, metavar="SEC",
                        help="with --save, keep at most one frame per SEC seconds (default: every frame)")
    args = parser.parse_args()

    save_dir = pathlib.Path(args.save) if args.save else None
    if save_dir:
        save_dir.mkdir(parents=True, exist_ok=True)
    frames_saved = 0
    last_save_time = float("-inf")

    pygame.init()
    screen = pygame.display.set_mode((800, 480))
    pygame.display.set_caption("BitStream MJPEG Receiver")

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, RCVBUF_SIZE)
    sock.bind((args.bind, args.port))
    sock.settimeout(0.1)  # lets the receiver thread notice shutdown
    print(f"[Rx] Listening on {args.bind}:{args.port}", flush=True)

    receiver = Receiver(sock)
    receiver.start()

    frames_rendered = 0
    decode_errors = 0
    stat_start_time = time.perf_counter()

    running = True
    while running:
        for event in pygame.event.get():
            if event.type == pygame.QUIT:
                running = False

        jpeg = receiver.take_frame(timeout=0.005)
        if jpeg is not None:
            try:
                rgb = simplejpeg.decode_jpeg(jpeg, colorspace="RGB")
                h, w = rgb.shape[:2]
                if screen.get_size() != (w, h):
                    screen = pygame.display.set_mode((w, h))
                screen.blit(pygame.image.frombuffer(rgb, (w, h), "RGB"), (0, 0))
                pygame.display.flip()
                frames_rendered += 1

                # Saved byte-for-byte as received, so the files are exactly what the host's encoder produced
                if save_dir and time.perf_counter() - last_save_time >= args.save_every:
                    frames_saved += 1
                    (save_dir / f"frame_{frames_saved:05d}.jpg").write_bytes(jpeg)
                    last_save_time = time.perf_counter()
            except ValueError:
                decode_errors += 1  # corrupted payload

        # Update HUD stats every second
        now = time.perf_counter()
        elapsed = now - stat_start_time
        if elapsed >= 1.0:
            rx_bytes, completed, incomplete, missing, skipped, recovered = receiver.take_stats()
            render_fps = frames_rendered / elapsed
            rx_fps = completed / elapsed
            mbps = (rx_bytes * 8) / (elapsed * 1_000_000)

            title = (f"BitStream Receiver | FPS: {render_fps:.1f} | Rx: {rx_fps:.1f} | "
                     f"{mbps:.2f} Mbps | Lost: {incomplete + missing}")
            pygame.display.set_caption(title)
            print(f"[Rx Stats] Rendered: {render_fps:.1f} FPS | Received: {rx_fps:.1f} FPS | "
                  f"Bitrate: {mbps:.2f} Mbps | Incomplete: {incomplete} | Missing: {missing} | Recovered: {recovered} chunks | "
                  f"Skipped (render too slow): {skipped} | Decode errors: {decode_errors}", flush=True)

            frames_rendered = 0
            decode_errors = 0
            stat_start_time = now

    receiver.running = False
    receiver.join(timeout=1.0)
    pygame.quit()
    sock.close()

if __name__ == "__main__":
    main()
