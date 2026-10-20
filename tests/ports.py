import socket
import struct
import threading
import time

import pygame
import simplejpeg

UDP_IP = "127.0.0.1"
UDP_PORT = 8080
HEADER_FORMAT = "<BBHBBH"
HEADER_SIZE = struct.calcsize(HEADER_FORMAT)
PROTOCOL_MAGIC = 0xB3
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

        # Stats (reset by take_stats)
        self.bytes_received = 0
        self.frames_completed = 0
        self.frames_incomplete = 0  # seq moved on before all chunks arrived (packet loss)
        self.frames_missing = 0     # seq ids never seen at all
        self.frames_skipped = 0     # completed but overwritten before the renderer got to them

    def run(self):
        current_seq = -1
        total_chunks = 0
        chunks = {}

        while self.running:
            try:
                data = self.sock.recv(2048)
            except socket.timeout:
                continue
            except OSError:
                break

            if len(data) < HEADER_SIZE:
                continue

            magic, msg_type, seq_id, chunk_idx, n_chunks, payload_len = struct.unpack_from(HEADER_FORMAT, data)
            if magic != PROTOCOL_MAGIC or HEADER_SIZE + payload_len > len(data):
                continue

            with self.lock:
                self.bytes_received += len(data)

            if seq_id != current_seq:
                if current_seq != -1:
                    diff = (seq_id - current_seq) & 0xFFFF  # sequence_id is uint16 and wraps
                    if diff >= 0x8000:
                        continue  # late packet from an older frame
                    with self.lock:
                        self.frames_missing += diff - 1
                        if chunks:
                            self.frames_incomplete += 1
                current_seq = seq_id
                total_chunks = n_chunks
                chunks.clear()

            chunks[chunk_idx] = data[HEADER_SIZE:HEADER_SIZE + payload_len]

            if len(chunks) == total_chunks:
                jpeg = b"".join(chunks[i] for i in range(total_chunks))
                chunks.clear()
                with self.lock:
                    if self.latest_jpeg is not None:
                        self.frames_skipped += 1
                    self.latest_jpeg = jpeg
                    self.frames_completed += 1
                self.frame_ready.set()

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
                     self.frames_missing, self.frames_skipped)
            self.bytes_received = self.frames_completed = self.frames_incomplete = 0
            self.frames_missing = self.frames_skipped = 0
        return stats


def main():
    pygame.init()
    screen = pygame.display.set_mode((800, 480))
    pygame.display.set_caption("BitStream MJPEG Receiver")

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, RCVBUF_SIZE)
    sock.bind((UDP_IP, UDP_PORT))
    sock.settimeout(0.1)  # lets the receiver thread notice shutdown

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
            except ValueError:
                decode_errors += 1  # corrupted payload

        # Update HUD stats every second
        now = time.perf_counter()
        elapsed = now - stat_start_time
        if elapsed >= 1.0:
            rx_bytes, completed, incomplete, missing, skipped = receiver.take_stats()
            render_fps = frames_rendered / elapsed
            rx_fps = completed / elapsed
            mbps = (rx_bytes * 8) / (elapsed * 1_000_000)

            title = (f"BitStream Receiver | FPS: {render_fps:.1f} | Rx: {rx_fps:.1f} | "
                     f"{mbps:.2f} Mbps | Lost: {incomplete + missing}")
            pygame.display.set_caption(title)
            print(f"[Rx Stats] Rendered: {render_fps:.1f} FPS | Received: {rx_fps:.1f} FPS | "
                  f"Bitrate: {mbps:.2f} Mbps | Incomplete: {incomplete} | Missing: {missing} | "
                  f"Skipped (render too slow): {skipped} | Decode errors: {decode_errors}")

            frames_rendered = 0
            decode_errors = 0
            stat_start_time = now

    receiver.running = False
    receiver.join(timeout=1.0)
    pygame.quit()
    sock.close()

if __name__ == "__main__":
    main()
