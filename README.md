# BitStream-S3

Stream a Windows PC's screen over Wi-Fi to an ESP32-S3 driving its own display: a cheap, DIY wireless screen.

> **Status:** the PC side runs end to end; the ESP32-S3 firmware is at the benchmark stage: decode measured and tuned, and the full receive + repair + decode path running over real Wi-Fi, fed by the live host streaming gameplay (no display yet). Details: [status and roadmap](docs/status.md).

## Why
A small ESP32-S3 board plus an LCD costs a fraction of a monitor or a streaming stick. The goal is to make it a **wireless display for a PC**: a second "glance" screen for stats, chat or music, a small screen for a game elsewhere in the house, and later the base of a DIY handheld. It's also a learning project: live video through a microcontroller with no video hardware means working through compression, networking and timing yourself.

The first attempt (September 2026) sent raw RGB565 pixels and was abandoned: even 400x240 at 30 FPS is ~46 Mbps, far more than the S3's Wi-Fi carries. It came back (October 2026) by **compressing every frame as a JPEG on the PC's GPU** and decoding it in software on the ESP.

## How it works

```
  Windows PC (host)                                                    ESP32-S3 (client)
 ┌────────────────────────────────────────────────────────────┐        ┌──────────────────────────┐
 │ DXGI capture ─► GPU scale ─► GPU JPEG ─► chunk + parity ─► │  UDP   │ reassemble / repair      │
 │ (Vkit canvas)  (to NV12)   (Vkit enc.)   paced send        │ ─────► │ split at restart markers │
 │      ▲ skip if unchanged      ▲ quality set per frame      │ Wi-Fi  │ decode on 2 cores ─► LCD │
 └────────────────────────────────────────────────────────────┘        └──────────────────────────┘
```

The host captures, scales and JPEG-encodes on the GPU ([Vkit](https://github.com/why-sobi/Vkit)), skips unchanged frames, sets each frame's quality to fit a bitrate, adds XOR parity for lost packets and paces the packets out. The ESP cuts each frame in two at a restart marker and decodes both halves at once, one per core, moving the cut so both cores finish together. Full walkthrough: [architecture](docs/architecture.md).

## Key numbers

| | Result |
|---|---|
| Host encode (Intel iGPU, 800x480) | 3-5 ms per frame |
| Gameplay at 30 FPS, 13.5-20 Mbps, 1% simulated loss | 28-29.5 fps arrive whole; quality Q38-Q91 depending on content |
| ESP32-S3 decode, 800x480, 2 cores, Wi-Fi off | **36.9 fps at Q60**, 33.0 at Q75, 26.0 at Q90 (out of the box: 26.6 / 24.3 / 19.6) |
| Same, with a simulated 25% Wi-Fi load on core 0 | **32.8 fps at Q60** with the adaptive split (28.7 with a fixed 50/50 split) |
| ESP32-S3 over Wi-Fi (phone hotspot), raw UDP | lossless up to **20 Mbps**; receiving costs ~1.9% of core 0 per Mbps |
| ESP32-S3 end to end, live host, 7 games of YouTube gameplay (phone hotspot, 13.5 Mbps cap) | **0 frames lost** in ~17 min; **26-29 fps** decoded, limited by decode time on ~50 KB frames (heavy games) and host send stalls on the PC's Wi-Fi |

Details: [host and network benchmarks](docs/benchmarks_host.md), [ESP32-S3 decode benchmarks](docs/benchmarks_esp32s3.md).

## Quick start
```sh
git clone --recursive https://github.com/why-sobi/BitStream-S3
cmake -S . -B build -G Ninja && cmake --build build --target BitStreamer-S3-Host
pip install -r tests/requirements.txt
python tests/ports.py                      # stand-in receiver on :8080
build/host/BitStreamer-S3-Host.exe -f 30   # stream to it
```
Requirements, options and the network simulator: [building and running](docs/building.md). Firmware: [`firmware/DEVELOPMENT.md`](firmware/DEVELOPMENT.md).

## Documentation

| Page | What's in it |
|---|---|
| [Architecture](docs/architecture.md) | The pipeline step by step, the stream contract, wire protocol, repository layout |
| [Building and running](docs/building.md) | Requirements, build, run, host options, libraries |
| [Host and network benchmarks](docs/benchmarks_host.md) | Duplicate skip, pacing, rate control, FEC, gameplay quality per bitrate |
| [ESP32-S3 decode benchmarks](docs/benchmarks_esp32s3.md) | Decode speed per quality and game, adaptive split, decode vs. size, the rejected blur idea |
| [Status, decisions and roadmap](docs/status.md) | Measured vs. assumed, design decisions, what's next |
| [Decode tuning](docs/esp32s3_decode_tuning.md) | How two-core decoding got from 26.6 to 36.9 fps: cache contention, IRAM, caches, strips + DMA |
| [Restart markers](docs/restart_markers.md) | How a frame is split for two cores, and what the encoders need to do |
| [Display options](docs/screen.md) | 5"+ 800x480 panel options and their interfaces |
| [Firmware development](firmware/DEVELOPMENT.md) | ESP-IDF setup, build, flash, the decode benchmark, tuning techniques |

## License
Source-available under the [PolyForm Noncommercial License 1.0.0](LICENSE) ([canonical text](https://polyformproject.org/licenses/noncommercial/1.0.0)). Personal/noncommercial DIY use is allowed; commercial products or OEM integration require a separate license from the author.

Required Notice: Copyright 2026 why-sobi (https://github.com/why-sobi)
