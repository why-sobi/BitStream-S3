#pragma once

// Benchmarks esp_new_jpeg on the test frames in the `frames` partition (see tools/pack_frames.py):
//  1. whole-frame decode on one core (core 0 and core 1), plain vs. restart-marker version
//  2. the restart-marker version split at every 16-px row, top slice on core 0 and bottom on core 1, decoded at once
//  3. at 50/50 and 40/60 (and 1 core), each way of getting pixels into the PSRAM framebuffer: direct, or 16-row
//     strips in internal RAM copied out by the CPU or by GDMA (see docs/esp32s3_decode_tuning.md, E3)
// Prints readable per-frame lines plus CSV rows (prefix "CSV,") for analysis on the PC.
void decode_bench_run();

// Streaming benchmark: receive the stored frames from tests/stream_replay.py over Wi-Fi (protocol.hpp chunks + FEC),
// repair, and decode each on both cores; prints received/decoded fps, losses, decode time and CPU load per core.
void stream_bench_run();
