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
