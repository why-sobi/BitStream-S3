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
- **Decoding is the limit, held in check by the frame cap:** decode time follows frame size, and skips follow decode time (27-29 ms: 1-3% skipped, 32 ms: ~9%). The 40 KB cap keeps average decode at 27-29 ms, so single-player games and MOBAs decode ~29.8 of 30 fps; competitive games still skip ~3% ([16 clips, 2026-11-24](benchmarks_esp32s3.md#router-pc-on-ethernet-16-clips-2026-11-24)).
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

## What the benchmarks tell us (2026-11-24)
- **End to end works at 30 fps** with the PC on Ethernet and the 40 KB cap: over 16 clips the ESP decodes 29.7 fps on average, skipping 1.3% of received frames; single-player games 29.8 fps (0.7% skipped). The host misses ~1.5% of its ticks, a test artifact (the clips play on a clock not synced to capture).
- **The ESP's decode speed is the limit,** not the network. A frame decodes in ~25 ms (dark or 2D scenes) to ~32 ms (busy 44 KB frames) against a 33 ms budget, and skips start once the average passes ~29 ms, because frames don't arrive evenly. The decoder itself has no cheap wins left ([where the time goes](esp32s3_decode_tuning.md)).
- **The frame cap is the lever, and it costs quality only where scenes are busy:** at 40 KB single-player games average Q61 (5 points under uncapped), MOBAs Q47, shooters Q39 (Tekken Q25). Dark scenes and 2D stay at Q69-70. Sample frames looked acceptable even at Tekken's Q25.
- **The network is fine with the PC on Ethernet**, except for rare 2.4 GHz disruptions: one in ~35 minutes on 11-20 cost NFS Heat half its frames for a minute; none in ~50 minutes on 11-24. The PC's own Wi-Fi is not usable for testing (send stalls of 300-1000 ms).
- **A single fixed cap is a compromise:** 40 KB costs easy-but-detailed games quality they don't need to give up when the ESP has slack, and isn't quite enough for shooters. The ESP knows its decode time and skips; the host doesn't.

## Next moves (in order)
1. **Receiver feedback and an adaptive cap (no new hardware needed):** the ESP reports decode time, skips and lost chunks to the host about once a second (to `HOST_INPUT_PORT` 8090, which `protocol.hpp` already reserves for "input/telemetry from clients"). The host lowers the frame cap when average decode passes ~28 ms or skips rise, raises it when there's slack, and drops bitrate during loss bursts like the one on 11-20. This replaces the fixed 40 KB with "as much quality as this game allows at 30 fps" and handles disruptions. Test with the same 16-clip suite against fixed 40 KB.
2. **Display path, once the PCB/SSD1963 arrives:** each frame is 768 KB to push over the panel's parallel bus. That transfer has to overlap decoding (strip by strip, DMA, as the strips already do into PSRAM) or it eats the last few ms of slack. Measure decode + display together at 30 fps first, then V-Sync (roadmap). The ILI9341 can test the strip-to-panel path before then.
3. **Real games instead of gameplay videos,** on the PC with the GTX 1660 Super: needs nvJPEG restart markers first (`nvjpegEncoderParamsSetRestartInterval` + output check), then checks capture and encode under real GPU load.
4. **RAM headroom for the display:** decoder code in flash and Wi-Fi buffers internal (costs 0.3-1.6 ms decode, frees ~80 KB internal RAM). Decide once the display's buffer needs are known.
5. **Lower priority:** bitrate above 13.5 Mbps (decode-bound, so little to gain); 40 MHz channels; `ports.py` resync on a sequence restart.

Done since 11-02: host loop (sender thread, tick grid, frame spacing); frame-size cap (40 KB default for the ESP32-S3); restart markers for Quick Sync; router + Ethernet test setup; 16-clip benchmark harness (`tests/live_bench.py`).

## Roadmap
- **ESP32-S3 receiver:** receive, repair, split, decode, display.
- **Display sync (V-Sync), with the display step:** double-buffer the framebuffer (decode into the back buffer, swap on the panel's vsync via `esp_lcd`'s `on_vsync`) to stop tearing, and present on a fixed cadence (30 fps = every 2nd refresh at 60 Hz) to even out frame timing. Costs a second 768 KB framebuffer in PSRAM and up to ~17 ms latency; PSRAM bandwidth is the risk, bounce buffers (~20-30 KB internal RAM) the usual fix. The SPI ILI9341 on hand has no vsync callback, so this waits for the real panel.
- **Client capability handshake:** each device tells the host its limits (max FPS, bitrate, max frame size, layout), so one host can serve different boards.
- **ESP32-P4 client:** hardware JPEG decoder and MIPI-DSI display make 60 FPS realistic; its Wi-Fi (via an ESP32-C6) isn't much faster, so the bitrate budget stays similar.
- **Input and audio nodes:** controller input back to the host and an audio stream (ports reserved in `protocol.hpp`).
