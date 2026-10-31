# Tuning esp_new_jpeg on the ESP32-S3: getting two cores to 30 fps

**Status: experiments done, not yet adopted.** `firmware/sdkconfig.defaults` still has the out-of-the-box settings; the winning configuration is in `firmware/bench/configs/` as overlays (see "How to reproduce"). Measured 2026-10-31.

## Starting point
The decode benchmark (README > Benchmarks > ESP32-S3 JPEG decode) showed two cores splitting a frame 50/50 reach only **1.57x** one core: Q60 went from 58.9 ms to 37.6 ms (26.6 fps), short of the 33.3 ms that 30 fps needs. Each core decoded **~22% slower** while the other was decoding too. Moving the JPEG input from PSRAM to internal RAM changed nothing (< 1%), so the input wasn't the cause.

## Hypothesis: the cores fight over the shared cache
The S3's two cores share one instruction cache and one data cache, and both caches sit in front of **one external memory bus that flash and PSRAM share**. Measured from the build:

| | Size |
|---|---|
| esp_new_jpeg decoder code actually linked (`jpeg_dec_process` alone: 43 KB) | ~75 KB |
| Instruction cache, ESP-IDF default (shared by both cores) | 16 KB, 32 B lines |
| Data cache, ESP-IDF default (shared by both cores) | 32 KB, 32 B lines |

The decoder's C code (main decode loop, Huffman decoding) ran from flash through a cache about 5x smaller than it. With two cores running different parts of it at once, each evicts the other's code. Every refetch then queues on the same bus as the other core's PSRAM traffic (768 KB of RGB565 output per frame).

Not everything was in flash: Espressif already places the hand-written assembly kernels (IDCT, YUV-to-RGB conversion) in IRAM and the colour tables in internal RAM. Only the C code was executing from flash.

Ideas from the discussion and where they landed:
- **Bigger caches:** possible (config). I-cache up to 32 KB, D-cache up to 64 KB with 64 B lines. Paid for with internal SRAM.
- **Splitting the cache per core:** not possible on the S3; the cache has no per-core partitioning. Putting code in IRAM achieves the same for code: memory that never misses and never touches the shared bus.
- **Prefetching the next data:** the decoder is a closed binary, so its access pattern can't change. Bigger cache lines (64 B) already fetch more of what comes next on each miss.
- **Power saving:** already all off (no `CONFIG_PM_ENABLE`, fixed 240 MHz, no sleep, Wi-Fi off). Nothing left to disable.
- **Static buffers in flash:** flash is read-only at runtime (writes need 4 KB erases) and is read through the same cache/bus. Static vs. heap allocation doesn't change speed; only internal RAM vs. PSRAM does.
- **Thermal throttling:** ruled out. The S3 has none, the chip stayed at 28-37 °C, and timings repeated exactly.

## Experiments
Same 48 frames, quick mode (whole frame + 50/50 and 40/60 splits, input in PSRAM, Wi-Fi off). Each experiment adds to the previous one.

| # | Change | How |
|---|---|---|
| E0 | Baseline (ESP-IDF defaults) | - |
| E1 | esp_new_jpeg code in IRAM | Linker fragment `components/decode_bench/esp_new_jpeg_iram.lf` (`noflash`). Verified in the link map: `jpeg_dec_process` moved from `0x4200xxxx` (flash) to `0x4037xxxx` (IRAM) |
| E2 | E1 + I-cache 32 KB, D-cache 64 KB / 64 B lines | `sdkconfig` |
| E3 | E2 + PSRAM 120 MHz | Not run, see below |

**2 cores, 50/50 split, average over the 16 frames per quality**

| Quality | E0 baseline | E1 IRAM | E2 IRAM + caches |
|---|---|---|---|
| Q60 | 37.6 ms, 26.6 fps | 35.2 ms, 28.4 fps | **32.6 ms, 30.7 fps** |
| Q75 | 41.1 ms, 24.3 fps | 38.1 ms, 26.2 fps | **35.5 ms, 28.2 fps** |
| Q90 | 50.9 ms, 19.6 fps | 45.7 ms, 21.9 fps | **43.1 ms, 23.2 fps** |

**What changed underneath**

| | E0 | E1 | E2 |
|---|---|---|---|
| 1 core, Q60 | 58.9 ms | 58.7 ms | 57.4 ms |
| 2-core speed-up over 1 core (Q60) | 1.57x | 1.67x | **1.76x** |
| Slowdown each core suffers from the other (Q60 / Q90) | 22% / 23% | 15% / 10% | **8% / 6%** |
| Internal RAM free at start (largest block) | 374 KB (280) | 310 KB (220) | **264 KB (200)** |

- **The hypothesis holds.** One core alone barely benefits (58.9 to 57.4 ms): a single core's working set mostly fits. The gains are almost all in the two-core case, where the cores were evicting each other's code and data. The cross-core slowdown shrank from 22% to 8%.
- **IRAM did the most for big frames** (Q90 -10%), bigger caches added a similar step again.
- **50/50 is still the best split** with Wi-Fi off; 40/60 is ~3 ms slower in every configuration.
- **Cost: 110 KB of internal RAM**: 64 KB for the decoder in IRAM (E0 to E1) and 46 KB for the bigger caches (E1 to E2). Wi-Fi + lwIP will need a good part of the remaining 264 KB, so the RAM budget has to be checked once Wi-Fi is in.

### E3: PSRAM at 120 MHz (not run)
120 MHz octal PSRAM is behind ESP-IDF's experimental switch: Espressif warns PSRAM access can crash at random if the chip's temperature drifts ~20 °C from where it booted. On the S3 it also forces flash to 120 MHz (ESP-IDF only ships timing tables for core 240 MHz / module 120 MHz), which needs the flash chip's High Performance Mode and a **new bootloader**. If the module's flash doesn't support HPM, the board won't boot until it's reflashed normally. Too risky for a setting that could never ship; skipped.

## Conclusions
1. **30 fps at 800x480 is reachable on the S3 for Q60-class frames (~42 KB on average), with Wi-Fi off.** Not for Q75+ (28.2 fps) or heavy content.
2. The out-of-the-box decoder setup leaves ~12% on the table for two-core decoding. Two cheap changes (code in IRAM, max caches) recover most of it.
3. The remaining gap to a perfect 2x is ~8% per core, most likely the PSRAM output writes.

## Next steps
- **Adopt E2** into `sdkconfig.defaults` (pending decision), and keep tracking free internal RAM.
- **Decode into internal RAM strips, DMA to PSRAM:** removes the CPU's PSRAM writes (the likely remaining ~8%). Needs block-mode decoding (`block_enable`) per slice.
- **Re-measure with Wi-Fi receiving on core 0.** The 30 fps above has zero network load; the split ratio and the RAM budget both get tested there.

## How to reproduce
Each experiment is `sdkconfig.defaults` + overlays from `firmware/bench/configs/`, built in its own directory so experiments don't overwrite each other or the main config:

```powershell
# from firmware/, in an ESP-IDF shell
idf.py -B build-e2 -D SDKCONFIG=build-e2/sdkconfig -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;bench/configs/quick.defaults;bench/configs/iram.defaults;bench/configs/cache.defaults" -p COM3 app-flash
idf.py -B build-e2 -p COM3 monitor
```

| Overlay | Sets |
|---|---|
| `quick.defaults` | `CONFIG_BENCH_QUICK=y` |
| `iram.defaults` | `CONFIG_BENCH_DECODER_IN_IRAM=y` (activates the linker fragment) |
| `cache.defaults` | I-cache 32 KB, D-cache 64 KB, 64 B D-cache lines |

The benchmark's first lines print the active cache sizes, PSRAM speed and whether the decoder runs from IRAM, so every log says what it measured.
