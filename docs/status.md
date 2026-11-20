# Status, decisions and roadmap

Back to the [README](../README.md).

## What's measured vs. assumed

**Measured on the PC:** host pipeline timings, frame sizes and bitrates; the effect of duplicate skipping, pacing, rate control and FEC through the network simulator ([host benchmarks](benchmarks_host.md)).

**Measured on the ESP32-S3:** decode speed at 800x480 on one and two cores, the tuning, restart-marker cost, decode time vs. frame size, the adaptive split with a simulated load on core 0, and over a real 2.4 GHz network (a phone hotspot): raw UDP throughput and CPU cost, the internal RAM budget, the full receive + repair + decode path with replayed host frames, and the **live host** (Quick Sync with restart markers) streaming YouTube gameplay of 7 games to it ([ESP benchmarks](benchmarks_esp32s3.md)).

**Simulated:**
- **The network:** `netsim.py` models a bandwidth limit, a tail-drop buffer, random loss and fixed delay. Real Wi-Fi adds bursty loss, jitter, MAC retries and reordering.
- **The games:** the live tests stream gameplay videos played on the PC, not games being played; a game adds GPU load that competes with capture and encode.

**Assumed, not yet verified:**
- **Other networks:** phone hotspots, campus Wi-Fi and a home router on a crowded 2.4 GHz channel ([2026-11-20](benchmarks_esp32s3.md#home-router-pc-on-wi-fi-2026-11-20)) have been measured, and the PC on Ethernet to that router ([2026-11-20](benchmarks_esp32s3.md#router-pc-on-ethernet-2026-11-20)). 40 MHz channels and a quiet channel are untested.
- **PSRAM bandwidth with a display:** an RGB panel reads the framebuffer ~60 times a second on the bus the strip DMA writes to.
- ~~lwIP defaults~~ checked: the UDP receive mailbox holds only 6 packets by default; the network builds raise it to 64.

**Open problems:**
- ~~Frames lost in bursts above ~8-9 Mbps while decoding~~ **not reproduced** (2026-11-02 evening): on two hotspots, the same PSRAM-buffer build lost no chunk in replayed decode/receive-only A/B phases up to 12.7 Mbps or in ~17 minutes of live gameplay streaming. Most likely the hotspot link at the time. Unverified above ~13 Mbps: a Wi-Fi PC on a hotspot can't send faster.
- **Decoding is now the limit:** rate control holds heavy games at ~50 KB/frame on the wire (~44 KB JPEG), which decodes in ~31-32 ms under receive load, so the ESP shows 26-28 of 30 fps (about 1 frame/s skipped).
- **Internal RAM is tight with the decoder in IRAM** (14 KB left). With the decoder's code in flash (costs 0.3-1.6 ms per frame now) and Wi-Fi buffers internal, 95 KB stays free.

**Known limitations:**
- `total_chunks` is 8-bit: a frame can't exceed 255 chunks (~300 KB). Fine at 800x480.
- Over Tailscale the connection fell back to a relay (~130 ms round trip). Only direct or LAN connections are realistic.
- ~~The host sends 26-28 fps, not 30, with the PC on Wi-Fi~~ fixed: sender thread + fixed tick grid + frame spacing; the loop holds 30.5 steps/s and only long uplink stalls still cost frames ([details](benchmarks_host.md#host-loop-over-a-real-wi-fi-uplink-2026-11-02)).
- **The test PC's Wi-Fi uploads only ~12-17 Mbps** (Intel AC 3165), on the hotspot and on campus Wi-Fi alike, even to the gateway alone; benchmarks above ~10 Mbps need the PC on Ethernet ([campus run](benchmarks_esp32s3.md#campus-wi-fi-live-host-at-8-mbps-2026-11-04)). On a home router it pushes ~37 Mbps, but its sends still stall for 300-1000 ms on a crowded channel, so the ESP got ~25 fps there against ~29 on a phone hotspot ([router run](benchmarks_esp32s3.md#home-router-pc-on-wi-fi-2026-11-20)). On Ethernet to the same router the stalls are gone (send max ~20-30 ms) and the ESP gets 30 fps.

## Decisions

| Decision | Why |
|---|---|
| **JPEG (MJPEG), not a custom or inter-frame codec** | Codecs that compress better (H.264 intra, WebP, AVIF) are all heavier to decode; on the S3's CPU, JPEG is close to the best trade-off. Parallelism comes from slicing. |
| **Restart marker on every block row, required** | Lets the ESP cut any frame for two cores at no cost (+0.14% bytes); every row is a possible split, which the adaptive split needs. Without markers one core decodes at ~17 fps, so a frame without them is dropped, not decoded a second way. The NVIDIA backend must verify nvJPEG actually emits them and refuse ESP clients if not; no CPU fallback, since CPU work in the stream path gets starved during games ([details](restart_markers.md)). |
| **Strips + DMA output** | Keeps the decoder's 768 KB of output out of PSRAM and the shared cache: +20% fps at Q60. Costs 102 KB of internal RAM. |
| **D-cache 32 KB, not 64** | With strips + DMA the output no longer passes through the cache, so 64 KB gains nothing (20.0 vs. 19.9 ms) and the 32 KB are needed for Wi-Fi. |
| **Adaptive split from moving averages** | Fixed 50/50 can't follow content or Wi-Fi load; the balancer recovers 85-88% of the best possible split under load, for ~1 µs of work per row. |
| **No blur or bilateral filter before encoding** | Same size saving as lowering quality, but visibly worse (blur smears text and faces; bilateral smears low-contrast coloured text and flattens texture). Frame size is controlled through quality only ([test](benchmarks_esp32s3.md#rejected-blurring-before-encoding-2026-11-01)). |

## What needs testing next
1. **Above 13.5 Mbps on a router with the PC on Ethernet** (setup works since 2026-11-20, so far only run at the 13.5 Mbps cap): the raw UDP ceiling, then the stream at 15-20 Mbps, to confirm reception holds where a hotspot can't go. Adopt "decoder in flash, Wi-Fi buffers internal" for the RAM headroom (no reception difference seen).
2. **Faster decoding on the ESP:** at ~44 KB of JPEG per frame decoding takes ~31-32 ms under receive load, just over the 33 ms budget, and it, not the network, now limits heavy games to 26-28 fps. First step built: a JPEG size cap on the host (`--max-frame-kb`). Measured on the ESP ([results](benchmarks_esp32s3.md#frame-size-cap-on-the-esp-2026-11-05)): 44 KB halves skips on single-player games (1.77 to 0.81/s, ~29 of 30 fps) for 3 quality points; with the PC on Ethernet ([results](benchmarks_esp32s3.md#router-pc-on-ethernet-2026-11-20)) **40 KB holds 30.0 fps (0.25 skips/s)** for another ~3, so the default is now 40 KB. Then: where the time goes per stage (Huffman vs. IDCT vs. colour conversion), and whether the output format/strip size can shave the fixed part.
3. ~~**Host loop:** a fixed tick grid and a separate send thread~~ done, plus frame spacing ([results](benchmarks_host.md#host-loop-over-a-real-wi-fi-uplink-2026-11-02)); still to repeat on a stall-heavy uplink.
4. **Receiver feedback to the host:** loss and frame-time reports so rate control can back off before the link collapses (it collapses above ~20 Mbps on the hotspot) or the ESP falls behind.
5. **Host:** ~~restart markers for Quick Sync~~ done (one per MCU row, checked on the first frame); still to do: `nvjpegEncoderParamsSetRestartInterval` + output check for nvJPEG, resync on a sequence restart in `ports.py`. ~~Frame-size budget~~ built (`--max-frame-kb`); 40 KB for the ESP32-S3 (measured, item 2).
6. **A better network:** a router with the PC on Ethernet, then 40 MHz; then **real games** instead of gameplay videos.
7. **Display:** the ILI9341 first, then the real panel, within the RAM that's left.

## Roadmap
- **ESP32-S3 receiver:** receive, repair, split, decode, display.
- **Display sync (V-Sync), with the display step:** double-buffer the framebuffer (decode into the back buffer, swap on the panel's vsync via `esp_lcd`'s `on_vsync`) to stop tearing, and present on a fixed cadence (30 fps = every 2nd refresh at 60 Hz) to even out frame timing. Costs a second 768 KB framebuffer in PSRAM and up to ~17 ms latency; PSRAM bandwidth is the risk, bounce buffers (~20-30 KB internal RAM) the usual fix. The SPI ILI9341 on hand has no vsync callback, so this waits for the real panel.
- **Client capability handshake:** each device tells the host its limits (max FPS, bitrate, max frame size, layout), so one host can serve different boards.
- **ESP32-P4 client:** hardware JPEG decoder and MIPI-DSI display make 60 FPS realistic; its Wi-Fi (via an ESP32-C6) isn't much faster, so the bitrate budget stays similar.
- **Input and audio nodes:** controller input back to the host and an audio stream (ports reserved in `protocol.hpp`).
