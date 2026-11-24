# Benchmarks: ESP32-S3 JPEG decode

How fast the S3 turns the host's JPEGs into pixels: the receiver's real bottleneck. Back to the [README](../README.md). How the tuning was found: [esp32s3_decode_tuning.md](esp32s3_decode_tuning.md). How to run it: [`firmware/DEVELOPMENT.md` section 9](../firmware/DEVELOPMENT.md#9-jpeg-decode-benchmark-componentsdecode_bench).

**Setup**
- ESP32-S3 N16R8 (rev v0.2), both cores at 240 MHz, 8 MB octal PSRAM at 80 MHz, ESP-IDF 6.0.1, `-O2`. **Wi-Fi off** unless noted.
- `esp_new_jpeg` 1.0.2, 800x480 to RGB565 into a framebuffer in PSRAM. Times cover header parse + decode (+ getting the pixels into the framebuffer), median of 3 runs.
- 48 real host frames captured byte-for-byte off the wire: 4 gameplay clips (Tekken 8, CoD BO6, Dark Souls 3, Elden Ring) x Q60/75/90 x 4 frames, 13-134 KB.
- Two cores: restart markers (added losslessly) let each frame be cut at any 16-px block row into two standalone JPEGs; core 0 decodes the top, core 1 the bottom, started together.
- Tuned configuration: decoder code in IRAM, largest caches, and output in 16-row strips to internal RAM with GDMA copying them to PSRAM.

## Decode speed, tuned (2026-11-01)

| Quality | Avg frame | 1 core | 2 cores, 50/50 | 2 cores vs. 1 |
|---|---|---|---|---|
| Q60 | 42 KB | 49.8 ms, 20.1 fps | **27.1 ms, 36.9 fps** | 1.84x |
| Q75 | 55 KB | 55.4 ms, 18.0 fps | **30.3 ms, 33.0 fps** | 1.83x |
| Q90 | 90 KB | 70.4 ms, 14.2 fps | **38.5 ms, 26.0 fps** | 1.83x |

Two complete runs agree within 0.1 ms; every decode is byte-identical to a whole-frame reference decode. Out of the box, the same hardware did 17.0 fps on one core (matching Espressif's published 16.9 fps) and 26.6 fps on two at Q60.

**Per game** (2 cores, 50/50)

| Game | Q60 | Q75 | Q90 |
|---|---|---|---|
| Dark Souls 3 (20 / 24 / 45 KB) | 48.2 fps | 45.1 fps | 36.6 fps |
| Elden Ring (37 / 50 / 86 KB) | 39.5 fps | 34.8 fps | 26.8 fps |
| CoD Black Ops 6 (50 / 64 / 101 KB) | 34.6 fps | 31.1 fps | 24.5 fps |
| Tekken 8 (63 / 80 / 127 KB) | 30.0 fps | 26.2 fps | 20.6 fps |

**How the tuning got there** (2 cores, 50/50, Q60; details in [esp32s3_decode_tuning.md](esp32s3_decode_tuning.md))

| | Out of the box | + decoder in IRAM | + max caches | + strips + DMA |
|---|---|---|---|---|
| Time | 37.6 ms, 26.6 fps | 35.2 ms, 28.4 fps | 32.6 ms, 30.7 fps | **27.1 ms, 36.9 fps** |
| 2 cores vs. 1 (same config) | 1.57x | 1.67x | 1.76x | **1.84x** |
| Free internal RAM | 374 KB | 310 KB | 264 KB | 158 KB |

Each step cut traffic on the cache and external-memory bus the two cores share. Copying the strips with the CPU instead of DMA is *slower* than no strips at all (35.8 ms), so the DMA is essential.

**How close to 2x:** 1.84x is 92% of a perfect split. Of the remaining 2.2 ms at Q60, only 0.7 ms is the cores slowing each other down; 1.4 ms is one half of the frame taking longer than the other (content), which the adaptive split addresses.

## Adaptive split
The frame is cut where moving averages (weight 0.25 per frame) of each core's time say the cores will finish together: while one core's average is behind, boundary rows move to the other core one at a time, as long as each move shrinks the gap (a dead band of ~1 row, so it doesn't oscillate). Per-row times come free from the strip decoder. It doesn't need to know *why* a core is slower.

Tested with each game's 4 frames looped as a stand-in stream, against fixed 50/50 and an oracle (the best split for each frame, found by trying every row within 6 of the middle). "Load" is a stand-in for Wi-Fi: a high-priority task on core 0 busy-waiting 2.5 ms of every 10 ms tick (25%).

| | 50/50 | **Adaptive** | Oracle | Share of the oracle's gain |
|---|---|---|---|---|
| Q60, no load | 27.2 ms, 36.7 fps | **26.7 ms, 37.5 fps** | 26.3 ms | 59% |
| Q75, no load | 30.4 ms, 32.9 fps | **29.5 ms, 33.9 fps** | 29.2 ms | 70% |
| Q90, no load | 38.6 ms, 25.9 fps | **37.6 ms, 26.6 fps** | 37.0 ms | 58% |
| Q60, 25% load on core 0 | 34.9 ms, 28.7 fps | **30.5 ms, 32.8 fps** | 29.7 ms | 85% |
| Q75, 25% load | 39.1 ms, 25.6 fps | **33.8 ms, 29.6 fps** | 33.1 ms | 88% |
| Q90, 25% load | 49.4 ms, 20.2 fps | **43.0 ms, 23.2 fps** | 41.9 ms | 85% |

- **It settles after one frame** and then moves at most one row; it never oscillated.
- **It finds each game's direction by itself:** Tekken's heavy top half (HUD, crowd) moves the split up to 208/272, Dark Souls 3 down to 256/224, Elden Ring stays at 50/50.
- **Under load it decides whether 30 fps holds at Q60** (28.7 to 32.8 fps). Per game at Q60 under load: Dark Souls 3 41.5, Elden Ring 34.4, CoD 30.6, Tekken 8 27.7 fps.
- Weakest case: Dark Souls 3 under load (~45% of the oracle's gain), because one of its 4 test frames is a different scene; a real stream's consecutive frames are far more alike.
- The load is a smooth stand-in; real Wi-Fi load comes in bursts tied to the bitrate and still has to be measured.

## Over Wi-Fi (2026-11-02)
First measurements with the S3 on a real network. **Network:** a phone hotspot (Infinix SMART 5), 2.4 GHz channel 1, 802.11n 20 MHz, ESP RSSI -53 to -58 dBm, power save off. The PC was on the same hotspot over Wi-Fi, so every packet crosses the air twice (PC to phone, phone to ESP); a router with the PC on Ethernet should do better. How to run both tests: [`firmware/DEVELOPMENT.md` section 11](../firmware/DEVELOPMENT.md#11-network-benchmarks-wi-fi).

### Raw UDP throughput (`net_bench` + `tests/udp_blast.py`)
1208-byte packets (stream chunk size), evenly paced, 10 s per rate. Nothing else running on the ESP; Wi-Fi/lwIP buffers from Espressif's S3 throughput example.

| Offered | Received | Loss | CPU core 0 | CPU core 1 |
|---|---|---|---|---|
| 10 Mbps | 10.0 Mbps | 0% | 19.6% | 0% |
| 15 Mbps | 15.0 Mbps | 0% | 28.2% | 0% |
| 20 Mbps | 19.5 Mbps | 0% | 34.3% | 0% |
| 25 Mbps | 16.5 Mbps | 31% | 29.2% | 0% |
| 30-50 Mbps | ~12 Mbps | 59-63% | 20-27% | 0% |

- **Lossless up to 20 Mbps** on this link (one start-up loss of 0.8% at 5 Mbps aside).
- **Above ~20 Mbps it collapses rather than levels off:** the PC's own uplink (it pushed 33 Mbps) crowds the shared channel. Overshooting the link is worse than staying under it, so the host shouldn't guess: receiver feedback is needed.
- **Receiving costs ~1.9% of core 0 per Mbps, ~25% at 13.5 Mbps,** matching the 25% stand-in load used for the adaptive split. Core 1 stays idle.

### Streaming end to end (`stream_bench` + `tests/stream_replay.py`)
The whole receive path except the display: core 0 receives and reassembles into PSRAM, repairs single losses from parity, a controller on core 1 takes the newest complete frame, checks its CRC and decodes it on both cores (strips + DMA, adaptive split). The PC replays the stored frames (with restart markers) exactly as the host sends: protocol.hpp chunks, 1 parity per 8, paced over half the frame interval, 30 fps, **capped at 13.5 Mbps** like the host's rate control (stored frames can't be re-encoded, so frames over budget are held back, as at the host's quality floor). 15 s per phase.

| Phase | Sent | Decoded (of sent) | Frames lost | Decode time |
|---|---|---|---|---|
| Dark Souls 3 Q60 (20 KB) | 30 fps, 5.6 Mbps | **30 fps (100%)** | 0 | 21.8 ms |
| Dark Souls 3 Q75 (24 KB) | 30 fps, 6.9 Mbps | **30 fps (99%)** | 0.06/s | 24.2 ms |
| Elden Ring Q60 (37 KB) | 30 fps, 10.5 Mbps | 26 fps (86%) | 2.0/s | 29.7 ms |
| CoD BO6 Q60 (50 KB) | 28 fps, 13.5 Mbps | 15 fps (53%) | 12.5/s | 33.0 ms |
| Tekken 8 Q60 (63 KB) | 23 fps, 13.6 Mbps | 13 fps (55%) | 9.2/s | 36.5 ms |
| Elden Ring / CoD / Tekken Q75 | 18-29 fps, 13.6 Mbps | 10-16 fps (55-59%) | 7.7-12/s | 33-41 ms |

- **The path works:** every decoded frame's CRC matched the original (0 bad in ~3,000), every frame had its restart markers, and FEC repaired what it could.
- **Decoding holds up under receive load:** Dark Souls 3 Q60 takes 21.8 ms while receiving vs. 20.0 ms idle (+9%), and the adaptive split moves rows to core 1 (down to 183-195/297-285 on heavy frames) to make room for core 0's network work. Light content streams at a full 30 fps.
- **But reception tops out at ~10 Mbps while decoding,** so everything above that loses frames in bursts (FEC repairs only 1-3 chunks/s; bursts take out several chunks per group). Without decoding the same firmware and settings received the full 13.6 Mbps, and the raw test reached 20 Mbps, so decoding seemed to interfere with receiving, and not through CPU time: core 0 was only ~50% busy in the lossy phases. Pacing isn't it either: spreading packets over the whole frame interval instead of half gave the same ~10 Mbps. Follow-up tests below; the cause isn't settled.

### Chasing the reception problem (Tests A and B)
- **A 9.5 Mbps cap doesn't avoid it:** Elden Ring, CoD and Tekken still lost 2.6-4.9 frames/s at 9.5 Mbps, so it isn't a clean ceiling just under 10 Mbps.
- **Test A, decode on core 1 only** (core 0 only receives, ~20% busy), 13.5 Mbps cap, Q60: losses unchanged (CoD 16.0 vs. 15.5 frames/s, Tekken 10.9 vs. 12.4). **Core 0's CPU time is not the cause.**
- **Test B, Wi-Fi/lwIP buffers in internal RAM** (`stream_wifi_internal.defaults`; room made by keeping the decoder's code in flash): no lost frames and no repaired chunks in any phase, both modes. **But inconclusive:** during this test the PC's own uplink to the phone dropped from ~33 to ~10 Mbps (`udp_blast` could only push 10.5 Mbps), so only ~8 Mbps was offered, and the Test A firmware rerun under the same conditions was also lossless. Whether the PSRAM buffers or the hotspot link at higher rates caused the earlier losses needs a stable network (a router, PC on Ethernet) at 13.5 Mbps.
- **Side result: the decoder's code no longer needs IRAM.** From flash it decodes in 20.3 vs. 20.0 ms (Dark Souls 3 Q60) and 35.8 vs. 34.2 ms (Tekken 8 Q60), like the D-cache after strips + DMA. Leaving it in flash frees ~64 KB: with the Wi-Fi buffers internal, 95 KB stays free instead of 14 KB.

### Live host and the reception problem revisited (2026-11-02, evening)
Two phone hotspots this time (Infinix SMART 5 on channel 6, then TECNO CAMON 15 on channel 6), ESP RSSI -45 to -53 dBm, PC on the same hotspot over Wi-Fi (65 Mbps link). Stream firmware with Wi-Fi/lwIP buffers in **PSRAM** (the build that lost frames before).

**Raw UDP on the TECNO hotspot:** the PC can't send faster than ~13.5 Mbps (its `sendto` blocks; every packet crosses the air twice on one channel), and **all of it arrives: 0% loss at every offered rate from 5 to 30 Mbps.** On this network the link ceiling is the PC's uplink, right at the host's 13.5 Mbps cap.

**Replay, decode vs. receive-only back to back** (`stream_replay.py --modes decode,rx`, Q60, 15 s each): **0 lost chunks and 0 repairs in every phase, decoding or not, on both hotspots**, up to 12.7 Mbps (CoD/Tekken held at the cap). The same build lost 9-12 frames/s on CoD/Tekken in the first test.

**Live host, real gameplay:** `BitStreamer-S3-Host` (Quick Sync, now with a restart marker per MCU row, 29 per frame) captured a 1366x768 screen playing YouTube gameplay clips fullscreen (75 s each, 1080p60 sources pre-scaled to 1366x768 at 30 fps), and streamed at 30 fps with rate control (13.5 Mbps cap, Q30-70). The ESP decoded live frames (no CRC check possible; restart markers present in all). KB/frame is wire size: JPEG + packet headers + parity, about 1.135x the JPEG, so 50 KB on the wire is ~44 KB of JPEG.

| Clip | Host fps | Mbps | KB/frame (wire) | Quality avg (range) | ESP decoded fps | Decode | Skipped (ESP too slow) | Lost frames / chunks |
|---|---|---|---|---|---|---|---|---|
| Forza Horizon 5 (driving) | 27.0 | 9.4 | 43.0 | 69 (52-70) | 26.9 | 28.8 ms | 0.5/s | **0 / 0** |
| CoD BO6 (multiplayer) | 27.4 | 11.1 | 49.6 | 54 (35-70) | 27.0 | 31.3 ms | 0.8/s | **0 / 0** |
| Elden Ring (Limgrave) | 28.3 | 10.5 | 45.5 | 68 (52-70) | 27.9 | 30.1 ms | 0.9/s | **0 / 0** |
| Tekken 8 (ranked match) | 26.6 | 11.1 | 50.9 | 34 (30-47) | 25.9 | 31.9 ms | 1.2/s | **0 / 0** |
| Cyberpunk 2077 (dark interior) | 28.3 | 6.9 | 29.9 | 70 | 28.7 | 24.0 ms | 0.2/s | **0 / 0** |
| Fortnite | 26.0 | 10.7 | 50.0 | 60 (51-70) | 25.4 | 31.3 ms | 1.1/s | **0 / 0** |
| Hollow Knight (2D) | 28.6 | 8.3 | 35.3 | 70 | 28.9 | 26.1 ms | 0.1/s | **0 / 0** |

A first run with the clips played at their source 1080p60 (the player only managed 28-35 fps) gave the same: 0 lost, 0 repaired over 8.5 minutes. In ~17 minutes of live streaming, no chunk was lost and FEC never had to repair anything.

- **The ~10 Mbps reception problem did not reproduce**, not on replayed frames, not live, and decoding made no difference to reception (interleaved A/B). So the earlier losses most likely came from the hotspot link at the time (RSSI then -53 to -58 dBm on channel 1, and its uplink was seen degrading mid-test), not from the ESP decoding or PSRAM buffers. Not proven for rates above ~12.7 Mbps: this network can't carry more from a Wi-Fi PC.
- **The limit is now decoding, not the network.** Rate control holds heavy games at ~50 KB/frame on the wire (~44 KB JPEG), where decoding takes ~31-32 ms with the receive load, so the ESP skips 1 frame/s or so (26-28 of 30 fps). Tekken's water and foliage push quality down to 30-47 to stay within the bitrate.
- **The host sent 26-28 fps, not 30,** for two reasons, both on the PC side (see [host benchmarks](benchmarks_host.md#host-loop-over-a-real-wi-fi-uplink-2026-11-02)): its send call stalls for up to ~300 ms when the PC's Wi-Fi uplink pushes back, and the main loop never makes up a missed tick (27.7-30.0 loop steps/s); and with the clips at 30 fps, about 1 tick a second found no new screen content, because player and capture run on unsynchronised 30 Hz clocks. Played at 60 fps (Cyberpunk, Hollow Knight, 45 s each) every tick but ~0.2/s saw a new frame, so the second cause is a test artifact; real games render at 60+ fps.
- **Packet gaps inside a frame reached 100-180 ms** without any loss: sender-side stalls (the PC's Wi-Fi uplink or the host), absorbed by the receive buffers.

### Campus Wi-Fi, live host at 8 Mbps (2026-11-04)
Open university network (many dual-band APs; the ESP joined a 2.4 GHz AP at -47 to -51 dBm, the PC a 5 GHz one). PC to ESP works (no client isolation), but **the PC's Wi-Fi upload tops out at ~12-17 Mbps even with a 433 Mbps link and even to the gateway alone** (Ookla agrees, ~13 Mbps), the same ceiling as on the hotspot: the PC's Intel AC 3165 (or its driver, 19.51.33.1 of 2020) is the limit, not the network or the ESP. In replay at 13.5 Mbps the PC sent only 5-11 Mbps in bursts (gaps of 115-155 ms), with 0 frames lost.

One live pass over the single-player clips (60 s each, 1366x768 at 30 fps) at **8 Mbps, 40 KB frame cap, Q20-70**:

| Clip | Host fps | Mbps | JPEG KB | Quality avg (range) | ESP decoded fps | Decode | Skipped | Lost / repaired chunks |
|---|---|---|---|---|---|---|---|---|
| Forza Horizon 5 | 22.0 | 5.3 | 25.9 | 36 (25-66) | 21.6 | 24.9 ms | 0.9/s | 0 / 12 |
| Elden Ring | 21.6 | 5.2 | 25.9 | 44 (23-70) | 21.2 | 25.1 ms | 1.1/s | 0 / 0 |
| Cyberpunk 2077 | 22.4 | 4.8 | 23.0 | 66 (41-70) | 21.9 | 23.8 ms | 1.3/s | 0 / 0 |
| God of War | 21.1 | 5.0 | 25.4 | 52 (27-70) | 20.3 | 24.7 ms | 1.4/s | 0 / 1 |
| The Last of Us Part II | 27.4 | 6.7 | 26.1 | 40 (30-70) | 26.0 | 25.0 ms | 2.1/s | 0 / 0 |
| NFS Heat | 26.7 | 6.6 | 26.2 | 25 (20-42) | 26.3 | 24.9 ms | 1.1/s | 0 / 0 |
| Tekken 8 | 24.2 | 7.4 | 32.5 | 20 (20-25) | 23.4 | 27.5 ms | 1.4/s | 0 / 1 |

- **No frame lost; the ESP decoded 95% of what arrived** (23.8 received, 22.6 decoded fps on average) at 24-27.5 ms per frame, well inside the 33 ms budget.
- **The 5% skipped is bunching, not decode speed:** the host's send averaged 19-35 ms (17 expected) with stalls up to 530 ms, so after a stall frames arrive back to back and the ESP keeps only the newest. A fixed tick grid and a send thread on the host (status, next steps) would spread them out again.
- **The host sent only 21-27 fps at 5-7 Mbps**, under the 8 Mbps cap: the PC's uplink was worse than in the morning test (63% signal).
- **The 40 KB cap never engaged:** 8 Mbps allows ~29 KB of JPEG per frame, so the bitrate set quality, and heavy scenes fell to Q20-40. The frame cap only matters once the bitrate allows ~13 Mbps or more.

### Frame-size cap on the ESP (2026-11-05)
Phone hotspot (Infinix, ESP at -55 dBm), new host loop (sender thread + frame spacing), 13.5 Mbps rate control, Q20-70, the 7 clips once per setting. The PC's sends hardly stalled this time (send 16.3-17.1 ms avg), so the host held 27.7-29.9 fps throughout. The ESP's USB serial dropped out twice (Tekken at 44 KB, the whole 40 KB pass), so those have host data only.

| Clip | No cap | 44 KB | 40 KB (host only) | 36 KB |
|---|---|---|---|---|
| Forza Horizon 5 | Q69, 28.7 fps, 1.66 skips/s | Q67, 28.9 fps, 1.26 | Q61 | Q54, 29.6 fps, 0.07 |
| Elden Ring | Q68, 28.6 fps, 1.51 | Q66, 29.5 fps, 0.91 | Q63 | Q57, 29.9 fps, 0.05 |
| God of War | Q70, 29.4 fps, 0.61 | Q69, 29.7 fps, 0.63 | Q68 | Q65, 28.9 fps, 1.38 |
| The Last of Us Part II (30 fps source) | Q69, 25.9 fps, 2.40 | Q66, 27.6 fps, 0.70 | Q63 | Q56, 27.0 fps, 1.32 |
| NFS Heat | Q59, 27.5 fps, 2.65 | Q53, 29.5 fps, 0.57 | Q47 | Q39, 30.1 fps, 0.40 |
| Cyberpunk 2077 | Q70, 30.3 fps, 0.09 | Q70, 30.3 fps, 0.07 | Q70 | Q70, 30.1 fps, 0.02 |
| Tekken 8 (stress) | Q33, 27.1 fps, 3.14 | - | Q25 | Q21, 29.3 fps, 0.67 |

Average of the five single-player clips (Forza, Elden Ring, God of War, TLOU2, NFS Heat):

| Cap | Quality | Decoded fps | Skipped/s | Decode |
|---|---|---|---|---|
| none | 67 | 28.0 | 1.77 | 29.8 ms |
| 44 KB | 64 | 29.0 | 0.81 | 29.1 ms |
| 36 KB | 54 | 29.1 | 0.64 | 27.1 ms |

- **44 KB halves the skips for 3 quality points**; 36 KB gains little more on average (0.64 vs. 0.81/s) for another 10 points. At 36 KB Forza, Elden Ring and NFS run at a full 30 fps, but God of War and TLOU2 skipped more than at 44 KB although they decoded faster (26.8-27.2 ms): those skips came from arrival timing, not decode time, so differences under ~1 skip/s between runs are partly noise.
- **The ESP is now at ~29 of 30 fps on single-player games** with no loss (2 frames in TLOU2 without a cap, from 1 lost chunk), versus 26-28 fps with the old host.
- **Default: 44 KB** for the ESP32-S3 at the time. The host-only prediction suggested 40 KB; on this hotspot 44 KB already took most of the gain. **Changed to 40 KB** after the Ethernet run ([2026-11-20](#router-pc-on-ethernet-2026-11-20)): on a clean network 40 KB holds a steady 30 fps.

### Laptop hotspot: frames arrive in clumps (2026-11-06)
Windows Mobile Hotspot on the PC's Intel AC 3165 (2.4 GHz channel 6, ESP at -24 dBm) carries up to ~22.5 Mbps from the PC, the most of any network so far, but **every frame arrives with a ~54 ms hole in it** (median longest packet gap per second 54.3 ms, against 10.6 ms on a phone hotspot). It stays when the PC's own Wi-Fi connection is dropped, so it isn't the radio switching channels between the hotspot and its 5 GHz uplink; most likely the card's hotspot mode (Wi-Fi Direct group owner) leaves the channel on a schedule. Frames then complete in clumps and the ESP keeps only the newest: the full frame-cap suite decoded only 20-22 fps (8-10 skips/s) on every setting, with no loss, and replayed Elden Ring Q60 18.4 fps against 26.2 on the phone hotspot. Decoding also slowed by ~2 ms per frame, with receive bursts landing on top of it. **Not usable for benchmarks;** a phone hotspot or a router is.

### Home router, PC on Wi-Fi (2026-11-20)
A home router (2.4 GHz channel 3, 20 MHz, 13 other networks in range, 5 of them overlapping), the PC and the ESP both on its Wi-Fi (PC link 72 Mbps at 99% signal, ESP at -50 to -54 dBm). The PC pushes ~37 Mbps of UDP to the router, against ~13 on the hotspots and campus, but every packet then crosses the air a second time to the ESP. Same host and firmware as on 11-05, 13.5 Mbps rate control, Q20-70, the 7 clips plus Dark Souls 3, Bloodborne, Cyberpunk driving and Arkham Knight (11 clips, ~12 min per setting). (Campus Wi-Fi, tried first with the PC on Ethernet, no longer gives the ESP an address: no DHCP lease from any AP of either open network, and a fixed IP associated but got no traffic. It filters the device now.)

Average of the five single-player clips (Forza, Elden Ring, God of War, TLOU2, NFS Heat):

| Cap | Host fps | Quality | Decoded fps | Skipped/s | Decode | Lost frames (5 clips) |
|---|---|---|---|---|---|---|
| none | 26.9 | 67 | 25.3 | 2.23 | 29.9 ms | 12 |
| 44 KB | 23.3 | 65 | 22.6 | 1.03 | 28.8 ms | 48 |
| 40 KB | 26.6 | 60 | 25.3 | 1.87 | 28.3 ms | 3 |
| 36 KB | 27.8 | 54 | 27.7 | 0.72 | 27.0 ms | 4 |

Per clip (decoded fps, quality):

| Clip | No cap | 44 KB | 40 KB | 36 KB |
|---|---|---|---|---|
| Forza Horizon 5 | 25.3, Q69 | 22.9, Q67 | 25.1, Q62 | 29.2, Q54 |
| Elden Ring | 23.6, Q68 | 24.2, Q66 | 24.4, Q63 | 25.5, Q57 |
| God of War | 29.2, Q70 | 26.1, Q69 | 27.3, Q68 | 27.2, Q65 |
| TLOU2 (30 fps source) | 23.5, Q69 | 23.2, Q67 | 22.4, Q62 | 27.0, Q56 |
| NFS Heat | 25.0, Q59 | 16.6, Q54 | 27.3, Q47 | 29.4, Q39 |
| Cyberpunk 2077 (dark interior) | 28.9, Q70 | 29.0, Q70 | 28.8, Q70 | 28.6, Q70 |
| Dark Souls 3 | 28.5, Q69 | 24.8, Q68 | 25.5, Q67 | 28.6, Q64 |
| Bloodborne | 25.7, Q67 | 26.2, Q64 | 27.5, Q61 | 28.0, Q56 |
| Cyberpunk 2077 (night driving) | 26.9, Q50 | 23.3, Q44 | 26.7, Q37 | 28.8, Q30 |
| Arkham Knight (night driving, rain) | 29.7, Q70 | 22.1, Q70 | 29.6, Q69 | 28.4, Q67 |
| Tekken 8 (stress) | 26.6, Q33 | 21.6, Q29 | 29.2, Q25 | 29.8, Q21 |

- **No better than a phone hotspot, because the PC's sends still stall.** Sends stalled for 300-1000 ms several times a minute, and the ESP's receive gaps match them, so the host managed 23-28 fps and the ESP got ~25 fps against ~29 on the Infinix hotspot. The router's headroom doesn't help a Wi-Fi PC on a crowded 2.4 GHz channel.
- **The air changed between passes more than the caps did.** The 44 KB pass ran during the worst stalls (host 17-27 fps, 48 frames lost), so it reads worse than no cap; the 36 KB pass, 25 minutes later, had few (host 26-29 fps). Compare the caps through the 11-05 run; this one only says the ESP decodes ~96-99% of what arrives at every cap.
- **36 KB nearly reached 30 fps** (27.7 decoded, 0.72 skips/s) but costs 13 quality points, and the night-driving clips fall to Q30-37 at 36-40 KB: their rain, lights and fine detail compress badly. Arkham Knight, Dark Souls 3 and the Cyberpunk interior stay at Q64-70 at every cap.
- **Test harness:** the first attempt lost ~4 of the 11 clips per pass: Windows turned the display off after 10 minutes without input, and screen capture was denied (`0x80070005`) until the PC was unlocked. Earlier suites had 7 clips and stayed under 10 minutes. `live_bench.py` now keeps the display on for the run.

### Router, PC on Ethernet (2026-11-20)
The same router and clips, the PC now on Ethernet to it (100 Mbps link; 1.0 ms ping to the router, 80 Mbps UDP sent without strain), the ESP on its Wi-Fi at -37 to -50 dBm. The only wireless hop left is router to ESP. Three settings, 11 clips each, 13.5 Mbps rate control, Q20-70, no capture or serial problems.

**Reading the fps numbers:** the host and the ESP each count frames on their own one-second clock, so the ESP's received fps runs up to ~0.5 above what the host reports sending (30.2 vs. 29.7). The tables therefore give each stage's drop as a share of its own input: the host against its 30 ticks, the ESP's skips against the frames it received whole.

Per clip (average quality, ESP decoded fps, % of received frames the ESP skipped):

| Clip | No cap | 44 KB | 40 KB |
|---|---|---|---|
| Forza Horizon 5 | Q69, 28.8 fps, 5% | Q67, 29.4 fps, 2% | Q61, 29.9 fps, 0% |
| Elden Ring | Q68, 28.9 fps, 5% | Q66, 29.4 fps, 3% | Q63, 29.2 fps, 4% |
| Cyberpunk 2077 (dark interior) | Q70, 30.4 fps, 0% | Q70, 30.2 fps, 0% | Q70, 30.3 fps, 0% |
| God of War | Q70, 29.7 fps, 2% | Q69, 29.7 fps, 2% | Q68, 27.4 fps, 9%, 7 lost* |
| TLOU2 (30 fps source) | Q69, 27.1 fps, 2% | Q66, 27.6 fps, 2% | Q62, 26.3 fps, 7%, 9 lost* |
| NFS Heat | Q59, 28.2 fps, 6% | Q54, 29.4 fps, 3% | Q47, 13.8 fps, 52%, 141 lost* |
| Dark Souls 3 | Q69, 29.7 fps, 1% | Q68, 30.1 fps, 1% | Q67, 30.1 fps, 0% |
| Bloodborne | Q67, 28.9 fps, 4% | Q64, 29.7 fps, 2% | Q61, 30.2 fps, 0% |
| Cyberpunk 2077 (night driving) | Q50, 28.0 fps, 7% | Q44, 29.3 fps, 3% | Q37, 30.0 fps, 0% |
| Arkham Knight (night driving, rain) | Q70, 30.1 fps, 0% | Q70, 30.3 fps, 0% | Q69, 30.0 fps, 1% |
| Tekken 8 (stress) | Q33, 27.4 fps, 10% | Q29, 28.6 fps, 5% | Q25, 30.1 fps, 0% |

\* A radio disruption on the router-to-ESP hop during the 40 KB pass: the host sent normally (sends under 22 ms) and RSSI stayed at -37 to -43 dBm, but packet gaps of 300-600 ms and bursts of up to 30 lost chunks hit the ESP, likely other traffic on the channel. Lost frames are missing from the ESP's decoded fps and its skip % too.

Summary, where each stage drops frames:

| Cap | Clips | Quality | Host: ticks without a frame sent | Lost in the air | ESP: received but skipped | Decode |
|---|---|---|---|---|---|---|
| none | all 11 | 63 | 1.9% | 0 | 3.8% | 28.9 ms |
| 44 KB | all 11 | 61 | 1.6% | 0 | 2.1% | 28.3 ms |
| 40 KB | all 11 | 57 | 1.7% | 157 frames (disruption) | 6.5% | 29.1 ms |
| none | 8 undisturbed | 62 | 1.2% | 0 | 4.0% | 28.8 ms |
| 44 KB | 8 undisturbed | 60 | 1.0% | 0 | 2.0% | 28.2 ms |
| **40 KB** | 8 undisturbed | 57 | **1.0%** | **0** | **0.8%** | 27.5 ms |

The 8 undisturbed clips are those no pass had trouble with (all but GoW, TLOU2 and NFS Heat), so all three caps compare on the same air.

- **The PC's Wi-Fi was the bottleneck:** on Ethernet the host misses only 1-2% of its 30 ticks (the clips' own timing: TLOU2 is a 30 fps source, the rest play on a clock not synced to capture), its sends never stall (max 20-30 ms against 300-1000 ms on Wi-Fi), packet gaps inside a frame stay at ~10 ms, and no frame is lost in the two undisturbed passes.
- **With the network clean, the decoder is the only limit left**, and the cap sets how often it overruns: 4% of received frames skipped with no cap, 2% at 44 KB, under 1% at 40 KB. **New default: 40 KB**, about 3 quality points under 44 KB. End to end that is ~98% of the 30 ticks decoded, and the ~1% the host misses is a test artifact (a game renders more often than the clips change).
- **Per game at 40 KB**, every undisturbed clip runs at a full 30 fps with 0-1% skipped, except Elden Ring (4%: open grass is its heaviest content, ~42 KB at Q63). Quality spans Q25 (Tekken) to Q70 (dark scenes); the single-player games sit at Q61-70 except NFS Heat (Q47) and Cyberpunk night driving (Q37).
- **The 2.4 GHz air is the remaining risk:** one disruption in ~35 minutes cost NFS Heat half its frames for a minute, beyond what FEC repairs (1 chunk in 8). Receiver feedback to the host (status, next steps) is what would let the stream back off through it.
- **Clip caveat:** the Elden Ring clip includes a death and a loading screen around 20-35 s (black, then a static screen), so its averages are a little easier than continuous gameplay.

### Router, PC on Ethernet, 16 clips (2026-11-24)
The setup of 11-20 (PC on Ethernet, ESP on the router's 2.4 GHz Wi-Fi, now at -26 to -32 dBm), with the suite grown to 16 clips: the 11 of 11-20 plus Hollow Knight (2D), two MOBAs (League of Legends, Dota 2) and two more competitive shooters (CoD Black Ops 6, Fortnite). 13.5 Mbps rate control, Q20-70, three settings of ~17 minutes each. A clean run: no capture or serial problems and no radio disruption, only scattered single lost frames (11-14 per 16-minute pass).

Per game at the **40 KB default** (host: fps sent and stream bitrate; ESP: fps decoded, decode time, share of received frames skipped, frames lost, longest packet gap inside a frame). The ESP counts on its own one-second clock, so its fps can read a few tenths above the host's; skipped % is against what it received:

| Game | Quality (range) | JPEG | Host fps | Mbps | Decoded fps | Decode | Skipped | Lost frames | Gap |
|---|---|---|---|---|---|---|---|---|---|
| Forza Horizon 5 | 61 (46-70) | 36.8 KB | 29.5 | 10.2 | 29.4 | 28.7 ms | 2.0% | 1 | 9 ms |
| Elden Ring | 63 (40-70) | 35.1 KB | 29.8 | 9.8 | 30.0 | 28.3 ms | 0.7% | 2 | 12 ms |
| Cyberpunk 2077 (dark interior) | 70 (68-70) | 24.7 KB | 29.8 | 7.0 | 30.3 | 23.1 ms | 0.0% | 0 | 10 ms |
| God of War | 68 (49-70) | 32.6 KB | 29.7 | 9.1 | 30.1 | 26.9 ms | 0.3% | 1 | 10 ms |
| TLOU2 (30 fps source) | 63 (54-70) | 35.9 KB | 27.9 | 9.4 | 28.3 | 28.2 ms | 0.4% | 2 | 10 ms |
| NFS Heat | 47 (28-68) | 36.6 KB | 29.6 | 10.2 | 29.9 | 28.3 ms | 0.5% | 1 | 10 ms |
| Dark Souls 3 | 67 (47-70) | 31.0 KB | 29.6 | 8.7 | 30.1 | 26.5 ms | 0.6% | 0 | 10 ms |
| Bloodborne | 61 (38-70) | 35.3 KB | 29.6 | 9.9 | 30.0 | 28.3 ms | 1.2% | 0 | 11 ms |
| Cyberpunk 2077 (night driving) | 37 (30-52) | 37.2 KB | 29.6 | 10.4 | 29.9 | 28.5 ms | 0.9% | 1 | 13 ms |
| Arkham Knight (night driving, rain) | 69 (56-70) | 33.0 KB | 29.8 | 9.2 | 30.2 | 26.9 ms | 0.4% | 0 | 11 ms |
| Hollow Knight (2D) | 70 (69-70) | 30.5 KB | 29.6 | 8.5 | 30.0 | 25.8 ms | 0.5% | 0 | 11 ms |
| League of Legends (MOBA) | 42 (34-54) | 37.2 KB | 29.8 | 10.4 | 29.9 | 29.0 ms | 1.4% | 0 | 9 ms |
| Dota 2 (MOBA) | 52 (34-65) | 37.5 KB | 29.5 | 10.5 | 29.7 | 29.2 ms | 1.5% | 0 | 10 ms |
| CoD Black Ops 6 (stress) | 44 (28-70) | 36.8 KB | 29.7 | 10.3 | 29.8 | 28.9 ms | 1.7% | 0 | 10 ms |
| Fortnite (stress) | 48 (39-70) | 36.9 KB | 29.8 | 10.3 | 29.5 | 28.9 ms | 2.6% | 1 | 17 ms |
| Tekken 8 (stress) | 25 (21-32) | 37.3 KB | 29.5 | 10.3 | 28.2 | 29.6 ms | 6.0% | 2 | 34 ms |

Per game at **44 KB** (same columns):

| Game | Quality (range) | JPEG | Host fps | Mbps | Decoded fps | Decode | Skipped | Lost frames | Gap |
|---|---|---|---|---|---|---|---|---|---|
| Forza Horizon 5 | 67 (54-70) | 39.8 KB | 29.5 | 11.1 | 27.4 | 30.5 ms | 9.3% | 3 | 18 ms |
| Elden Ring | 66 (46-70) | 37.3 KB | 29.7 | 10.4 | 29.2 | 29.2 ms | 3.5% | 1 | 11 ms |
| Cyberpunk 2077 (dark interior) | 70 (70-70) | 24.7 KB | 29.8 | 7.0 | 30.2 | 23.2 ms | 0.3% | 0 | 12 ms |
| God of War | 69 (57-70) | 33.3 KB | 29.5 | 9.3 | 29.7 | 27.2 ms | 1.0% | 0 | 10 ms |
| TLOU2 (30 fps source) | 67 (60-70) | 38.2 KB | 27.8 | 9.9 | 27.6 | 29.1 ms | 2.5% | 2 | 10 ms |
| NFS Heat | 54 (33-70) | 40.4 KB | 29.5 | 11.2 | 29.3 | 29.8 ms | 2.7% | 1 | 10 ms |
| Dark Souls 3 | 68 (54-70) | 31.7 KB | 29.6 | 8.8 | 29.8 | 26.6 ms | 1.0% | 1 | 10 ms |
| Bloodborne | 65 (45-70) | 37.1 KB | 29.7 | 10.4 | 29.6 | 29.0 ms | 2.7% | 0 | 10 ms |
| Cyberpunk 2077 (night driving) | 44 (36-61) | 41.2 KB | 29.6 | 11.4 | 29.1 | 29.9 ms | 3.3% | 1 | 11 ms |
| Arkham Knight (night driving, rain) | 70 (63-70) | 33.2 KB | 29.8 | 9.3 | 30.1 | 27.0 ms | 0.5% | 1 | 10 ms |
| Hollow Knight (2D) | 70 (70-70) | 30.5 KB | 29.8 | 8.6 | 30.2 | 25.7 ms | 0.2% | 0 | 8 ms |
| League of Legends (MOBA) | 49 (40-61) | 40.9 KB | 29.7 | 11.4 | 28.7 | 30.5 ms | 4.9% | 0 | 9 ms |
| Dota 2 (MOBA) | 58 (40-70) | 41.4 KB | 29.6 | 11.5 | 28.8 | 30.6 ms | 4.8% | 2 | 9 ms |
| CoD Black Ops 6 (stress) | 50 (32-70) | 40.3 KB | 29.6 | 11.2 | 28.9 | 30.3 ms | 4.2% | 1 | 11 ms |
| Fortnite (stress) | 55 (45-70) | 40.5 KB | 29.9 | 11.4 | 29.2 | 30.2 ms | 3.6% | 0 | 9 ms |
| Tekken 8 (stress) | 29 (25-37) | 40.9 KB | 29.9 | 11.5 | 28.9 | 30.5 ms | 5.0% | 0 | 8 ms |

Per game with **no cap** (same columns):

| Game | Quality (range) | JPEG | Host fps | Mbps | Decoded fps | Decode | Skipped | Lost frames | Gap |
|---|---|---|---|---|---|---|---|---|---|
| Forza Horizon 5 | 69 (60-70) | 41.3 KB | 29.6 | 11.5 | 28.6 | 30.4 ms | 5.1% | 2 | 11 ms |
| Elden Ring | 68 (52-70) | 38.6 KB | 29.8 | 10.8 | 28.8 | 29.8 ms | 5.4% | 1 | 12 ms |
| Cyberpunk 2077 (dark interior) | 70 (70-70) | 24.7 KB | 28.9 | 6.7 | 29.5 | 23.1 ms | 0.1% | 0 | 10 ms |
| God of War | 70 (62-70) | 33.6 KB | 29.4 | 9.3 | 29.6 | 27.3 ms | 1.2% | 1 | 8 ms |
| TLOU2 (30 fps source) | 69 (65-70) | 39.8 KB | 27.4 | 10.2 | 27.1 | 29.6 ms | 2.9% | 1 | 8 ms |
| NFS Heat | 59 (37-70) | 43.3 KB | 29.8 | 12.1 | 28.5 | 30.9 ms | 6.2% | 0 | 8 ms |
| Dark Souls 3 | 69 (60-70) | 32.5 KB | 29.9 | 9.1 | 29.9 | 27.0 ms | 1.6% | 0 | 10 ms |
| Bloodborne | 67 (51-70) | 38.4 KB | 29.5 | 10.7 | 28.9 | 29.5 ms | 3.8% | 0 | 7 ms |
| Cyberpunk 2077 (night driving) | 50 (42-67) | 44.5 KB | 29.6 | 12.3 | 28.0 | 30.9 ms | 6.5% | 1 | 11 ms |
| Arkham Knight (night driving, rain) | 70 (67-70) | 33.3 KB | 29.8 | 9.3 | 30.3 | 27.0 ms | 0.2% | 0 | 8 ms |
| Hollow Knight (2D) | 70 (70-70) | 30.6 KB | 29.8 | 8.6 | 30.2 | 25.6 ms | 0.0% | 2 | 8 ms |
| League of Legends (MOBA) | 55 (45-66) | 44.3 KB | 29.7 | 12.3 | 27.5 | 31.8 ms | 8.8% | 1 | 9 ms |
| Dota 2 (MOBA) | 63 (45-70) | 44.5 KB | 29.7 | 12.4 | 27.5 | 32.0 ms | 9.4% | 0 | 12 ms |
| CoD Black Ops 6 (stress) | 55 (36-70) | 43.5 KB | 29.8 | 12.1 | 27.9 | 31.6 ms | 7.7% | 1 | 10 ms |
| Fortnite (stress) | 60 (52-70) | 43.5 KB | 29.9 | 12.2 | 27.9 | 31.5 ms | 8.2% | 0 | 11 ms |
| Tekken 8 (stress) | 33 (28-42) | 44.4 KB | 29.8 | 12.4 | 26.5 | 32.6 ms | 12.5% | 4 | 14 ms |

All three caps side by side (average quality, ESP decoded fps, % of received frames the ESP skipped):

| Clip | No cap | 44 KB | 40 KB |
|---|---|---|---|
| Forza Horizon 5 | Q69, 28.6 fps, 5% | Q67, 27.4 fps, 9% | Q61, 29.4 fps, 2% |
| Elden Ring | Q68, 28.8 fps, 5% | Q66, 29.2 fps, 4% | Q63, 30.0 fps, 1% |
| Cyberpunk 2077 (dark interior) | Q70, 29.5 fps, 0% | Q70, 30.2 fps, 0% | Q70, 30.3 fps, 0% |
| God of War | Q70, 29.6 fps, 1% | Q69, 29.7 fps, 1% | Q68, 30.1 fps, 0% |
| TLOU2 (30 fps source) | Q69, 27.1 fps, 3% | Q67, 27.6 fps, 2% | Q63, 28.3 fps, 0% |
| NFS Heat | Q59, 28.5 fps, 6% | Q54, 29.3 fps, 3% | Q47, 29.9 fps, 0% |
| Dark Souls 3 | Q69, 29.9 fps, 2% | Q68, 29.8 fps, 1% | Q67, 30.1 fps, 1% |
| Bloodborne | Q67, 28.9 fps, 4% | Q65, 29.6 fps, 3% | Q61, 30.0 fps, 1% |
| Cyberpunk 2077 (night driving) | Q50, 28.0 fps, 7% | Q44, 29.1 fps, 3% | Q37, 29.9 fps, 1% |
| Arkham Knight (night driving, rain) | Q70, 30.3 fps, 0% | Q70, 30.1 fps, 1% | Q69, 30.2 fps, 0% |
| Hollow Knight (2D) | Q70, 30.2 fps, 0% | Q70, 30.2 fps, 0% | Q70, 30.0 fps, 1% |
| League of Legends (MOBA) | Q55, 27.5 fps, 9% | Q49, 28.7 fps, 5% | Q42, 29.9 fps, 1% |
| Dota 2 (MOBA) | Q63, 27.5 fps, 9% | Q58, 28.8 fps, 5% | Q52, 29.7 fps, 1% |
| CoD Black Ops 6 (stress) | Q55, 27.9 fps, 8% | Q50, 28.9 fps, 4% | Q44, 29.8 fps, 2% |
| Fortnite (stress) | Q60, 27.9 fps, 8% | Q55, 29.2 fps, 4% | Q48, 29.5 fps, 3% |
| Tekken 8 (stress) | Q33, 26.5 fps, 13% | Q29, 28.9 fps, 5% | Q25, 28.2 fps, 6% |

By game type (host: ticks without a frame sent; ESP: received frames skipped):

| Games | Cap | Quality | JPEG | Decode | Host misses | ESP skips | Decoded fps |
|---|---|---|---|---|---|---|---|
| Single-player + 2D (11) | none | 66 | 36.4 KB | 28.3 ms | 2.0% | 3.0% | 29.0 |
| | 44 KB | 64 | 35.2 KB | 27.9 ms | 1.7% | 2.5% | 29.3 |
| | **40 KB** | 61 | 33.5 KB | 27.2 ms | 1.7% | **0.7%** | **29.8** |
| MOBA (2) | none | 59 | 44.4 KB | 31.9 ms | 1.0% | 9.1% | 27.5 |
| | 44 KB | 54 | 41.1 KB | 30.6 ms | 1.1% | 4.9% | 28.7 |
| | **40 KB** | 47 | 37.4 KB | 29.1 ms | 1.2% | **1.4%** | **29.8** |
| Competitive (CoD, Fortnite, Tekken) | none | 50 | 43.8 KB | 31.9 ms | 0.6% | 9.5% | 27.4 |
| | 44 KB | 45 | 40.6 KB | 30.3 ms | 0.8% | 4.3% | 29.0 |
| | **40 KB** | 39 | 37.0 KB | 29.2 ms | 1.0% | **3.4%** | **29.2** |
| All 16 | none | 62 | 38.8 KB | 29.4 ms | 1.6% | 5.0% | 28.5 |
| | 44 KB | 59 | 37.0 KB | 28.7 ms | 1.4% | 3.1% | 29.2 |
| | **40 KB** | 55 | 34.7 KB | 27.8 ms | 1.5% | **1.3%** | **29.7** |

- **Repeats 11-20 on more games: 40 KB holds ~30 fps.** Every single-player clip decodes 28.3-30.3 fps at 40 KB with 0-2% skipped (TLOU2's 28.3 is its 30 fps source). Without a cap the same games skip 3% on average and up to 6.5% (NFS Heat, Cyberpunk driving).
- **Skips follow decode time, and decode time follows frame size:** averaged per game type and cap, decodes of 27-29 ms skip 1-3%, 30-31 ms 4-5%, 32 ms 9% (MOBAs and shooters uncapped, ~44 KB frames). The decoder needs a few ms of slack under the 33 ms budget because frames don't arrive evenly; the 40 KB cap keeps average decode at 27-29 ms.
- **The cap's price is quality in busy scenes:** the single-player games lose 5 points (66 to 61), the MOBAs 12 (LoL drops to Q42: dense HUD and many small units), the shooters 11 (CoD Q44, Fortnite Q48, Tekken Q25). Dark scenes, Arkham Knight and Hollow Knight stay at Q69-70 and never touch the cap.
- **Hollow Knight (2D) is the easiest content so far:** 30.6 KB at Q70, 25.7 ms, 0-0.5% skipped at every setting.
- **Competitive games still skip 3.4% at 40 KB** (Tekken 6%, Fortnite 2.6%): their frames sit right at the cap most of the time, so decode stays ~29 ms with less slack. Not the target use; a lower cap for them would trade more quality.
- **The network was quiet this time:** packet gaps inside a frame stayed at ~8-12 ms (Tekken at 40 KB peaked at 34 ms), and 11-14 lost frames per pass are single frames, not the minute-long disruption of 11-20. Host sends never exceeded 47 ms.

### Internal RAM budget
The S3 has ~220-235 KB of internal RAM for allocations once the code that needs it is placed. Measured in the stream build:

| | Free internal RAM |
|---|---|
| At start (decoder code in IRAM, Wi-Fi driver linked) | 235 KB |
| + 4 strip buffers (102 KB) | 133 KB |
| + the 2 strip decoders and their tasks, + Wi-Fi up (Wi-Fi alone ~70 KB: driver, 16 static RX buffers, tasks) | **14 KB** |

It doesn't fit with the decode tuning as benchmarked (64 KB D-cache): Wi-Fi failed to start, and later tasks failed to get stacks. What made it fit:
- **D-cache 64 to 32 KB: free now.** With strips + DMA the 768 KB of output no longer passes through the cache, so the bigger cache stopped mattering: 20.0 vs. 19.9 ms (Dark Souls 3), 34.2 vs. 34.2 ms (Tekken 8).
- Opening only the strip decoders (the decode benchmark also opens whole-frame ones).
- The receive and controller tasks' stacks in PSRAM (`xTaskCreatePinnedToCoreWithCaps`); the decode workers keep internal stacks.
- lwIP's code in flash, Wi-Fi/lwIP dynamic buffers in PSRAM (`SPIRAM_TRY_ALLOCATE_WIFI_LWIP`).

Cutting Wi-Fi's own receive settings instead (10 static buffers, block-ack window 16, its code out of IRAM) also freed room, but made no difference to the ~10 Mbps ceiling, so those settings are back at their throughput values.

### Bugs the streaming test found
- **Decoding ran on one core at a time from core 1:** `run()` woke core 1's worker first, which is right when called from core 0 (the decode benchmark) but preempts the caller when called from core 1 (the stream controller), so the halves decoded one after the other (42 ms instead of 21). It now wakes the other core's worker first, whichever core calls it.
- **A restarted sender was ignored:** frame numbers restarting at 0 looked like late packets of old frames until they caught up. A jump of more than 64 frames backwards now resyncs. The host has the same issue on restart; `ports.py` only escapes it by being restarted with it.
- **Out of RAM failed late:** task creation wasn't checked, so the first frame crashed on a missing task. Creation is now checked and reported.

## Decode time vs. frame size
Least-squares fit over the 48 frames (out-of-the-box configuration, max error ~3 ms): **1 core 40.4 ms + 0.44 ms/KB, 2 cores 24.8 ms + 0.30 ms/KB.** Most of the time is fixed per-pixel work (IDCT, colour conversion, writing 768 KB), so lowering quality helps only so much. The tuning cut the fixed part most, so small frames gained the most (Dark Souls 3 +29%, Tekken 8 Q90 +8%). Under load, two cores need frames of roughly **45-50 KB or less** for 30 fps.

## Other findings

| Question | Result |
|---|---|
| Do restart markers slow decoding? | No: +0.03-0.07% decode time, +0.14% bytes |
| Do two slices give the same image as the whole frame? | Yes, byte-identical, for every split, output mode and run |
| Best fixed split with Wi-Fi off? | 50/50 by rows, a flat optimum; 40/60 costs ~3 ms |
| Does input in PSRAM vs. internal RAM matter? | No: under 1% |
| Thermal throttling? | No: 28-37 °C under sustained load, identical timings; the S3's clock only changes with power management, which is off |

## Rejected: blurring before encoding (2026-11-01)
Idea: a Gaussian blur before the JPEG encode removes fine detail, so frames get smaller and decode faster. Tested on the 16 Q90 frames as the source, re-encoded with Pillow (indicative for Quick Sync, not exact), scored against the source:

| Q60 average, all games | Size | PSNR | SSIM |
|---|---|---|---|
| No blur | 43.0 KB | 36.6 dB | 0.961 |
| Blur σ 0.75 + Q60 | 35.0 KB | 33.2 dB | 0.931 |
| No blur, lower Q (41-55) to the same size | 35.0 KB | **35.5 dB** | **0.949** |
| Blur σ 1.0 + Q60 | 31.1 KB | 31.4 dB | 0.898 |
| No blur, lower Q (32-48) to the same size | 31.0 KB | **34.8 dB** | **0.940** |

Blur does shrink frames (σ 1.0: -25% on average, -28% on Tekken and CoD), but **lowering the quality shrinks them just as much and looks better**: side by side, blur smears HUD text, kill-feed names and faces, while the same-size lower-quality frame keeps them readable. Decode time follows size, so speed is the same either way. JPEG's quantiser already drops high frequencies selectively; a blur drops them everywhere, including edges and text. **Decision: no blur stage; frame size is controlled through quality (rate control) only.**

**Bilateral filter (edge-preserving smoothing), same test, after the downscale** (OpenCV `bilateralFilter`; our frames are captured post-downscale, so "before" couldn't be tested):

| Q60 average, all games | Size | SSIM | Same size, no filter, lower Q |
|---|---|---|---|
| Light (d 5, σcolour 20) | 39.7 KB (-8%) | 0.953 | 0.958 |
| Medium (d 7, σcolour 35) | 36.6 KB (-15%) | 0.932 | 0.952 |
| Strong (d 9, σcolour 50) | 33.8 KB (-21%) | 0.903 | 0.944 |

Unlike blur, bilateral keeps high-contrast HUD text sharp. But it smooths low-contrast coloured text (CoD's blue kill-feed names) into an unreadable smudge, makes crowds and textures look painted, and saves least where it's needed most (Tekken: -15% at strong). At best it ties with lowering the quality, which needs no extra GPU stage. **Not adopted either.**
