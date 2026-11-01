# Status, decisions and roadmap

Back to the [README](../README.md).

## What's measured vs. assumed

**Measured on the PC:** host pipeline timings, frame sizes and bitrates; the effect of duplicate skipping, pacing, rate control and FEC through the network simulator ([host benchmarks](benchmarks_host.md)).

**Measured on the ESP32-S3** (Wi-Fi off): decode speed at 800x480 on one and two cores, the tuning, restart-marker cost, decode time vs. frame size, and the adaptive split with a simulated load on core 0 ([ESP benchmarks](benchmarks_esp32s3.md)).

**Simulated:**
- **The network:** `netsim.py` models a bandwidth limit, a tail-drop buffer, random loss and fixed delay. Real Wi-Fi adds bursty loss, jitter, MAC retries and reordering.
- **The ESP as a network receiver:** `tests/ports.py` on a PC stands in for it, with far more CPU and memory.
- **Wi-Fi load on the ESP's core 0:** a busy-wait task (25%) in the adaptive-split test.

**Assumed, not yet verified:**
- **Wi-Fi throughput to the S3:** Espressif's iperf UDP figure is ~87 Mbps in a lab; a real 2.4 GHz home network is commonly closer to ~20 Mbps. The 13.5 Mbps default leaves headroom. Unmeasured.
- **Decode speed with Wi-Fi running:** how much core 0 actually loses to Wi-Fi and lwIP (the 25% stand-in is a guess).
- **Internal RAM:** the tuning leaves 158 KB free; whether Wi-Fi, lwIP and receive buffers fit is unchecked.
- **PSRAM bandwidth with a display:** an RGB panel reads the framebuffer ~60 times a second on the bus the strip DMA writes to.
- **lwIP defaults:** the UDP receive mailbox is believed to hold only ~6 packets; needs checking.

**Known limitations:**
- `total_chunks` is 8-bit: a frame can't exceed 255 chunks (~300 KB). Fine at 800x480.
- Over Tailscale the connection fell back to a relay (~130 ms round trip). Only direct or LAN connections are realistic.

## Decisions

| Decision | Why |
|---|---|
| **JPEG (MJPEG), not a custom or inter-frame codec** | Codecs that compress better (H.264 intra, WebP, AVIF) are all heavier to decode; on the S3's CPU, JPEG is close to the best trade-off. Parallelism comes from slicing. |
| **Restart marker on every block row, required** | Lets the ESP cut any frame for two cores at no cost (+0.14% bytes); every row is a possible split, which the adaptive split needs. Without markers one core decodes at ~17 fps, so a frame without them is dropped, not decoded a second way. The NVIDIA backend must verify nvJPEG actually emits them and refuse ESP clients if not; no CPU fallback, since CPU work in the stream path gets starved during games ([details](restart_markers.md)). |
| **Strips + DMA output** | Keeps the decoder's 768 KB of output out of PSRAM and the shared cache: +20% fps at Q60. Costs 102 KB of internal RAM. |
| **Adaptive split from moving averages** | Fixed 50/50 can't follow content or Wi-Fi load; the balancer recovers 85-88% of the best possible split under load, for ~1 µs of work per row. |
| **No blur before encoding** | Same size saving as lowering quality, but visibly worse (smeared text and faces). Frame size is controlled through quality only ([test](benchmarks_esp32s3.md#rejected-blurring-before-encoding-2026-11-01)). |

## What needs testing next
1. **Real Wi-Fi throughput and loss to the ESP32-S3** at 20 and 40 MHz, power save off (`WIFI_PS_NONE`). Needs a 2.4 GHz network the S3 can join.
2. **ESP firmware receiver:** reassembly and the XOR repair from `protocol.hpp`, larger lwIP / Wi-Fi receive buffers (~1-2 frames), receive task pinned to core 0; then decode with the adaptive split under real network load, and check the internal-RAM budget.
3. **Frame-size cap in rate control:** limit frames to what the ESP decodes in time (~45-50 KB under load), not just to the bitrate.
4. **Host: restart markers in Vkit** (`RestartInterval = width / 16` for Quick Sync, `nvjpegEncoderParamsSetRestartInterval` + output check for nvJPEG).
5. **Real LAN tests PC to PC** with `ports.py`, to compare real Wi-Fi loss with the simulator; then **real games** instead of video.

## Roadmap
- **ESP32-S3 receiver:** receive, repair, split, decode, display.
- **Display sync (V-Sync), with the display step:** double-buffer the framebuffer (decode into the back buffer, swap on the panel's vsync via `esp_lcd`'s `on_vsync`) to stop tearing, and present on a fixed cadence (30 fps = every 2nd refresh at 60 Hz) to even out frame timing. Costs a second 768 KB framebuffer in PSRAM and up to ~17 ms latency; PSRAM bandwidth is the risk, bounce buffers (~20-30 KB internal RAM) the usual fix. The SPI ILI9341 on hand has no vsync callback, so this waits for the real panel.
- **Client capability handshake:** each device tells the host its limits (max FPS, bitrate, max frame size, layout), so one host can serve different boards.
- **ESP32-P4 client:** hardware JPEG decoder and MIPI-DSI display make 60 FPS realistic; its Wi-Fi (via an ESP32-C6) isn't much faster, so the bitrate budget stays similar.
- **Input and audio nodes:** controller input back to the host and an audio stream (ports reserved in `protocol.hpp`).
