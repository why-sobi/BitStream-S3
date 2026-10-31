# BitStream-S3

Stream a Windows PC's screen over Wi-Fi to an ESP32-S3 driving its own display: a cheap, DIY wireless screen.

> **Status: revived, host side working, ESP32 firmware started (decode benchmark on real hardware; receiver not written yet).**
> Everything on the PC side runs end to end today. For streaming, the ESP32-S3 is still stood in for by a Python receiver, and bad networks by a simulator. JPEG decoding has been measured on a real ESP32-S3. See [What's measured vs. assumed](#whats-measured-vs-assumed).

---

## Why this exists

A small ESP32-S3 board plus an LCD costs a fraction of a real monitor or a streaming stick. The goal is to make that combination act as a **wireless display for a PC**: whatever is on the PC's screen shows up on the little screen, over normal home Wi-Fi.

**Who it's for:** hobbyists and makers who want a screen somewhere a cable can't reach, built from parts they can buy cheaply and understand fully.

**Use cases:**
- A second "glance" screen: stats, a dashboard, chat, music, a monitoring page
- Streaming a game or video to a small screen elsewhere in the house
- A base for a DIY handheld-style terminal (the long-term plan pairs it with a controller and an audio node)

It's also a learning project: getting live video through a microcontroller with no video hardware means working through compression, networking and timing yourself.

---

## History: why it was abandoned, and why it's back

### The first attempt (September 2026): raw pixels
The original design sent **uncompressed RGB565 pixels** from the PC straight to the ESP32-S3, so the ESP would have nothing to decode. That ran into simple arithmetic: even a small 400x240 image at 30 FPS is ~46 Mbps of raw pixels, while the ESP32-S3's 2.4 GHz Wi-Fi realistically carries a fraction of that. Dirty-rectangle and block-quantisation schemes were explored to shrink the data (that code and its plans were removed in the 2026-10-31 cleanup; they're in git history), but the complexity grew faster than the savings. The project was marked **abandoned**.

### The revival (October 2026): compress on the PC, decode on the ESP
The key change was **compressing every frame as a JPEG (MJPEG)**. JPEG cuts the data 10-20x, and the ESP32-S3 can decode JPEG in software (it has SIMD instructions that Espressif's decoder uses). The PC has far more power to spare, so it does the heavy lifting: capture, scaling and JPEG encoding all run on the **GPU**, through hardware encoders (Intel Quick Sync via oneVPL, or NVIDIA nvJPEG).

The encoder moved from `jpge` (CPU) to libjpeg-turbo (CPU, SIMD) to the GPU pipeline that lives in [Vkit](https://github.com/why-sobi/Vkit). On top of that the network side gained duplicate-frame skipping, packet pacing, rate control and forward error correction. Together these make the stream survive Wi-Fi-like conditions in simulation.

---

## How it works

```
  Windows PC (host)                                                    ESP32-S3 (client)
 ┌───────────────────────────────────────────────────────────┐        ┌────────────────────┐
 │ DXGI capture ─► GPU scale ─► GPU JPEG ─► chunk + parity ─► │  UDP   │ reassemble/repair  │
 │ (Vkit canvas)  (to NV12)   (Vkit enc.)   paced send       │ ─────► │ JPEG decode ─► LCD │
 │      ▲ skip if unchanged      ▲ quality set per frame     │ Wi-Fi  │                    │
 └───────────────────────────────────────────────────────────┘        └────────────────────┘
```

1. **Capture:** DXGI Desktop Duplication grabs the screen straight into GPU memory.
2. **Scale:** a D3D11 shader scales it to the panel size (default 800x480) and converts it to NV12 (YUV 4:2:0), which halves the colour data before encoding.
3. **Duplicate-frame skip:** if the screen didn't change, nothing is encoded or sent. The last frame is re-sent every 500 ms so a lost frame can't get stuck on screen.
4. **Encode:** hardware JPEG encode straight from GPU memory. Only the finished JPEG is copied to RAM.
5. **Rate control:** keeps the stream under a target bitrate (default 13.5 Mbps). Each frame's JPEG quality goes up or down to fit a per-frame budget. If frames are still too big at the quality floor, frames are held back, so FPS drops instead of the network overflowing.
6. **Packetise + FEC:** the JPEG is cut into 1200-byte UDP chunks. After every 8 chunks an extra **XOR parity** packet is sent, so the receiver can rebuild any one lost chunk in each group (details in `shared/include/protocol.hpp`).
7. **Pacing:** a frame's packets are spread over half the frame interval instead of sent in one burst, so router and Wi-Fi buffers don't overflow.
8. **Receive** (Python stand-in today, ESP32-S3 later): reassemble chunks, repair losses from parity, decode, display.

### Wire protocol (`shared/include/protocol.hpp`)
Every packet starts with an 8-byte header: `magic (0xB3) | msg_type | sequence_id | chunk_index | total_chunks | payload_len`. Video chunks are `MSG_VIDEO`, parity packets are `MSG_VIDEO_FEC`. The FEC format is documented in full in that header, since the firmware will implement the same receiver logic.

---

## Repository layout

| Path | What it is |
|---|---|
| `host/` | The Windows streaming host (C++23) |
| `host/src/main.cpp` | CLI, frame-rate pacing loop, once-per-second stats |
| `host/src/host.cpp` | Pipeline: capture, encode, rate control, FEC, packet pacing |
| `host/src/network.cpp`, `include/network.hpp` | Minimal UDP engine on Asio |
| `host/external/Vkit/` | Git submodule ([why-sobi/Vkit](https://github.com/why-sobi/Vkit)): GPU capture (`canvas`), scaling (`scaler`) and JPEG encoding (`encoder`) |
| `shared/include/protocol.hpp` | Packet header, message types, ports, FEC format: shared by host and firmware |
| `tests/ports.py` | Python receiver that stands in for the ESP32-S3: reassembly, FEC repair, decode, display, stats |
| `tests/netsim.py` | Bad-network simulator (UDP relay): bandwidth limit, router buffer, random loss, delay |
| `firmware/` | ESP32-S3 firmware (ESP-IDF, C++). Today: the JPEG decode benchmark (`components/decode_bench`). How to build, flash and extend it: [`firmware/DEVELOPMENT.md`](firmware/DEVELOPMENT.md) |
| `docs/restart_markers.md` | Proposal (not applied): JPEG restart markers so the ESP can split one frame across both cores |
| `docs/esp32s3_decode_tuning.md` | How two-core decoding got past 30 fps: cache contention, decoder in IRAM, cache sizes |
| `docs/screen.md` | Display research: 5"+ 800x480 panel options and their interfaces |

---

## External libraries and APIs

**Host (C++)**

| Library / API | Used for |
|---|---|
| [Vkit](https://github.com/why-sobi/Vkit) (own) | GPU capture / scale / encode building blocks |
| DXGI Desktop Duplication, Direct3D 11 | Screen capture and GPU scaling (inside Vkit) |
| [Intel oneVPL](https://github.com/intel/libvpl) (`libvpl`) | Hardware JPEG encoding on Intel GPUs (default backend when no CUDA toolkit is found) |
| NVIDIA nvJPEG + CUDA | Alternative hardware JPEG backend, picked automatically when the CUDA toolkit is installed |
| [Asio](https://think-async.com/Asio/) (standalone) | UDP sockets |
| WinMM (`timeBeginPeriod`), Winsock2 | 1 ms timer resolution for frame pacing; sockets |

**Test tools (Python, `tests/requirements.txt`)**

| Library | Used for |
|---|---|
| pygame | Receiver window |
| simplejpeg | Fast JPEG decode (libjpeg-turbo), ~2x faster than Pillow's decode path here |
| numpy, Pillow | Image buffers / utilities |

**Firmware (ESP32-S3, C++)**

| Library / API | Used for |
|---|---|
| [ESP-IDF](https://github.com/espressif/esp-idf) v6.0.1 | Espressif's framework: FreeRTOS, drivers, PSRAM, flash partitions, Wi-Fi later |
| [`esp_new_jpeg`](https://components.espressif.com/components/espressif/esp_new_jpeg) 1.0.2 (component registry) | Software JPEG decoder, SIMD-optimised for the S3 (precompiled) |
| libjpeg-turbo's `jpegtran` (PC only) | Adds restart markers to the benchmark's test frames, losslessly, before flashing (`firmware/tools/pack_frames.py`) |

---

## Building and running

**Requirements:** Windows 10/11, Visual Studio 2022+ (MSVC, C++23), CMake 3.20+, Ninja, and an Intel GPU (oneVPL) or an NVIDIA GPU with the CUDA toolkit. Asio (standalone) is expected under the hard-coded `LIBS_DIR` (`D:/Working/C++/Libraries`) in `host/CMakeLists.txt`; adjust it for your machine. Build from a Visual Studio developer shell (or run `vcvars64.bat` first) so MSVC finds its headers.

```sh
git clone --recursive https://github.com/why-sobi/BitStream-S3
cmake -S . -B build -G Ninja
cmake --build build --target BitStreamer-S3-Host
pip install -r tests/requirements.txt
```

**Normal run** (receiver and host on the same PC):
```sh
python tests/ports.py                      # listens on :8080
build/host/BitStreamer-S3-Host.exe -f 30   # sends to 127.0.0.1:8080
```

**Simulating a bad network** (`netsim.py` acts as the router in between):
```sh
python tests/netsim.py --rate 15 --queue 64 --loss 1   # :8080 -> :8081
python tests/ports.py --port 8081
build/host/BitStreamer-S3-Host.exe -f 30
```

**Saving received frames** (e.g. as test input for the ESP decode benchmark): `python tests/ports.py --save DIR [--save-every SEC]` writes every cleanly decoded frame to `DIR` byte-for-byte.

**Firmware:** ESP-IDF project in `firmware/`. Setup, build, flash and the decode benchmark are covered step by step in [`firmware/DEVELOPMENT.md`](firmware/DEVELOPMENT.md).

**Host options**

| Option | Default | Meaning |
|---|---|---|
| `-i, --ip` | `127.0.0.1` | Receiver address |
| `-w, --width` / `-h, --height` | `800` / `480` | Output resolution |
| `-f, --fps` | `60` | FPS cap |
| `-b, --bitrate` | `13.5` | Target Mbps including FEC; `0` = fixed quality |
| `-max-q, --max-quality` | `70` | Quality ceiling (the fixed quality when `-b 0`) |
| `-min-q, --min-quality` | `30` | Quality floor; below it FPS drops instead |
| `--no-pace` | | Send each frame as one burst (for comparison) |
| `--no-fec` | | Don't send parity packets (for comparison) |

The host prints one line per second: FPS, Mbps, KB/frame, quality range, new vs. re-sent frames, throttling, and average/max time for capture, encode and send.

---

## Benchmarks

Unless a section says otherwise, numbers come from **one PC (Intel iGPU, 1366x768 single monitor) streaming to itself over loopback**. "Link" conditions are simulated with `netsim.py`. The last section, [ESP32-S3 JPEG decode](#esp32-s3-jpeg-decode-real-hardware), is measured on the real board. Unless noted, the content is a synthetic 60 FPS animation of moving coloured shapes: busy, hard-edged content, a near-worst case for JPEG.

### Host pipeline cost (per frame, 800x480)

| Stage | Typical time |
|---|---|
| Capture + GPU scale | 0.3-1.3 ms |
| GPU JPEG encode (Intel oneVPL) | ~3 ms |
| Send | ~9 ms at 60 FPS / ~17 ms at 30 FPS (intentional: pacing spreads packets over half the frame interval) |

### Duplicate-frame skip (mostly static desktop, 60 FPS cap)

| | Bitrate |
|---|---|
| Before (every frame re-encoded and re-sent) | ~32 Mbps |
| After (only changed frames sent) | ~3.5 Mbps |

### Packet pacing (30 Mbps link with a small 32 KB buffer, ~25 Mbps stream)

| | Packets dropped | Frames that arrive whole |
|---|---|---|
| Burst (`--no-pace`) | ~33% | **0 fps** |
| Paced | ~0.3% | **55-58 fps** |

### Rate control (15 Mbps link, 64 KB buffer, 60 FPS cap)

| | Sent | Dropped at link | Frames that arrive whole |
|---|---|---|---|
| Fixed Q70 (`-b 0`) | 32 Mbps | ~50% | **0 fps** |
| Rate control, 12 Mbps | 12 Mbps | ~0% | **~35 fps** (quality floor reached, FPS reduced instead) |

### JPEG quality vs. frame size (this busy synthetic content, 800x480)

| Quality | KB / frame |
|---|---|
| Q70 | ~71 |
| Q50 | ~52 |
| Q30 | ~39 |

For busy content, lowering quality saves less than you'd expect: dropping from Q70 to Q30 only shrinks frames by ~45%. See the gameplay sweep below for real content.

### Forward error correction (15 Mbps link, 1% random packet loss, 30 FPS cap)

| | Frames arriving whole | Lost frames |
|---|---|---|
| No FEC (12 Mbps) | ~20 fps | **~33%** |
| FEC, 1 parity per 8 chunks (13.5 Mbps) | **~30 fps** | **~2%** |

Without FEC, one lost packet anywhere in a ~40-chunk frame throws away the whole frame. With parity, a frame is only lost if two chunks go missing in the same group of 8.

### Gameplay video: JPEG quality vs. bitrate at 30 FPS
Measured 2026-10-30. Gameplay videos played fullscreen on YouTube, with the host capturing the desktop as it would capture a game. This measures **how much picture quality a given bitrate buys** on gameplay-like content. It is not a test of streaming a running game, which also loads the GPU with rendering.

**Setup**
- Content: 1366x768 desktop, scaled to 800x480, encoded on the Intel iGPU (oneVPL).
- Host flags: `-f 30 -max-q 95 -min-q 30 -b <target>`. The Q95 ceiling means the bitrate, not the default Q70 ceiling, decides quality.
- Link: `netsim.py --rate 25 --queue 64 --loss 1`, a 25 Mbps link with a 64 KB buffer and 1% random loss, so FEC is exercised but the link itself never limits.
- Timing: each run is 20 s, measured after a 6 s settle, with a fresh host and receiver per run.
- Consistency: each run is re-seeked to the same point in the video, so every bitrate sees the same footage.
- Validity: each run was checked to be fullscreen and in motion. 99-100% of capture steps saw a new frame, and all 16 runs passed.

Clips:
- Tekken 8 [dNXX6uEE-Io](https://youtu.be/dNXX6uEE-Io?t=60) from 1:00
- CoD Black Ops 6 [J0QzgzuBfDg](https://youtu.be/J0QzgzuBfDg?t=60) from 1:00
- Dark Souls 3 [SyFNPZN82kg](https://youtu.be/SyFNPZN82kg?t=30) from 0:30
- Elden Ring [BfuoqS6WBAE](https://youtu.be/BfuoqS6WBAE?t=60) from 1:00

**JPEG quality reached: average (min-max over the run), and average frame size**

| Game | 13.5 Mbps | 16 Mbps | 18 Mbps | 20 Mbps |
|---|---|---|---|---|
| Tekken 8 | Q38 (33-52), 50 KB | Q49 (45-56), 60 KB | Q59 (56-66), 68 KB | Q66 (63-72), 75 KB |
| CoD Black Ops 6 | Q64 (37-81), 50 KB | Q73 (50-86), 59 KB | Q78 (59-89), 68 KB | Q82 (65-91), 75 KB |
| Dark Souls 3 | Q83 (67-95), 46 KB | Q87 (76-95), 54 KB | Q90 (80-95), 61 KB | Q91 (83-95), 67 KB |
| Elden Ring | Q68 (60-74), 51 KB | Q76 (70-81), 60 KB | Q80 (76-85), 68 KB | Q83 (80-88), 75 KB |

**Bitrate actually sent (incl. FEC) and frames arriving whole at the receiver: average fps (slowest-fastest second, standard deviation)**

| Game | 13.5 Mbps | 16 Mbps | 18 Mbps | 20 Mbps |
|---|---|---|---|---|
| Tekken 8 | 12.0 Mbps, 28.5 fps (24.7-30, σ 1.4) | 14.7 Mbps, 29.1 fps (27-30, σ 1.0) | 16.4 Mbps, 29.0 fps (23.8-30, σ 1.5) | 18.1 Mbps, 28.3 fps (24-30, σ 1.5) |
| CoD Black Ops 6 | 12.2 Mbps, 29.2 fps (27.9-30, σ 0.8) | 14.5 Mbps, 29.4 fps (28-30, σ 0.6) | 16.5 Mbps, 29.1 fps (26-30.8, σ 1.0) | 18.4 Mbps, 29.3 fps (27.8-30, σ 0.7) |
| Dark Souls 3 | 10.3 Mbps, 27.1 fps (13-30, σ 4.2) | 13.1 Mbps, 29.0 fps (26.9-30, σ 0.9) | 14.8 Mbps, 29.1 fps (27-30, σ 0.9) | 16.2 Mbps, 28.9 fps (26.9-30.9, σ 1.0) |
| Elden Ring | 12.3 Mbps, 29.5 fps (27-30, σ 0.7) | 14.6 Mbps, 29.4 fps (26.8-30, σ 0.8) | 16.6 Mbps, 29.2 fps (27.6-30, σ 0.6) | 18.4 Mbps, 29.3 fps (27.9-30, σ 0.7) |

Most runs stay within ±1 fps of the average (σ 0.6-1.5); per-second counts can read slightly above 30. Dips come from the host loop or packet loss, never the receiver. Dark Souls 3 at 13.5 Mbps fell to 13 fps and 19 fps for one second each. The causes were a 130 ms encode and a 110 ms send stall, possibly the browser's video decode competing for the iGPU (unconfirmed). Tekken's slowest seconds (24-26 fps) mix 2-4 frames lost to packet loss with seconds where the host sent only ~28 fps.

**Across all 16 runs**

| Measure | Range |
|---|---|
| Frames held back by rate control | ~0 |
| Packets dropped by netsim | 0.9-1.1% (the configured 1% loss; no buffer overflow) |
| Chunks repaired by FEC | 9-17 /s |
| Frames still lost | 0.25-1.05 /s (0.9-3.6% of frames) |
| Capture + scale | 1.5-2.8 ms avg |
| GPU JPEG encode | 3.3-5.3 ms avg |
| Send | ~17 ms (by design: pacing spreads a frame over half the 33 ms interval) |
| Receiver (`ports.py`) | rendered every frame it received (at most 0.14 fps behind) |

**What the numbers say**
- **Content decides quality more than bitrate does.** At the same 13.5 Mbps, Tekken reached Q38 and Dark Souls 3 reached Q83. Tekken's busy arena, crowd and HUD are the hardest content to compress; the dark, foggy Dark Souls scene is the easiest.
- **Every +2 Mbps adds ~8 KB per frame, but quality gains shrink as quality rises.** From 13.5 to 20 Mbps: Tekken +28 Q, CoD +18, Elden Ring +15, Dark Souls 3 +8.
- **Dark Souls 3 hits the Q95 ceiling.** It leaves budget unused at 18-20 Mbps, sending only 14.8 and 16.2 Mbps.
- **At a 60 FPS cap it's a different story.** In an earlier fullscreen Tekken 8 run (60 cap, default `-b 13.5`), quality sat on the Q30 floor and only ~39 fps fit. On gameplay, 13.5 Mbps cannot carry 60 FPS.
- **Moving the ceiling from the default Q70 to Q95 is free.** In easy scenes the quality simply goes up, and rate control still lowers it in hard ones. The cost: a still screen's 500 ms refresh frame at Q85-95 can be 130-200 KB, sent as a burst over ~17 ms. In one run with a paused video, that overflowed netsim's 64 KB buffer and dropped up to 44% of packets.

### ESP32-S3 JPEG decode (real hardware)
Measured 2026-10-31 with `firmware/components/decode_bench` ([how to run it](firmware/DEVELOPMENT.md#9-jpeg-decode-benchmark-componentsdecode_bench)). This is the receiver's real bottleneck: how fast the S3 can turn the host's JPEGs into pixels.

**Setup**
- Board: ESP32-S3 N16R8 (chip rev v0.2), both cores at 240 MHz, 8 MB octal PSRAM at 80 MHz. ESP-IDF 6.0.1, `-O2`.
- Decoder: [`esp_new_jpeg`](https://components.espressif.com/components/espressif/esp_new_jpeg) 1.0.2, 800x480 to RGB565 (what the panel takes). Timing covers header parse + decode, the median of 3 runs.
- Frames: 48 real host frames, captured byte-for-byte off the wire (`tests/ports.py --save`) with the host at fixed quality. 4 gameplay clips (same as above) x Q60 / Q75 / Q90 x 4 frames, 13-134 KB.
- Output to a framebuffer in PSRAM (768 KB can't fit in internal RAM). Wi-Fi off: this is the clean baseline, before any network load.
- Two cores: each frame (with [restart markers](docs/restart_markers.md) added losslessly) is cut at every 16-px block row into two standalone JPEGs. Core 0 decodes the top, core 1 the bottom, started together (median 3 µs apart).

**Decode speed** (averages per quality)

| Quality | Avg frame | 1 core | 2 cores, 50/50 split | Speed-up |
|---|---|---|---|---|
| Q60 | 42 KB | 59.0 ms, **17.0 fps** | 37.6 ms, **26.6 fps** | 1.57x |
| Q75 | 55 KB | 64.4 ms, **15.5 fps** | 41.2 ms, **24.3 fps** | 1.57x |
| Q90 | 90 KB | 79.1 ms, **12.6 fps** | 51.0 ms, **19.6 fps** | 1.55x |

Single core matches Espressif's published figure (16.9 fps at 800x480 4:2:0 Q60). Core 0 and core 1 are equally fast.

**Where to split** (2 cores, average time in ms per split, top/bottom rows)

| Quality | 160/320 | 192/288 (40/60) | 224/256 | **240/240** | 256/224 | 288/192 | 320/160 |
|---|---|---|---|---|---|---|---|
| Q60 | 43.7 | 40.5 | 37.8 | **37.6** | 38.5 | 41.3 | 44.3 |
| Q75 | 47.7 | 44.3 | 41.4 | **41.2** | 42.1 | 45.1 | 48.4 |
| Q90 | 58.9 | 54.6 | 51.2 | **51.0** | 52.1 | 55.8 | 59.6 |

With Wi-Fi off, the best split is 50/50 by rows, a flat optimum: 40/60 costs ~3 ms. Individual frames' best split moves with content (sky vs. ground), but averaged out, equal rows win. Whether a split favouring core 1 pays off once core 0 also runs Wi-Fi is the next thing to measure.

**Decode time vs. frame size** (least-squares fit over all 48 frames, max error ~3 ms)

| | Fixed cost | Per KB of JPEG | Smallest frame measured (13 KB) |
|---|---|---|---|
| 1 core | 40.4 ms | 0.44 ms | 44.4 ms (22.5 fps) |
| 2 cores, 50/50 | 24.8 ms | 0.30 ms | 28.7 ms (34.9 fps) |

Most of the time is a fixed per-pixel cost (IDCT, colour conversion, writing 768 KB of RGB565), not the compressed data. **Lowering quality helps, but only so much:** on two cores, 30 fps needs frames of **~29 KB or less**, and even a 0 KB frame would cap at ~40 fps. The easy Dark Souls frames (13-24 KB) reached 32-35 fps; busy Tekken frames at Q60 (~63 KB) only ~23 fps.

**Other findings**

| Question | Result |
|---|---|
| Do restart markers slow decoding? | No: +0.03-0.07% decode time, +0.14% bytes |
| Do two slices decode to the same image as the whole frame? | Yes: all 1,392 splits byte-identical (no seam, unlike Pillow's decoder, which differs in the 2 rows at the cut) |
| Why 1.57x and not 2x? | Each core decodes ~22% slower while the other one is decoding: they share the S3's external-memory cache and PSRAM |
| Is it the JPEG input living in PSRAM? | No: input in internal RAM instead changed times by under 1%. The remaining suspect is the 768 KB of output written to PSRAM, not yet tested |
| Thermal throttling? | No: the chip went from 27.8 to 36.8 °C over ~12 minutes of two-core load, with identical timings across runs. The S3 has no thermal throttling; its clock only changes with power management (`CONFIG_PM_ENABLE`), which is off |

**Tuning: past 30 fps.** The ~22% cross-core slowdown turned out to be mostly the two cores fighting over the shared caches: the decoder's ~75 KB of C code was running from flash through a 16 KB instruction cache. Two changes fixed most of it ([full write-up](docs/esp32s3_decode_tuning.md)):

| 2 cores, 50/50 | Out of the box | + decoder code in IRAM | + max caches (I 32 KB, D 64 KB / 64 B lines) |
|---|---|---|---|
| Q60 | 37.6 ms, 26.6 fps | 35.2 ms, 28.4 fps | **32.6 ms, 30.7 fps** |
| Q75 | 41.1 ms, 24.3 fps | 38.1 ms, 26.2 fps | **35.5 ms, 28.2 fps** |
| Q90 | 50.9 ms, 19.6 fps | 45.7 ms, 21.9 fps | **43.1 ms, 23.2 fps** |
| Speed-up over 1 core (Q60) | 1.57x | 1.67x | **1.76x** |
| Cross-core slowdown (Q60) | 22% | 15% | **8%** |
| Free internal RAM | 374 KB | 310 KB | 264 KB |

**What it means:** with the tuning, **30 fps at 800x480 is reachable on the S3 for Q60-class frames (~42 KB on average), with Wi-Fi off**. Q75 lands at ~28 fps, Q90 at ~23 fps. Two things are still unknown: how much Wi-Fi reception on core 0 takes away, and whether the 110 KB of internal RAM the tuning costs leaves enough for Wi-Fi and lwIP. Rate control can cap frame size if needed. The ESP32-P4's hardware JPEG decoder remains the way to go well beyond this.

---

## What's measured vs. assumed

**Measured (on the PC):**
- Host pipeline timings, frame sizes, bitrates
- Effects of duplicate skipping, pacing, rate control and FEC, through the simulator
- Python receiver decode cost (Pillow ~9 ms vs. simplejpeg ~4 ms per frame, including handing the image to pygame)

**Measured (on the ESP32-S3):**
- JPEG decode speed at 800x480 on one and two cores, the best core split, the cost of restart markers, and decode time vs. frame size ([ESP32-S3 JPEG decode](#esp32-s3-jpeg-decode-real-hardware)). With Wi-Fi off.

**Simulated (not real hardware):**
- **The network.** `netsim.py` models a bandwidth limit, a tail-drop buffer, independent random loss and a fixed delay. Real Wi-Fi also has bursty loss, jitter, MAC-layer retries and occasional reordering, none of which are modelled.
- **The ESP32-S3 as a network receiver.** `tests/ports.py` on a PC stands in for it. It has far more CPU, memory and buffering than the ESP.

**Assumed / estimated (not verified):**
- **ESP32-S3 throughput for sustained UDP video.** Espressif's published iperf UDP RX figure is ~87 Mbps, but that is a shielded-box lab number with the CPU otherwise idle. A real 2.4 GHz home network is commonly closer to ~20 Mbps. The default target of 13.5 Mbps leaves headroom for that and for the CPU time decoding needs. Unmeasured on this hardware.
- **Decode speed with Wi-Fi running.** Decode was measured with Wi-Fi off. Receiving ~13 Mbps will take CPU time from core 0 (Wi-Fi and lwIP tasks), so real numbers will be lower.
- **Internal RAM budget.** The decode tuning (decoder in IRAM, bigger caches) leaves 264 KB of internal RAM free. Whether that's enough for Wi-Fi, lwIP and receive buffers is unchecked.
- **PSRAM bandwidth:** an RGB panel's refresh competes with decoding for PSRAM bandwidth. The impact is unknown.
- **ESP-IDF networking defaults:** the lwIP UDP receive mailbox is believed to default to only ~6 packets. Needs checking in sdkconfig.

**Known gaps / limitations:**
- `total_chunks` is 8-bit, so a single frame can't exceed 255 chunks (~300 KB). Not an issue at 800x480 today.
- Over Tailscale the connection fell back to a DERP relay (traffic routed through Tailscale's servers, ~130 ms round trip), which is unusable for streaming. Only direct or LAN connections are realistic.

---

## What needs testing next

1. **The last ~8% two-core slowdown:** decode into internal RAM in strips (block mode) and DMA them into the PSRAM framebuffer, to test whether the CPU's PSRAM writes cause it ([tuning notes](docs/esp32s3_decode_tuning.md)).
2. **Real Wi-Fi throughput and loss to the ESP32-S3** at 20 MHz and 40 MHz, with power save off (`WIFI_PS_NONE`).
3. **ESP firmware receiver:** reassembly plus the XOR repair from `protocol.hpp` (~20 lines of C), larger lwIP / Wi-Fi receive buffers (~1-2 frames), receive task pinned to its own core.
4. **Decode under network load:** re-run the core-split sweep while core 0 receives the stream, to find the split that balances Wi-Fi + decoding.
5. **Real LAN tests PC → PC** with `ports.py`, to compare real Wi-Fi loss against the simulator.
6. **Real games** instead of video and synthetic content.

---

## Roadmap

- **ESP32-S3 firmware:** receive, repair, decode, display. Split each frame across both cores (measured: 1.57x faster than one core), most likely via restart markers from the host encoder ([proposal](docs/restart_markers.md)).
- **Client capability handshake:** each device tells the host its limits (max FPS, bitrate, layout), so one host can serve different boards.
- **ESP32-P4 as the "better" client:** hardware JPEG decoder and MIPI-DSI display, so 60 FPS becomes realistic. Its Wi-Fi (via an ESP32-C6 companion) is not much faster than the S3's, so the bitrate budget stays similar.
- **Input and audio nodes:** controller input back to the host and an audio stream (ports already reserved in `protocol.hpp`).
