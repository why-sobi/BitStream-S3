# Restart markers: proposal for splitting JPEG decode across both ESP32-S3 cores

**Status: proposal, not applied.** Nothing in `host/` or the Vkit submodule has been changed. The decode benchmark in `firmware/` tests the idea using restart markers added offline (see "How it's tested without touching Vkit"). Decide on the change below after reading those numbers.

## The problem
The ESP32-S3 decodes JPEG in software (`esp_new_jpeg`). Espressif's own figure for 800x480 4:2:0 is ~17 fps on one core, so 30 fps needs both cores working on the same frame.

Most of JPEG decoding is per 8x8 block and could run on any core: dequantisation, IDCT, upsampling, colour conversion. One part can't: **Huffman (entropy) decoding is sequential**. Codes have variable length, so you can't find where one starts without decoding everything before it. Each block's DC (average brightness) value is also stored as a difference from the previous block's. A core can't start in the middle of a normal JPEG.

## What restart markers are
Baseline JPEG has a built-in fix. If the header contains a **DRI** (Define Restart Interval) marker, the encoder, every *N* blocks:
1. pads the bitstream to a byte boundary,
2. writes a marker `FF D0`..`FF D7` (RST0..RST7, cycling),
3. resets the DC prediction to zero.

Each segment between markers is then **fully independent**. A decoder can start at any marker without touching what came before, so the frame can be cut at any marker and each piece decoded on its own core.

With 4:2:0, a block (MCU) is 16x16 pixels, so an 800 px wide frame has 50 blocks per 16-pixel row. **`RestartInterval = 50` puts a marker at the start of every block row**: 30 rows at 480 px, so 29 markers per frame.

## The change
**Quick Sync: done (2026-11-02).** In the Vkit submodule, `encoder/src/encoder_intel.cpp`:

```cpp
params.mfx.RestartInterval = static_cast<mfxU16>(align16(desc_.width) / (nv12 ? 16 : 8)); // one marker per MCU row
```

Tied to the width, so every resolution gets one marker per row (MCUs are 16x16 for 4:2:0, 8x8 for 4:4:4). It survives `set_quality()`, which resets the encoder from its current parameters. The host (`host.cpp`, `setup_payload`) counts the RST markers in the first frame after each pipeline build and prints `Restart markers: 29 per frame` at 800x480, or a warning if there are none. Verified live: the ESP decoded ~17 minutes of streamed gameplay with no frame missing its markers.

Still to do:
- **nvJPEG backend** (`encoder_nvidia.cpp`): nvJPEG has `nvjpegEncoderParamsSetRestartInterval(params, interval_in_MCUs, stream)` (default 0 = none), but per NVIDIA's docs (nvJPEG 13.4) *"Restart interval is only supported when hardware encode engines are available, otherwise it is ignored."* Hardware JPEG encode engines are a feature of some (mostly data-centre) GPUs; on a typical GeForce, nvJPEG encodes on the CUDA cores, so the call most likely succeeds and silently emits no markers (unverified, no NVIDIA GPU here). So: call it with `width / 16`, then check the first encoded frame for a DRI marker (`FF DD`). If it's missing, the host refuses to stream to an ESP client with a clear error. **No CPU fallback:** adding markers on the CPU (what `jpegtran -restart 1` does) costs ~3.5-4.5 ms per frame on one core of an i5-6300U, and CPU work in the streaming path is exactly what got starved during gameplay when the encoder was libjpeg-turbo (commit `e73105d`). The host's per-frame work stays on the GPU. Untested: no NVIDIA GPU here; the nvJPEG behaviour above is from NVIDIA's documentation only.
- **No fallback on the ESP**: we control both encoders, so markers on every block row are part of the stream's contract. The receiver's slicer already validates this while indexing rows; a frame that fails is dropped and logged like a corrupt frame, not decoded through a second path.
- **It's a submodule change**: it gets committed in Vkit, then the submodule pointer updated here.
- **Firmware side**: the receiver splits a frame at the marker for the chosen row (e.g. 40/60) by building two standalone JPEGs: a header copy with the height patched, plus that slice's block rows, with markers renumbered so each slice starts at RST0. That's byte copying only, no decoding. The benchmark contains exactly this code.

## Cost
Measured on 48 real host frames (4 games x Q60/75/90): **+0.14% bytes** (2,984 KB to 2,989 KB): 2 bytes per marker plus up to 7 bits of padding per row. The image is unchanged: frames with and without markers decode pixel-identical.

Possible decode cost: the decoder resyncs at each marker. The benchmark measures this as whole-frame decode with vs. without markers.

## How it's tested without touching Vkit
1. The host (unchanged) streams at fixed quality; `tests/ports.py --save DIR` writes the received JPEGs byte-for-byte.
2. `jpegtran -restart 1` (libjpeg-turbo's lossless transcoder, run once offline) adds a marker every block row. It rewrites only the entropy-coded layout of the same DCT coefficients the GPU produced: no re-encoding, no quality change. Both versions are kept.
3. The ESP firmware decodes both versions on one core (marker overhead), then splits the marked version at every 16-row boundary and decodes the two slices on the two cores at the same time (best split ratio).

libjpeg-turbo is only used in step 2, on the PC, before flashing. It isn't part of the host, the stream or the firmware.

## Alternative: host encodes slices directly
Instead of markers, the host could encode N separate JPEGs per frame (one per slice). Same effect on the ESP, but each slice costs a full header (~600 bytes) and needs its own encoder call. The split ratio is also fixed by the host, where with markers the receiver can choose it. Markers keep one JPEG per frame and leave the split to the client.

## Results
Measured 2026-10-31 on an ESP32-S3 N16R8 (240 MHz, Wi-Fi off), 48 host frames at Q60/75/90. Full numbers: [benchmarks_esp32s3.md](benchmarks_esp32s3.md).

| Question | Answer |
|---|---|
| Do restart markers cost bytes? | +0.14% |
| Do they slow single-core decode? | No: +0.03-0.07% |
| Does splitting at a marker change the image? | No: all 1,392 splits (29 per frame) decode byte-identical to the whole frame with `esp_new_jpeg` |
| Two cores vs. one | 1.57x faster at 50/50 (Q60: 59.0 ms to 37.6 ms, 17.0 to 26.6 fps). Not 2x: each core runs ~22% slower while both decode (shared cache/PSRAM) |
| Best split (Wi-Fi off) | 50/50 by rows; 40/60 is ~3 ms slower. Needs re-measuring with Wi-Fi on core 0 |

**Verdict:** the mechanism works as intended and costs nothing measurable, so making it permanent in the encoder is low-risk. The open points above (backend parity with nvJPEG, tying the interval to the width) still apply. Two cores with out-of-the-box settings reach 26.6 fps at Q60. With the decoder's code in IRAM and the largest caches they reach 30.7 fps (1.76x one core); decoding in strips with DMA to the framebuffer then takes them to **36.9 fps** (1.84x), see `docs/esp32s3_decode_tuning.md`. The split is necessary for 30 fps, and with that tuning it's enough through Q75 on average (33 fps).
