#pragma once

// Benchmarks esp_new_jpeg on the test frames in the `frames` partition (see tools/pack_frames.py):
//  1. whole-frame decode on one core (core 0 and core 1), plain vs. restart-marker version
//  2. the restart-marker version split at every 16-px row, top slice on core 0 and bottom on core 1, decoded at once
// Prints readable per-frame lines plus CSV rows (prefix "CSV,") for analysis on the PC.
void decode_bench_run();
