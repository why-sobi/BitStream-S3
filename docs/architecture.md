# Architecture

How a frame gets from the PC's screen to the ESP32-S3's display. Back to the [README](../README.md).

```
  Windows PC (host)                                                    ESP32-S3 (client)
 ┌───────────────────────────────────────────────────────────┐        ┌──────────────────────────┐
 │ DXGI capture ─► GPU scale ─► GPU JPEG ─► chunk + parity ─► │  UDP   │ reassemble / repair      │
 │ (Vkit canvas)  (to NV12)   (Vkit enc.)   paced send       │ ─────► │ split at restart markers │
 │      ▲ skip if unchanged      ▲ quality set per frame     │ Wi-Fi  │ decode on 2 cores ─► LCD │
 └───────────────────────────────────────────────────────────┘        └──────────────────────────┘
```

## Host pipeline (`host/`)
1. **Capture:** DXGI Desktop Duplication grabs the screen straight into GPU memory.
2. **Scale:** a D3D11 shader scales it to the panel size (default 800x480) and converts it to NV12 (YUV 4:2:0), halving the colour data before encoding.
3. **Duplicate-frame skip:** if the screen didn't change, nothing is encoded or sent. The last frame is re-sent every 500 ms so a lost frame can't stay stuck on screen.
4. **Encode:** hardware JPEG encode straight from GPU memory (Intel Quick Sync via oneVPL, or NVIDIA nvJPEG). Only the finished JPEG is copied to RAM.
5. **Rate control:** keeps the stream under a target bitrate (default 13.5 Mbps) by moving each frame's JPEG quality up or down. If frames are still too big at the quality floor, frames are held back: FPS drops instead of the network overflowing.
6. **Packetise + FEC:** the JPEG is cut into 1200-byte UDP chunks. After every 8 chunks an **XOR parity** packet is sent, so the receiver can rebuild any one lost chunk per group.
7. **Pacing:** a frame's packets are spread over half the frame interval instead of one burst, so router and Wi-Fi buffers don't overflow.

## Client (`firmware/`, in progress)
8. **Receive:** reassemble chunks, repair losses from parity. Today `tests/ports.py` on a PC stands in for this.
9. **Decode on both cores:** every frame carries a JPEG **restart marker** on every 16-px block row, so the frame can be cut into two standalone JPEGs without decoding anything ([details](restart_markers.md)). Each core decodes its slice with `esp_new_jpeg` in 16-row strips into internal RAM; GDMA copies the strips into the PSRAM framebuffer in the background ([why](esp32s3_decode_tuning.md)).
10. **Adaptive split:** where the frame is cut moves with moving averages of each core's decode time, so the two cores finish together whether the imbalance comes from content or from Wi-Fi load on core 0 ([results](benchmarks_esp32s3.md#adaptive-split)).
11. **Display:** not built yet (target: a 5"+ 800x480 panel, see [screen.md](screen.md)).

**Stream contract:** every frame has a restart marker on every block row. The decoder needs nothing else from the host: each JPEG carries its own quantisation (quality), Huffman tables and size, so rate control can change quality every frame. A frame without markers is dropped and logged, not decoded a second way. Intel Quick Sync emits markers (`RestartInterval`); nvJPEG only does on GPUs with hardware JPEG encode engines, so the NVIDIA backend must verify its output and refuse ESP clients without them, with no CPU fallback ([details](restart_markers.md)).

## Wire protocol (`shared/include/protocol.hpp`)
Every packet starts with an 8-byte header: `magic (0xB3) | msg_type | sequence_id | chunk_index | total_chunks | payload_len`. Video chunks are `MSG_VIDEO`, parity packets `MSG_VIDEO_FEC`. The FEC format is documented in full in the header; host and firmware both include it (the firmware registers `shared/` as an ESP-IDF component).

## Repository layout

| Path | What it is |
|---|---|
| `host/src/main.cpp` | CLI, frame-rate pacing loop, once-per-second stats |
| `host/src/host.cpp` | Pipeline: capture, encode, rate control, FEC, packet pacing |
| `host/src/network.cpp` | Minimal UDP engine on Asio |
| `host/external/Vkit/` | Git submodule ([why-sobi/Vkit](https://github.com/why-sobi/Vkit)): GPU capture, scaling and JPEG encoding |
| `shared/include/protocol.hpp` | Packet header, message types, ports, FEC format: shared by host and firmware |
| `tests/ports.py` | Python receiver standing in for the ESP32-S3: reassembly, FEC repair, decode, display, stats, `--save` |
| `tests/netsim.py` | Bad-network simulator (UDP relay): bandwidth limit, router buffer, random loss, delay |
| `firmware/` | ESP32-S3 firmware (ESP-IDF, C++). Today: the decode benchmark. Guide: [`firmware/DEVELOPMENT.md`](../firmware/DEVELOPMENT.md) |
| `docs/` | These pages, plus deep dives: [restart markers](restart_markers.md), [decode tuning](esp32s3_decode_tuning.md), [display options](screen.md) |
