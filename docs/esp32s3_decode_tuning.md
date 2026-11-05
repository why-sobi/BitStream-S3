# Tuning esp_new_jpeg on the ESP32-S3: getting two cores to 30 fps

**Status: experiments done, not yet adopted.** `firmware/sdkconfig.defaults` still has the out-of-the-box settings; the winning configuration is in `firmware/bench/configs/` as overlays (see "How to reproduce"). E0-E2 measured 2026-10-31, E3 2026-11-01.

## Starting point
The decode benchmark ([benchmarks_esp32s3.md](benchmarks_esp32s3.md)) showed two cores splitting a frame 50/50 reach only **1.57x** one core: Q60 went from 58.9 ms to 37.6 ms (26.6 fps), short of the 33.3 ms that 30 fps needs. Each core decoded **~22% slower** while the other was decoding too. Moving the JPEG input from PSRAM to internal RAM changed nothing (< 1%), so the input wasn't the cause.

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
| E3 | E2 + decode in 16-row strips into internal RAM, GDMA copies them to the PSRAM framebuffer | Code: block mode + `esp_async_memcpy` (section "E3" below) |
| - | E2 + PSRAM 120 MHz | Not run, see below |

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

## E3: stop the CPUs writing to PSRAM (strips + DMA)
After E2, each core still ran ~8% slower while the other decoded. The remaining suspect was the output: the decoder writes all 768 KB of RGB565 into the PSRAM framebuffer itself, so every frame's output passes through the shared D-cache (evicting the decoder's tables and input) and both cores' write-backs queue on the one external-memory bus.

**The change.** `esp_new_jpeg`'s block mode returns one 16-row block row per call (25.6 KB at 800 px). Each core decodes into two strip buffers in internal RAM, alternating. Internal RAM isn't cached, so the decoder's output no longer touches the D-cache or the bus. GDMA (`esp_async_memcpy`) copies each finished strip into the framebuffer in the background while the core decodes the next one. Internal RAM is left behind the moment the copy is queued.

Measured as four output modes on the same frames (E2 config, input in PSRAM, Wi-Fi off), so the cost of each part shows separately:

| Output | Meaning |
|---|---|
| `psram` | E2 as is: the decoder writes into the PSRAM framebuffer |
| `sram` | strips into internal RAM, never copied. Not a usable image: the ceiling, decoding with zero PSRAM writes |
| `sram+cpu` | strips, then copied by the decoding core with `memcpy` |
| `sram+dma` | strips, copied by GDMA while the core decodes on (E3) |

**Averages over all 4 games, 16 frames per quality** (two complete runs; they agree to within 0.1 ms)

| Quality | Avg frame | | E2 (`psram`) | `sram+cpu` | **E3 (`sram+dma`)** | `sram` (ceiling) |
|---|---|---|---|---|---|---|
| Q60 | 42 KB | 1 core | 57.0 ms, 17.6 fps | 62.8 ms | **49.8 ms, 20.1 fps** | 47.2 ms |
| | | 2 cores 50/50 | 32.4 ms, 30.9 fps | 35.8 ms, 28.0 fps | **27.1 ms, 36.9 fps** | 25.5 ms, 39.2 fps |
| Q75 | 55 KB | 1 core | 62.4 ms, 16.0 fps | 68.2 ms | **55.4 ms, 18.0 fps** | 52.8 ms |
| | | 2 cores 50/50 | 35.4 ms, 28.3 fps | 38.4 ms, 26.0 fps | **30.3 ms, 33.0 fps** | 28.7 ms, 34.8 fps |
| Q90 | 90 KB | 1 core | 76.9 ms, 13.0 fps | 82.7 ms | **70.4 ms, 14.2 fps** | 67.7 ms |
| | | 2 cores 50/50 | 43.0 ms, 23.2 fps | 46.2 ms, 21.7 fps | **38.5 ms, 26.0 fps** | 36.9 ms, 27.1 fps |

**Per game, 2 cores 50/50 with E3** (E2 in brackets)

| Game | Q60 | Q75 | Q90 |
|---|---|---|---|
| Dark Souls 3 (20 / 24 / 45 KB) | **48.2 fps** (37.5) | **45.1 fps** (35.7) | **36.6 fps** (30.5) |
| Elden Ring (37 / 50 / 86 KB) | **39.5 fps** (32.5) | **34.8 fps** (29.3) | 26.8 fps (23.9) |
| CoD Black Ops 6 (50 / 64 / 101 KB) | **34.6 fps** (29.4) | **31.1 fps** (27.0) | 24.5 fps (22.1) |
| Tekken 8 (63 / 80 / 127 KB) | **30.0 fps** (26.2) | 26.2 fps (23.5) | 20.6 fps (19.1) |

Average frame sizes per quality in brackets after each game. Every `sram+cpu` and `sram+dma` decode, whole and split, was byte-identical to the reference whole-frame decode, in both runs.

**What it shows**
- **The PSRAM writes were costing every decode, not just two-core ones.** One core alone got 13% faster (Q60 57.0 to 49.8 ms). The E2 analysis put the remaining cost only on cross-core contention; it was bigger than that.
- **DMA is what makes it work. A CPU copy is worse than no change** (Q60 35.8 vs. 32.4 ms): the core still stalls on PSRAM, and touches every byte twice.
- **DMA is within 1.6 ms of the ceiling** (27.1 vs. 25.5 ms at Q60): writing the output now costs almost nothing, mostly the wait for the last strip's copy.
- **Fixed cost per frame matters most for small frames.** Dark Souls 3 Q60 (20 KB) gained 29% (37.5 to 48.2 fps), Tekken 8 Q90 (127 KB) 8%: the output size is the same for every frame, the entropy decoding isn't.
- **50/50 is still the best split;** 40/60 costs ~3 ms (Q60 29.9 ms) as before.
- **Cost: 102 KB of internal RAM** (2 strips x 2 cores x 25.6 KB). Free internal RAM at start went from 260 KB to 158 KB (largest block 100 KB). One strip per core (51 KB) is the fallback if Wi-Fi needs the room, at the price of the core waiting on each copy.

### How close to 2x
Two cores can at best halve one core's time. Where the rest goes, Q60, all games (from the per-core times in the CSV):

| | 1 core | Perfect 2x | 2 cores | Gap | Slices slower than half a frame | Waiting for the slower core | Speed-up | Of 2x |
|---|---|---|---|---|---|---|---|---|
| E2 (`psram`) | 57.0 ms | 28.5 ms | 32.4 ms | 3.9 ms | 2.4 ms | 1.5 ms | 1.76x | 88% |
| **E3 (`sram+dma`)** | 49.8 ms | 24.9 ms | 27.1 ms | **2.2 ms** | **0.7 ms** | 1.4 ms | **1.84x** | **92%** |
| `sram` (ceiling) | 47.2 ms | 23.6 ms | 25.5 ms | 1.9 ms | 0.5 ms | 1.5 ms | 1.85x | 92% |

- "Slices slower" = the average of the two cores' times minus half the one-core time: the cross-core contention plus the work each slice repeats (header parse, decoder setup). E3 cut it from 2.4 to 0.7 ms: **the cores barely slow each other down any more.**
- "Waiting for the slower core" = wall time minus that average. The top half takes ~1.2 ms longer than the bottom in these frames (HUDs, skies, detail differ by content), and the faster core idles until the slower one finishes. This is now most of what's left, and no memory tuning touches it.
- The split can only move in 16-row steps, ~3% of the frame (~1.6 ms of work at Q60), about the size of the imbalance itself. That's why 50/50 stays best on average. A split picked per frame from the previous frame's per-core times could win back part of the ~1.4 ms, and it will matter more once Wi-Fi loads core 0.
- Against the original one-core decode (57.0 ms), E3's 27.1 ms is **2.1x**.

## PSRAM at 120 MHz (not run)
120 MHz octal PSRAM is behind ESP-IDF's experimental switch: Espressif warns PSRAM access can crash at random if the chip's temperature drifts ~20 °C from where it booted. On the S3 it also forces flash to 120 MHz (ESP-IDF only ships timing tables for core 240 MHz / module 120 MHz), which needs the flash chip's High Performance Mode and a **new bootloader**. If the module's flash doesn't support HPM, the board won't boot until it's reflashed normally. Too risky for a setting that could never ship; skipped.

## Follow-up: cache size after E3 (2026-11-02)
Once Wi-Fi was in the build, internal RAM ran out (see [Over Wi-Fi](benchmarks_esp32s3.md#internal-ram-budget)), so the D-cache went back from 64 to 32 KB. With E3's strips + DMA the decoder's output no longer passes through the D-cache, and the bigger cache turned out to gain nothing: 2 cores 50/50, Dark Souls 3 Q60 20.0 ms (32 KB) vs. 19.9 ms (64 KB), Tekken 8 Q60 34.2 vs. 34.2 ms. So E2's D-cache step only mattered *before* E3; with E3, keep the 32 KB I-cache and 32 KB D-cache.

## Where the decoder's time goes (2026-11-06)
`esp_new_jpeg` is a closed library, so its stages can't be timed directly; the format probe (`bench/configs/probe.defaults`, Kconfig `BENCH_FORMAT_PROBE`) times the 48 stored frames (restart-marker versions) on one core in the output formats the decoder offers, and fits time against frame size. Strip mode only opens for RGB565, and the decoder has no grayscale or 4:2:0 output, so colour conversion is the only stage it can switch off.

| One core | Fixed per frame | Per KB of JPEG | Q60 (42.5 KB) |
|---|---|---|---|
| RGB565, strips in internal RAM (no copy) | 28.4 ms | 0.44 ms | 47.3 ms |
| RGB565, whole frame into PSRAM | 38.6 ms | 0.43 ms | 57.0 ms |
| CbYCrY (YUV 4:2:2), whole frame into PSRAM | 34.0 ms | 0.43 ms | 52.4 ms |

At Q60, in the strip path the stream uses:
- **~40% grows with frame size** (0.44 ms/KB): entropy (Huffman) decoding and dequantising, the part the frame cap shrinks.
- **~10% is colour conversion** (4.6 ms, the same at every quality): YCbCr to RGB565. A display that took YUV could skip it, but the SSD1963 takes RGB.
- **~50% is fixed per-pixel work** (~24 ms): IDCT, chroma upsampling, writing the strips. It can't be reduced from outside the library.
- Writing the whole frame to PSRAM instead of strips would add ~10 ms, which is what strips + DMA (E3) saves.

So there's no cheap decoder-side win left: the frame cap already works on the one part that can be steered from outside, and the rest would take a decoder of our own (e.g. a SIMD IDCT and colour conversion with the S3's vector instructions), a much larger project with an uncertain gain over Espressif's already optimised code.

## Reusing the previous frame: tested offline (2026-11-06)
Since the decoder itself can't be made faster from outside, the other way to cut decode time is to decode less: send one global motion vector per frame plus only the 16x16 tiles the shifted previous frame doesn't predict. A one-off script (not kept) measured this on the gameplay clips at 800x480 / 30 fps (phase correlation for the vector, a tile reused when its mean absolute luma error is under 3; JPEG at Q60 differs from the source by ~2-4). Optimistic: the reference is the previous source frame, so the error that builds up in reused tiles isn't counted.

| Clip (30 s) | Tiles reusable: no shift | global shift | better of the two per tile | Frames with >=50% reusable | Whole rows unchanged (20 s) |
|---|---|---|---|---|---|
| Forza Horizon 5 | 46% | 44% | 46% | 31% | |
| Elden Ring | 54% | 53% | 56% | 50% | 4% |
| Tekken 8 | 30% | 30% | 33% | 21% | |
| Cyberpunk 2077 (interior) | 87% | 84% | 87% | 97% | 37% |
| God of War | 52% | 52% | 57% | 57% | |
| The Last of Us Part II | 65% | 67% | 70% | 74% | 11% |
| NFS Heat | 30% | 29% | 32% | 6% | |
| Dark Souls 3 | 29% | 32% | 36% | 19% | 2% |
| Bloodborne | 37% | 36% | 40% | 28% | |
| Cyberpunk 2077 (night drive) | 47% | 43% | 50% | 65% | 3% |
| Batman: Arkham Knight (rainy night drive) | 22% | 21% | 25% | 1% | |

- **The global vector adds almost nothing:** 0-7 points over plain "keep the tiles that didn't change". Driving zooms the picture out from the centre and orbit cameras move foreground and background differently, so one shift rarely fits; what does get reused is mostly what didn't move at all (sky, dark areas, HUD, slow scenes).
- **Unchanged tiles are common** (22-87% per clip), **but whole unchanged rows are rare** (2-37%), and rows are all the receiver can skip with one restart marker per row. Tile-level skipping would need a different packing, e.g. the host packs just the changed tiles into a smaller JPEG plus a tile map and the receiver scatters them back (with the SSD1963, straight into the panel's windows).
- **It helps least where it's needed most:** fast motion, the frames that decode slowest and get skipped, is where reuse drops (Arkham Knight, NFS: under 10% of frames reach 50%). So it would lower average decode time and bandwidth more than it would remove skips. Reused tiles also drift and need periodic refreshing.

Verdict: the motion vector isn't worth a custom codec. Tile skipping with a packed-tile JPEG is the one variant with a real upside (mostly bandwidth and average load); worth a prototype only after the display path works.

## Conclusions
1. **With E3, 30 fps at 800x480 holds through Q75 on average (33.0 fps), and Q60 reaches 36.9 fps, with Wi-Fi off.** The hardest content (Tekken 8, 63 KB at Q60) sits right at 30.0 fps; Q90 averages 26 fps.
2. Out of the box, two cores reached 26.6 fps at Q60. Three changes got that to 36.9 fps (1.39x): decoder code in IRAM, the largest caches, and keeping the decoder's output out of PSRAM (strips + DMA). Each one cut traffic on the shared cache and external-memory bus.
3. Two cores now reach 92% of a perfect 2x, and the two decodes barely interfere (0.7 ms). What's left is mostly the two halves taking unequal time, which is about content, not memory. **On the memory side there's little left to win: the no-copy ceiling is only 1.6 ms faster.**
4. The headroom (Q60: 27.1 ms against a 33.3 ms budget) is what Wi-Fi reception on core 0 will eat into.

## Next steps
- **Adopt E2 + E3** in the real receiver: the sdkconfig overlays into `sdkconfig.defaults`, the strip/DMA output into the decode path. Keep tracking free internal RAM (158 KB left).
- **Re-measure with Wi-Fi receiving on core 0.** All numbers above have zero network load; the split ratio and the RAM budget both get tested there.
- ~~**Per-frame split**~~ done: an adaptive split from moving averages of per-core and per-row times recovers 85-88% of the best possible split under a simulated 25% load on core 0 ([results](benchmarks_esp32s3.md#adaptive-split)).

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
