# Building and running

Back to the [README](../README.md). The firmware has its own guide: [`firmware/DEVELOPMENT.md`](../firmware/DEVELOPMENT.md).

## Host
**Requirements:** Windows 10/11, Visual Studio 2022+ (MSVC, C++23), CMake 3.20+, Ninja, and an Intel GPU (oneVPL) or an NVIDIA GPU with the CUDA toolkit. Asio (standalone) is expected under the hard-coded `LIBS_DIR` (`D:/Working/C++/Libraries`) in `host/CMakeLists.txt`; adjust it for your machine. Build from a Visual Studio developer shell (or run `vcvars64.bat` first).

```sh
git clone --recursive https://github.com/why-sobi/BitStream-S3
cmake -S . -B build -G Ninja
cmake --build build --target BitStreamer-S3-Host
pip install -r tests/requirements.txt
```

## Running
**Normal run** (receiver and host on the same PC):
```sh
python tests/ports.py                      # listens on :8080
build/host/BitStreamer-S3-Host.exe -f 30   # sends to 127.0.0.1:8080
```

**Simulating a bad network** (`netsim.py` sits in between as the router):
```sh
python tests/netsim.py --rate 15 --queue 64 --loss 1   # :8080 -> :8081
python tests/ports.py --port 8081
build/host/BitStreamer-S3-Host.exe -f 30
```

**Saving received frames** (test input for the ESP decode benchmark): `python tests/ports.py --save DIR [--save-every SEC]` writes every cleanly decoded frame to `DIR` byte-for-byte, i.e. exactly what the GPU encoder produced.

## Host options

| Option | Default | Meaning |
|---|---|---|
| `-i, --ip` | `127.0.0.1` | Receiver address |
| `-w, --width` / `-h, --height` | `800` / `480` | Output resolution |
| `-f, --fps` | `60` | FPS cap |
| `-b, --bitrate` | `13.5` | Target Mbps including FEC; `0` = fixed quality |
| `-max-q, --max-quality` | `70` | Quality ceiling (the fixed quality when `-b 0`) |
| `-min-q, --min-quality` | `30` | Quality floor; below it FPS drops instead |
| `-fkb, --max-frame-kb` | `0` | JPEG size cap for the receiver's decoder (`0` = off). Quality follows whichever budget is tighter, bitrate or frame size; at the floor, frames go out over the cap rather than being held back |
| `--no-pace` | | Send each frame as one burst (for comparison) |
| `--no-fec` | | Don't send parity packets (for comparison) |

The host prints one line per second: FPS, Mbps, KB/frame on the wire (JPEG size in brackets), quality range, new vs. re-sent frames, throttling, and average/max time for capture, encode and send.

## Libraries and APIs

| | Library / API | Used for |
|---|---|---|
| Host | [Vkit](https://github.com/why-sobi/Vkit) (own) | GPU capture / scale / encode building blocks |
| | DXGI Desktop Duplication, Direct3D 11 | Screen capture and GPU scaling (inside Vkit) |
| | [Intel oneVPL](https://github.com/intel/libvpl) | Hardware JPEG encoding on Intel GPUs (default when no CUDA toolkit is found) |
| | NVIDIA nvJPEG + CUDA | Alternative JPEG backend, picked when the CUDA toolkit is installed |
| | [Asio](https://think-async.com/Asio/) (standalone), Winsock2 | UDP sockets |
| | WinMM (`timeBeginPeriod`) | 1 ms timer resolution for frame pacing |
| Tests | pygame, simplejpeg, numpy, Pillow | Receiver window, fast JPEG decode (libjpeg-turbo), image utilities |
| Firmware | [ESP-IDF](https://github.com/espressif/esp-idf) v6.0.1 | FreeRTOS, drivers, PSRAM, GDMA, flash partitions, Wi-Fi later |
| | [`esp_new_jpeg`](https://components.espressif.com/components/espressif/esp_new_jpeg) 1.0.2 | Software JPEG decoder, SIMD-optimised for the S3 (precompiled) |
| PC tool | libjpeg-turbo's `jpegtran` | Adds restart markers to the benchmark's test frames, losslessly, before flashing |
