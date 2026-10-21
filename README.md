# BitStream-S3

Stream a Windows PC's screen over Wi-Fi to an ESP32-S3 driving its own display: a cheap, DIY wireless screen.

> **Status: revived, host side working, ESP32 firmware not started.**
> Everything on the PC side runs end to end today. The ESP32-S3 is currently stood in for by a Python receiver, and bad networks are stood in for by a simulator. See [What's measured vs. assumed](#whats-measured-vs-assumed).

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
The original design sent **uncompressed RGB565 pixels** from the PC straight to the ESP32-S3, so the ESP would have nothing to decode. That ran into simple arithmetic: even a small 400x240 image at 30 FPS is ~46 Mbps of raw pixels, while the ESP32-S3's 2.4 GHz Wi-Fi realistically carries a fraction of that. Dirty-rectangle and block-quantisation schemes were explored to shrink the data (the `shared/` block-quant headers and `docs/` plans are from that phase), but the complexity grew faster than the savings. The project was marked **abandoned**.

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
| `shared/include/*` (others) | Earlier experiments: pixel formats, block quantisation, a CPU JPEG wrapper (libjpeg-turbo) |
| `tests/ports.py` | Python receiver that stands in for the ESP32-S3: reassembly, FEC repair, decode, display, stats |
| `tests/netsim.py` | Bad-network simulator (UDP relay): bandwidth limit, router buffer, random loss, delay |
| `firmware/` | ESP32-S3 firmware (**empty, not started**) |
| `docs/` | Planning notes from the first (raw-pixel) phase and display research |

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
| [libjpeg-turbo](https://libjpeg-turbo.org/) (TurboJPEG, static) | CPU JPEG path from earlier iterations (`shared/include/jpeg.hpp`), still linked |
| [stb](https://github.com/nothings/stb) (`stb_image_resize2`, `stb_image_write`) | CPU resize / image dumps from earlier iterations |
| WinMM (`timeBeginPeriod`), Winsock2 | 1 ms timer resolution for frame pacing; sockets |

**Test tools (Python, `tests/requirements.txt`)**

| Library | Used for |
|---|---|
| pygame | Receiver window |
| simplejpeg | Fast JPEG decode (libjpeg-turbo), ~2x faster than Pillow's decode path here |
| numpy, Pillow | Image buffers / utilities |

---

## Building and running

**Requirements:** Windows 10/11, Visual Studio 2022+ (MSVC, C++23), CMake 3.20+, Ninja, and an Intel GPU (oneVPL) or an NVIDIA GPU with the CUDA toolkit. Asio, libjpeg-turbo and stb are currently expected under the hard-coded `LIBS_DIR` (`D:/Working/C++/Libraries`) in `host/CMakeLists.txt`; adjust it for your machine.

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

All numbers below come from **one PC (Intel iGPU, 1366x768 single monitor) streaming to itself over loopback**. "Link" conditions are simulated with `netsim.py`. Unless noted, the content is a synthetic 60 FPS animation of moving coloured shapes: busy, hard-edged content, a near-worst case for JPEG.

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

For busy content, lowering quality saves less than you'd expect, so on gameplay **FPS ends up being the main lever** at a fixed bitrate.

### Forward error correction (15 Mbps link, 1% random packet loss, 30 FPS cap)

| | Frames arriving whole | Lost frames |
|---|---|---|
| No FEC (12 Mbps) | ~20 fps | **~33%** |
| FEC, 1 parity per 8 chunks (13.5 Mbps) | **~30 fps** | **~2%** |

Without FEC, one lost packet anywhere in a ~40-chunk frame throws away the whole frame. With parity, a frame is only lost if two chunks go missing in the same group of 8.

### Real content check: YouTube gameplay through netsim (12 Mbps, 1% loss, before FEC)
Rate control held ~12 Mbps at Q32-35 and ~45 KB/frame at 30 FPS, with ~30% of frames lost to random loss. This is the case FEC was built for.

---

## What's measured vs. assumed

**Measured (on the PC):**
- Host pipeline timings, frame sizes, bitrates
- Effects of duplicate skipping, pacing, rate control and FEC, through the simulator
- Python receiver decode cost (Pillow ~9 ms vs. simplejpeg ~4 ms per frame, including handing the image to pygame)

**Simulated (not real hardware):**
- **The network.** `netsim.py` models a bandwidth limit, a tail-drop buffer, independent random loss and a fixed delay. Real Wi-Fi also has bursty loss, jitter, MAC-layer retries and occasional reordering, none of which are modelled.
- **The ESP32-S3.** `tests/ports.py` on a PC stands in for it. It has far more CPU, memory and buffering than the ESP.

**Assumed / estimated (not verified):**
- **ESP32-S3 throughput of ~12-15 Mbps of sustained UDP video.** Derived from Espressif's quoted ~30 Mbps best-case UDP figure, minus real-world effects (20 MHz channels, CPU busy decoding). This is why the default target is 13.5 Mbps.
- **ESP32-S3 JPEG decode speed at 800x480.** Unmeasured. A rough guess is 15-30 FPS per core with Espressif's optimised decoder. Probably the real bottleneck, more than Wi-Fi.
- **PSRAM bandwidth:** an RGB panel's refresh competes with decoding for PSRAM bandwidth. The impact is unknown.
- **ESP-IDF networking defaults:** the lwIP UDP receive mailbox is believed to default to only ~6 packets. Needs checking in sdkconfig.

**Known gaps / limitations:**
- `total_chunks` is 8-bit, so a single frame can't exceed 255 chunks (~300 KB). Not an issue at 800x480 today.
- Over Tailscale the connection fell back to a DERP relay (traffic routed through Tailscale's servers, ~130 ms round trip), which is unusable for streaming. Only direct or LAN connections are realistic.

---

## What needs testing next

1. **ESP32-S3 JPEG decode benchmark:** decode real saved host frames (desktop and gameplay) with `esp_new_jpeg` on one core and on both cores (top/bottom halves). This decides the realistic FPS target.
2. **Real Wi-Fi throughput and loss to the ESP32-S3** at 20 MHz and 40 MHz, with power save off (`WIFI_PS_NONE`).
3. **ESP firmware receiver:** reassembly plus the XOR repair from `protocol.hpp` (~20 lines of C), larger lwIP / Wi-Fi receive buffers (~1-2 frames), receive task pinned to its own core.
4. **Real LAN tests PC → PC** with `ports.py`, to compare real Wi-Fi loss against the simulator.
5. **Real games** instead of video and synthetic content.

---

## Roadmap

- **ESP32-S3 firmware:** receive, repair, decode, display. Possibly split each frame into top/bottom halves so both cores decode in parallel (`ESP1_VID_PORT_CORE0/1` are reserved for this).
- **Client capability handshake:** each device tells the host its limits (max FPS, bitrate, layout), so one host can serve different boards.
- **ESP32-P4 as the "better" client:** hardware JPEG decoder and MIPI-DSI display, so 60 FPS becomes realistic. Its Wi-Fi (via an ESP32-C6 companion) is not much faster than the S3's, so the bitrate budget stays similar.
- **Input and audio nodes:** controller input back to the host and an audio stream (ports already reserved in `protocol.hpp`).
