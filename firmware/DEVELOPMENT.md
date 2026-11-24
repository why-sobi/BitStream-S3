# Firmware development guide

How to work on the ESP32-S3 firmware in `firmware/`. It's written as a reference: each section is one thing you'll need to do again.

The firmware is an **ESP-IDF** project (Espressif's official framework, not Arduino). It is completely separate from the host's CMake build: the root `CMakeLists.txt` never touches `firmware/`, and `idf.py` never touches `host/`.

---

## 1. Prerequisites and opening an ESP-IDF shell

| Thing | Where it is on this machine |
|---|---|
| ESP-IDF v6.0.1 | `C:\esp\v6.0.1\esp-idf` (installed with Espressif's Installation Manager, EIM) |
| Toolchains, Python env | `C:\Espressif\tools` |
| Board | ESP32-S3 **N16R8** (16 MB quad flash, 8 MB octal PSRAM) on **COM3** (CH343 USB-serial) |

Every `idf.py` command needs ESP-IDF's environment (paths, `IDF_PATH`, its Python venv). Open a normal PowerShell and load it:

```powershell
. C:\Espressif\tools\Microsoft.v6.0.1.PowerShell_profile.ps1   # the EIM-generated activation script
cd D:\Working\Embedded\BitStream-S3\firmware
idf.py --version                                               # sanity check
```

EIM also creates an "ESP-IDF 6.0.1 PowerShell" shortcut that does the same thing. Other shells: `C:\esp\v6.0.1\esp-idf\export.ps1` (PowerShell) or `export.bat` (cmd). The environment only lives in that terminal window, so reload it in each new terminal.

To find the board's COM port: Device Manager > Ports, or in PowerShell:
```powershell
Get-CimInstance Win32_PnPEntity | Where-Object Name -match '\(COM\d+\)' | Select-Object Name
```

---

## 2. Project layout

```
firmware/
├── CMakeLists.txt          # project file: names the project, adds ../shared as a component
├── sdkconfig.defaults      # our config choices (committed)          -> section 4
├── sdkconfig               # full generated config (NOT committed)    -> section 4
├── partitions.csv          # flash layout                             -> section 5
├── dependencies.lock       # exact versions of registry packages      -> section 7
├── DEVELOPMENT.md          # this file
├── main/                   # the "main" component: app_main()
│   ├── CMakeLists.txt      # lists sources + the components main depends on
│   ├── Kconfig.projbuild   # "BitStream app": which benchmark app_main runs -> section 11
│   └── main.cpp
├── components/             # our own components, picked up automatically
│   ├── decode_bench/       # JPEG decode benchmark (section 9) + stream benchmark (section 11)
│   │   ├── Kconfig.projbuild     # its menuconfig options             -> section 10
│   │   └── esp_new_jpeg_iram.lf  # linker fragment: decoder in IRAM   -> section 10
│   └── net_bench/          # Wi-Fi join + UDP receive benchmark       -> section 11
├── tools/
│   └── pack_frames.py      # packs bench/frames into bench/frames.bin -> section 9
├── bench/
│   ├── configs/            # sdkconfig overlays for tuning experiments -> sections 10, 11
│   │   └── wifi.local.defaults   # your Wi-Fi credentials (git-ignored) -> section 11
│   ├── frames/             # test JPEGs captured from the host (<game>/q<Q>/frame_N.jpg)
│   └── frames.bin          # packed frames, flashed to the `frames` partition (generated)
├── managed_components/     # downloaded registry packages (NOT committed) -> section 7
├── build/                  # build output (NOT committed)
└── build-*/                # experiment builds, one per config variant (NOT committed)
```

ESP-IDF is built from **components**. A component is a directory with a `CMakeLists.txt` that calls `idf_component_register(...)`. ESP-IDF's own drivers (Wi-Fi, PSRAM, timers...) are components, `main/` is a component, `../shared` is a component, and packages from the registry (section 6) are components.

A component's `CMakeLists.txt` says what it builds and what it uses:

```cmake
idf_component_register(
    SRCS "main.cpp" "decoder.cpp"   # source files in this component
    INCLUDE_DIRS "."                # headers this component exposes to others
    REQUIRES shared esp_psram       # components whose headers/libraries this one uses
)
```

If you `#include` a header from another component and get "file not found", that component is missing from `REQUIRES`. `PRIV_REQUIRES` is the same, but the dependency isn't passed on to components that depend on this one. Use it for things only your `.cpp` files include.

New source file? Add it to `SRCS`. New group of related code (a decoder, a network receiver)? Make it its own component under `firmware/components/<name>/`. ESP-IDF picks up everything in `components/` automatically.

---

## 3. C++ in ESP-IDF

ESP-IDF itself is C, but its compiler handles C++ fine. We use `.cpp` so the C++ headers in `shared/` can be included directly.

The one rule: **ESP-IDF calls `app_main` as a C function**, so a C++ file must export it with C linkage:

```cpp
extern "C" void app_main(void) {
    // ...
}
```

Without `extern "C"` the link fails with `undefined reference to app_main`. The same applies to any function C code calls into, such as callbacks registered by name. Calling ESP-IDF's C APIs from C++ needs nothing special; their headers already handle it.

Things to keep in mind on a microcontroller:
- Exceptions and RTTI are **off** by default (`CONFIG_COMPILER_CXX_EXCEPTIONS`, `CONFIG_COMPILER_CXX_RTTI`). Write code that doesn't throw.
- `new`/`malloc` use the normal heap, which may land in PSRAM. Use `heap_caps_malloc(size, MALLOC_CAP_...)` when it matters where memory goes (fast internal RAM, PSRAM, DMA-capable).
- Use `std::printf` / `ESP_LOGI(...)` rather than `iostream`, which costs a lot of flash.

---

## 4. sdkconfig: configuring ESP-IDF

All ESP-IDF settings (CPU speed, PSRAM, flash size, Wi-Fi buffers, task cores...) are `CONFIG_*` options. There are three files involved:

| File | What it is | Committed? |
|---|---|---|
| `sdkconfig.defaults` | **Our** choices: only options that differ from ESP-IDF's defaults, with comments | Yes |
| `sdkconfig` | The **full** resolved config (thousands of lines), generated from ESP-IDF defaults + `sdkconfig.defaults` | No (in `.gitignore`) |
| `sdkconfig.old` | Backup of the previous `sdkconfig` | No |

`sdkconfig.defaults` is the source of truth. `sdkconfig` is generated **only when it doesn't exist yet**. After that, ESP-IDF uses the existing `sdkconfig` and ignores later edits to `sdkconfig.defaults`.

### Changing a setting (the normal workflow)

1. Find the option. Run `idf.py menuconfig` (a text menu; `/` searches, `?` shows help and the option's `CONFIG_` name), or look it up in the ESP-IDF docs' Kconfig reference.
2. Add it to `sdkconfig.defaults` with a comment saying why:
   ```
   # Wi-Fi task on core 0 so core 1 is free for decoding
   CONFIG_ESP_WIFI_TASK_PINNED_TO_CORE_0=y
   ```
3. Regenerate `sdkconfig` so the change takes effect:
   ```powershell
   Remove-Item sdkconfig
   idf.py reconfigure
   ```
4. Check it landed: `Select-String '^CONFIG_ESP_WIFI_TASK' sdkconfig`. An option name ESP-IDF doesn't recognise is silently dropped, so always check.

Boolean options are written `CONFIG_X=y` to turn on and `# CONFIG_X is not set` to turn off. Strings are quoted, numbers aren't.

### Quick experiments
`idf.py menuconfig` edits `sdkconfig` directly, which is handy to try something. But the change is lost the next time `sdkconfig` is regenerated. If you keep it, copy the option into `sdkconfig.defaults`. `idf.py save-defconfig` can write a minimal defaults file from your current `sdkconfig`, but it **overwrites** `sdkconfig.defaults` and drops our comments, so use it to look, not to save.

### What we set today (see `sdkconfig.defaults`)
| Option | Why |
|---|---|
| `IDF_TARGET="esp32s3"` | Chip |
| `ESPTOOLPY_FLASHSIZE_16MB`, `FLASHMODE_QIO`, `FLASHFREQ_80M` | N16R8 flash: 16 MB, quad I/O. (`sdkconfig` will still show `ESPTOOLPY_FLASHMODE="dio"`; that's normal: the image header says DIO and the bootloader switches to QIO.) |
| `SPIRAM`, `SPIRAM_MODE_OCT`, `SPIRAM_SPEED_80M` | N16R8 PSRAM: 8 MB **octal** at 80 MHz. Octal PSRAM uses GPIO 35-37, so don't wire anything to those pins. |
| `ESP_DEFAULT_CPU_FREQ_MHZ_240` | Full CPU speed (default is 160) |
| `COMPILER_OPTIMIZATION_PERF` | `-O2` instead of the default `-Og` (debug-friendly) |
| `PARTITION_TABLE_CUSTOM` + `partitions.csv` | Bigger app partition, see section 5 |

---

## 5. Partition table (flash layout)

Flash is split into partitions, defined in `partitions.csv`:

```
# Name,   Type, SubType, Offset,  Size
nvs,      data, nvs,     0x9000,  0x6000   # key-value storage (Wi-Fi credentials, paired host...)
phy_init, data, phy,     0xf000,  0x1000   # radio calibration
factory,  app,  factory, 0x10000, 2M       # the firmware image
frames,   data, 0x40,    ,        8M       # decode-benchmark test frames (section 9)
```

- **Type** `app` holds firmware; `data` holds anything else. **SubType** `nvs` and `phy` are known to ESP-IDF; `0x40`-`0xFE` are free for your own data.
- Leave **Offset** empty and ESP-IDF places the partition right after the previous one (apps get aligned to 64 KB).
- Code finds a partition by type, subtype and name: `esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "frames")`, then `esp_partition_read(...)`.

Keeping large test data in its own partition instead of compiling it into the app means the ~6 MB only gets written when it changes (section 8). The app partition is 2 MB; ESP-IDF's default 1 MB fills up fast once Wi-Fi and lwIP are added. If `idf.py build` fails with "app partition is too small", raise `factory` here. After changing the table, use a full `idf.py flash` (it writes the table too).

---

## 6. The `shared/` component

`shared/include/` holds headers used by both the host and the firmware, such as `protocol.hpp` (packet format, ports, FEC). It's wired in two ways:

- **Host:** the root `CMakeLists.txt` does `include_directories(shared/include)`.
- **Firmware:** `firmware/CMakeLists.txt` lists `../shared` in `EXTRA_COMPONENT_DIRS`. Inside, `shared/CMakeLists.txt` registers it as an ESP-IDF component named `shared`, guarded by `if(ESP_PLATFORM)` so it's ignored outside ESP-IDF.

To use it from firmware code: add `shared` to the component's `REQUIRES`, then `#include "protocol.hpp"` (`main.cpp` already does).

### One header, two sides: `BITSTREAM_BUILD_HOST` / `BITSTREAM_BUILD_ESP32`
Each side defines a macro telling shared headers which world they're compiled in:

| Side | Macro | Defined in |
|---|---|---|
| Host | `BITSTREAM_BUILD_HOST` | `host/CMakeLists.txt` |
| Firmware | `BITSTREAM_BUILD_ESP32` | `shared/CMakeLists.txt` (`target_compile_definitions(... INTERFACE ...)`, so every component that `REQUIRES shared` gets it) |

A header keeps the common parts (types, constants, structs) unguarded and puts side-specific code behind the macro:

```cpp
struct FrameInfo { uint16_t width, height; };   // common: both sides see the same type

#if defined(BITSTREAM_BUILD_HOST)
#include <string>
std::string describe(const FrameInfo& f);      // host-only helper
#endif

#if defined(BITSTREAM_BUILD_ESP32)
bool decode_into(const FrameInfo& f, uint8_t* framebuffer); // ESP-only
#endif
```

Rules that keep a shared header compiling on both sides:
- Standard C++ only in the common part: `<cstdint>`, `<cstddef>`, `<utility>`... No Windows, Asio or ESP-IDF headers outside a guarded block.
- **No exceptions or RTTI** in code the ESP compiles (both are off in ESP-IDF). `throw` is fine inside a `BITSTREAM_BUILD_HOST` block.
- **Warning-free under `-Wall -Wextra`**, since ESP-IDF builds with `-Werror`. The host compiler (MSVC) won't flag everything GCC does.
- Fixed-size types (`uint16_t`, `uint32_t`) and `#pragma pack` for anything that goes over the wire or into a shared struct. `size_t` and pointers are 64-bit on the PC but 32-bit on the ESP, so a struct containing them has a different layout on each side.

Today `shared/include/` holds one header, `protocol.hpp`, and it compiles cleanly with the ESP32-S3 compiler and ESP-IDF's warning flags. To check a new shared header the same way without a full build:

```powershell
# from the repo root, in an ESP-IDF shell
'#include "my_header.hpp"' | xtensa-esp32s3-elf-g++ -std=gnu++26 -fno-exceptions -fno-rtti -Wall -Wextra -Werror -DBITSTREAM_BUILD_ESP32 -Ishared/include -fsyntax-only -x c++ -
```

---

## 7. Adding packages (Espressif Component Registry)

Third-party code comes from the [Espressif Component Registry](https://components.espressif.com) through the **component manager**, which is built into `idf.py`. It's ESP-IDF's package manager.

### Add a package
```powershell
idf.py add-dependency "espressif/esp_new_jpeg^1.0.2"
```
This adds the package to `main/idf_component.yml` (the component's manifest; it creates the file if missing). Add it to the component that actually uses it: `idf.py add-dependency --component decode_bench "espressif/esp_new_jpeg^1.0.2"` writes `components/decode_bench/idf_component.yml`. You can also edit the manifest by hand:

```yaml
dependencies:
  idf:
    version: ">=6.0.0"                 # ESP-IDF versions this project supports
  espressif/esp_new_jpeg: "^1.0.2"     # name: version range
```

The generated manifest comes with a block of commented examples; delete them and keep a comment per dependency saying what it's for.

Version ranges: `"^1.0.2"` means any 1.x from 1.0.2 up (no 2.0); `"~1.0.2"` means 1.0.x only; `"1.0.2"` means exactly that version.

**No `REQUIRES` edit needed:** packages listed in a component's `idf_component.yml` are automatically added to that component's requirements. In code, just `#include "esp_jpeg_dec.h"`.

### What happens on the next build/reconfigure
1. The manager resolves the versions and writes **`dependencies.lock`** in `firmware/`, recording the exact version and hash of everything it picked.
2. It downloads the packages into **`managed_components/<namespace>__<name>/`** (here `managed_components/espressif__esp_new_jpeg/`).

| File / directory | Committed? | Why |
|---|---|---|
| `<component>/idf_component.yml` | Yes | What that component depends on |
| `dependencies.lock` | Yes | Exact versions, so every checkout builds the same thing |
| `managed_components/` | No (in `.gitignore`) | Downloaded again automatically from the lock file |

Never edit files inside `managed_components/`; they get overwritten. To change a package's code, copy it into `firmware/components/` (a local component wins over a managed one with the same name) and edit it there.

### Update, remove, inspect
```powershell
idf.py update-dependencies        # re-resolve within the version ranges, rewrite dependencies.lock
# remove: delete the line from idf_component.yml, then:
idf.py reconfigure
```
The registry page of each package has its README, API, supported chips and changelog. The downloaded copy in `managed_components/` has the same README, plus usually a `test_app/` or `examples/` folder, which is the quickest way to see how the API is meant to be used.

### Packages in use
| Package | Version | What for |
|---|---|---|
| [`espressif/esp_new_jpeg`](https://components.espressif.com/components/espressif/esp_new_jpeg) | 1.0.2 | Baseline JPEG decoder, SIMD-optimised for the S3. Shipped as a precompiled library (`lib/esp32s3/libesp_new_jpeg.a`), so its source isn't available. API: `esp_jpeg_dec.h`, one handle per decoder (`jpeg_dec_open` / `jpeg_dec_process` / `jpeg_dec_close`). Output buffers must be 16-byte aligned (`jpeg_calloc_align`). Restart markers are supported; progressive JPEG is not. |

---

## 8. Building, flashing and the serial monitor

All commands run from `firmware/` in an ESP-IDF shell (section 1).

### Build
```powershell
idf.py build
```
The first build compiles all of ESP-IDF and takes a few minutes; after that only changed files rebuild. The end of the output shows the app size against the partition (`Smallest app partition is 0x200000 bytes. ... (88%) free`) and the exact `esptool` command `idf.py flash` will run.

Compiler warnings in ESP-IDF builds are errors (`-Werror`), so the build must be warning-free.

**Reading build errors:** search the output for `error:`. The most common one when adding code:
```
main.cpp:5:10: fatal error: esp_flash.h: No such file or directory
Compilation failed because main.cpp (in "main" component) includes esp_flash.h, provided by spi_flash component(s).
```
ESP-IDF names the component that provides the header; add it to that component's `REQUIRES` (section 2). The full log of the last build is in `build/log/`.

Starting over: `idf.py fullclean` deletes the build directory (needed rarely, e.g. after moving the project or when CMake caches something stale). The target chip comes from `sdkconfig.defaults`, so `idf.py set-target` is never needed here (and would wipe `sdkconfig`).

### Flash
```powershell
idf.py -p COM3 flash            # bootloader + partition table + app + every partition image (bench/frames.bin)
idf.py -p COM3 app-flash        # app only: the quick one while iterating on code
idf.py -p COM3 -b 2000000 flash # faster upload (default 460800 baud); drop back if it fails
```
The board resets into the bootloader on its own (the USB-serial chip's DTR/RTS lines drive BOOT/EN). If flashing can't connect: hold **BOOT**, tap **RESET** (EN), release **BOOT**, try again. If COM3 is missing, check Device Manager; the board uses a CH343 USB-serial chip, which needs WCH's driver on some Windows installs.

### Monitor
```powershell
idf.py -p COM3 monitor          # serial console; Ctrl+] to quit
idf.py -p COM3 flash monitor    # flash, then open the monitor straight away
```
The monitor resets the board when it opens, so you see output from boot. It also decodes crash backtraces into file:line using the build's ELF file, which is why it's worth using over a generic serial terminal. A COM port can only be open in one program at a time: close the monitor before flashing.

---

## 9. JPEG decode benchmark (`components/decode_bench`)

Measures how fast `esp_new_jpeg` decodes real 800x480 host frames, on one core and split across both cores. Background and motivation: `docs/restart_markers.md`.

### What it measures
The benchmark makes two passes over all frames: first with the JPEG input in PSRAM, then with it copied to internal RAM (the copy isn't timed). The output always goes to a framebuffer in PSRAM; 768 KB doesn't fit internally. The chip temperature (built-in sensor) is printed per frame and per pass. A full run takes ~12 minutes.

In each pass, for every test frame (decoding to RGB565, each measurement the median of 3 runs):
1. **One core:** whole-frame decode on core 0 and on core 1, for the host's JPEG as-is (`plain`) and for the same frame with restart markers (`rst`). The difference is what restart markers cost the decoder.
2. **Two cores:** the `rst` frame cut at every 16-px block row (16/464 ... 464/16) into two standalone JPEGs. Core 0 decodes the top slice, core 1 the bottom one, both started at the same moment. Records each core's time and the wall time (first start to last finish). Every split's output is compared byte-for-byte with the whole-frame decode.
3. **Output modes:** for one core (`plain`, core 0) and for the 50/50 and 40/60 splits, each way of getting the pixels into the PSRAM framebuffer:

   | Output | How |
   |---|---|
   | `psram` | The decoder writes straight into the framebuffer (what 1 and 2 use) |
   | `sram` | Block mode: 16-row strips into internal RAM, never copied out. Not a usable image; the ceiling, decoding with no PSRAM writes |
   | `sram+cpu` | Block mode, each strip copied to the framebuffer with `memcpy` by the decoding core |
   | `sram+dma` | Block mode, two strips per core used in turns; GDMA copies one into the framebuffer while the core decodes the next |

   The timed span includes waiting for the last DMA copy to land. `sram+cpu` and `sram+dma` outputs are compared byte-for-byte with the whole-frame decode too.

How the code is organised:
| File | Role |
|---|---|
| `frame_store.*` | Reads the packed frames from the `frames` partition |
| `jpeg_slice.*` | Indexes block rows by their restart markers and cuts standalone slice JPEGs (byte copying only, no decoding) |
| `decode_bench.cpp` | Two decoders (whole-image and block mode) + one pinned FreeRTOS task + two strip buffers + one GDMA channel per core; the timing loops; output |

Each core's task blocks on a task notification, decodes the job it's given, timestamps it with `esp_timer_get_time()` and sets its bit in an event group. The main task builds the slices (not timed), wakes both tasks back to back and waits for both bits.

**Block mode + DMA, how it fits together.** A decoder opened with `block_enable = true` returns one block row (16 rows at 4:2:0, 800 x 16 x 2 = 25.6 KB) per `jpeg_dec_process` call; `jpeg_dec_get_process_count` says how many calls a frame takes. `io.outbuf` may point at a different buffer on each call, which is what makes ping-ponging two strips work. Each strip has a binary semaphore that is "given" while the strip is free: the core takes it before decoding into the strip, and `esp_async_memcpy`'s completion callback (an ISR) gives it back once GDMA has copied the strip to PSRAM. Constraints: strips must be DMA-capable internal RAM (`MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA`), and PSRAM destinations and sizes cache-line aligned (64 B with the E2 caches); 25,600-byte strips at row offsets of a 64-byte-aligned framebuffer meet that. The driver does the cache write-back/invalidate itself. The component needs `esp_driver_dma` in `PRIV_REQUIRES`.

### Test frames
`bench/frames/<game>/q<Q>/frame_N.jpg` are frames from the real host, captured byte-for-byte off the wire at fixed quality. To capture new ones (the screen content is what gets captured, so put the content fullscreen first):

```powershell
python tests/ports.py --save firmware/bench/frames/<game>/q75 --save-every 2   # terminal 1, from the repo root
build/host/BitStreamer-S3-Host.exe -f 30 -b 0 -max-q 75                      # terminal 2: -b 0 = fixed quality
```
Stop both after a few frames. Check the frames aren't identical (a paused video gives the same file over and over) and that they show what you meant to capture.

### Packing and flashing the frames
```powershell
python tools/pack_frames.py        # -> bench/frames.bin (plain + restart-marker version of every frame)
idf.py -p COM3 flash               # writes app + partition table + frames.bin
```
`pack_frames.py` needs libjpeg-turbo's `jpegtran` to add the restart markers (lossless, offline, only on the PC). It defaults to `D:\Working\C++\Libraries\libjpeg-turbo\build\Release\jpegtran-static.exe`; use `--jpegtran PATH` or the `JPEGTRAN` environment variable elsewhere. Re-run it and `idf.py flash` whenever frames change. For code-only changes, `idf.py app-flash` is enough and much faster.

### Output
Readable per-frame lines and a per-quality summary at the end, plus machine-readable rows prefixed `CSV,` (one header row per table) for analysis on the PC:
```
CSV,single,mem,frame,quality,kb,version,core,us
CSV,single_out,mem,frame,quality,kb,output,us
CSV,split,mem,frame,quality,top_px,bottom_px,output,core0_us,core1_us,wall_us,start_gap_us,pixels_match
```
`mem` is where the JPEG input was (`psram` / `internal`). `output` is the output mode (table above); splits other than 50/50 and 40/60 only run with `psram`. `start_gap_us` is how far apart the two cores started (should be a few µs). `pixels_match` is 1 when the two slices together are byte-identical to the whole-frame decode (always 0 for `sram`, which writes no image).

### Pitfall: waking tasks on your own core
`app_main` runs on core 0 at low priority. Waking a higher-priority task pinned to core 0 (`xTaskNotifyGive`) preempts the caller immediately, so the next line only runs after that task blocks again. The first version of this benchmark woke core 0's decoder before core 1's, so the two decodes ran one after the other: wall time = core 0 + core 1, and no speed-up at all. Wake tasks on the *other* core first (or wake both through one event-group bit), and record start timestamps so overlap can be verified rather than assumed.

---

## 10. Tuning experiments: overlays, linker fragments, custom options

Techniques used to tune the decoder (results: `docs/esp32s3_decode_tuning.md`). Each is general-purpose.

### Your own menuconfig options (`Kconfig.projbuild`)
A component can add options to `idf.py menuconfig` with a `Kconfig.projbuild` file. `components/decode_bench/Kconfig.projbuild` adds a "BitStream decode benchmark" menu:

```
menu "BitStream decode benchmark"
    config BENCH_QUICK
        bool "Quick mode"
        default n
        help
            Only time whole-frame decode and the 50/50 and 40/60 splits ...
endmenu
```

The option becomes `CONFIG_BENCH_QUICK` everywhere: in code (`#include "sdkconfig.h"`, then `#if CONFIG_BENCH_QUICK`), in `sdkconfig.defaults`, and in linker fragments. A `bool` that's off is simply not defined, so test it with `#if`, not `#if ... == 1`.

### Where code lives: linker fragments (`.lf`)
By default code runs from flash through the instruction cache. Code that must be fast (or must run while flash is busy) can be placed in internal IRAM with a linker fragment, listed in the component's `LDFRAGMENTS`:

```cmake
idf_component_register(... LDFRAGMENTS "esp_new_jpeg_iram.lf")
```
```
[mapping:esp_new_jpeg_iram]
archive: libesp_new_jpeg.a          # a library (also works for prebuilt .a files from the registry)
entries:
    if BENCH_DECODER_IN_IRAM = y:   # Kconfig conditions are allowed
        * (noflash)                 # all its objects: code -> IRAM, constants -> DRAM
    else:
        * (default)
```

`entries` can also name one object (`jpeg_dec_process (noflash)`) or one function (`my_file:my_func (noflash)`). For your own functions, the attribute `IRAM_ATTR` on the function does the same without a fragment.

**Always verify** in the link map (`build/bitstream_firmware.map`): search for the function name. Addresses `0x4037....`-`0x403D....` are IRAM, `0x42......` is flash. At runtime, `esp_ptr_in_iram(ptr)` from `esp_memory_utils.h` tells you the same. IRAM is internal RAM taken from the heap, so watch `heap_caps_get_free_size(MALLOC_CAP_INTERNAL)`.

### Trying configurations side by side: overlays + separate build dirs
To compare settings without touching `sdkconfig.defaults`, keep each change as a small overlay file (`bench/configs/*.defaults`) and build each combination in its own directory with its own `sdkconfig`:

```powershell
idf.py -B build-e2 -D SDKCONFIG=build-e2/sdkconfig `
       -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;bench/configs/quick.defaults;bench/configs/iram.defaults;bench/configs/cache.defaults" `
       -p COM3 app-flash
idf.py -B build-e2 -p COM3 monitor
```

- `SDKCONFIG_DEFAULTS` takes a `;`-separated list; later files override earlier ones.
- `-D SDKCONFIG=...` keeps the generated config inside that build directory, so the main `firmware/sdkconfig` isn't touched.
- `build-*/` directories are git-ignored. Delete one to start that experiment from scratch.
- Every later command for that variant needs the same `-B`. `app-flash` only rewrites the app, so the `frames` partition stays.

Once an experiment wins, move its options into `sdkconfig.defaults` (with a comment saying why) and regenerate (section 4).

Some options only build in specific combinations: 120 MHz PSRAM on the S3, for example, forces 120 MHz flash, and the build fails with `MSPI_TIMING_..._MODULE_CLK_80M... undeclared` otherwise. When an option is marked "READ DOCS FIRST" in menuconfig, read its help (`?`) before trying it.

---

## 11. Network benchmarks (Wi-Fi)

Two more benchmarks, chosen in `idf.py menuconfig` > "BitStream app" (`main/Kconfig.projbuild`) or by an overlay: the **UDP receive benchmark** (`components/net_bench`, raw throughput and CPU cost) and the **stream benchmark** (`stream_bench_run()` in `components/decode_bench`, the whole receive + repair + decode path). Results: [`docs/benchmarks_esp32s3.md`](../docs/benchmarks_esp32s3.md#over-wi-fi-2026-11-02).

### Wi-Fi credentials
Never in code and never committed. Create `bench/configs/wifi.local.defaults` (the `*.local.defaults` pattern is git-ignored):
```
CONFIG_BENCH_WIFI_SSID="your network"
CONFIG_BENCH_WIFI_PASSWORD="your password"
```
and pass it last in `SDKCONFIG_DEFAULTS`. To switch networks, edit the file, delete that build directory's `sdkconfig` and rebuild (defaults only apply when `sdkconfig` is generated), or change "BitStream network benchmark" in menuconfig. The ESP's 2.4 GHz radio can't join 5 GHz-only networks. The PC must be on the same network: the PC tools send straight to the IP the ESP prints.

On a network with several APs the ESP joins the strongest; if that AP gives no DHCP lease within 8 s it tries the next strongest, up to 4. For a network that won't lease to it, `CONFIG_BENCH_WIFI_STATIC_IP`, `CONFIG_BENCH_WIFI_GATEWAY` and `CONFIG_BENCH_WIFI_NETMASK` (same file) set a fixed address instead; check it's free first (ping it and look in `arp -a`). A network that filters unknown devices drops traffic to a fixed IP too (campus Wi-Fi, 2026-11-10).

### UDP receive benchmark
```powershell
idf.py -B build-net -D SDKCONFIG=build-net/sdkconfig `
       -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;bench/configs/net.defaults;bench/configs/wifi.local.defaults" `
       -p COM3 app-flash monitor
python tests/udp_blast.py --ip <ESP IP>            # second terminal: 5..50 Mbps, 10 s per step
```
The ESP prints a line per second and a summary per rate step: received Mbps, loss (from sequence numbers), reordering, CPU load per core (from the idle tasks' run time, `CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS`) and RSSI.

### Stream benchmark
```powershell
idf.py -B build-stream -D SDKCONFIG=build-stream/sdkconfig `
       -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;bench/configs/iram.defaults;bench/configs/cache.defaults;bench/configs/net.defaults;bench/configs/stream.defaults;bench/configs/wifi.local.defaults" `
       -p COM3 app-flash monitor
python tests/stream_replay.py --ip <ESP IP>        # second terminal: 4 games x Q60/Q75, 15 s each, capped at 13.5 Mbps
```
It needs the `frames` partition (section 9) for its start-up calibration: one stored frame decoded with Wi-Fi off and on, to compare with the decode benchmark. `stream_replay.py` sends the stored frames exactly like the host (chunks, parity, pacing), with restart markers added by `jpegtran`; `--mbps`, `--fps`, `--pace`, `--qualities`, `--games`, `--no-fec` change the test; `--modes decode,rx,core1` plays each game in several ESP modes back to back: `rx` receives and repairs without decoding, `core1` decodes on core 1 only (core 0 only receives). Alternating `decode,rx` separates losses caused by decoding from losses on the link, even when the link drifts.

**Live host:** the same firmware decodes the real host's stream. Reset the ESP (it switches to live mode until a replay phase packet arrives: no CRC check, phase name `live`) and run `build\host\BitStreamer-S3-Host.exe -i <ESP IP> -f 30`. The host needs Quick Sync's restart markers (it prints `Restart markers: 29 per frame` at 800x480, or a warning). Besides the replay's numbers the ESP prints, per second and per phase, chunks lost, the longest run of consecutive lost chunks in a frame (bursts: buffers overflowing; scattered: the air), the longest gap between packets of one frame, and RSSI. For Wi-Fi/lwIP buffers in internal RAM, build without `iram.defaults` and add `bench/configs/stream_wifi_internal.defaults` after `stream.defaults` (own build directory). A phase packet before each game tells the ESP the phase name and the frames' CRCs, so it checks every frame it decodes. The ESP prints a line per second and a `PHASE` summary per game: received / decoded fps, decode time, split, repaired chunks, lost and skipped frames, CPU load, CRC errors.

**Live benchmark with gameplay clips:** `tests/live_bench.py` runs the whole loop per host configuration: resets the ESP and logs its serial output, starts the host with the configuration's arguments, plays the clips fullscreen (`tests/clip_player.py`), then stops the host; `tests/live_report.py` turns the logs into per-clip and summary tables.
```powershell
python tests/live_bench.py --ip <ESP IP> --serial COM3 nocap="-min-q 20" fkb40="-min-q 20 -fkb 40"   # ~17 min per configuration (16 clips by default)
python tests/live_report.py tests/results/<run folder>
python tests/live_bench.py --ip 127.0.0.1 nocap="-min-q 20" fkb40="-min-q 20 -fkb 40"                # host only: quality and size per setting
```
Clips live in `tests/clips/<name>/clip60s.mp4` and results in `tests/results/` (both git-ignored); `tests/make_clips.py` rebuilds the clips from their YouTube sources (needs `yt-dlp` and ffmpeg). Keep the PC untouched while it runs (the player window stays on top and the host captures the primary monitor; the script keeps the display from turning off, since capture fails on the lock screen), and the ESP on a cable that won't drop out: a serial error is written into the ESP log and that pass loses its ESP numbers. Not on the PC's own Windows hotspot: it delivers frames in clumps (see the ESP benchmarks).

### Internal RAM: the constraint
Decoder code in IRAM, caches, 4 strip buffers (102 KB) and Wi-Fi (~70 KB) only just fit; the stream build leaves ~14 KB. Things that made it fit (all in `stream.defaults` or the code), in order of value: D-cache 32 KB instead of 64 (no decode cost with strips + DMA), only the strip decoders opened, the receive/controller task stacks in PSRAM (`xTaskCreatePinnedToCoreWithCaps(..., MALLOC_CAP_SPIRAM)`), lwIP's code in flash, Wi-Fi/lwIP dynamic buffers in PSRAM (`CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP`). Watch the `internal RAM free` lines at start-up after any change.

### Pitfalls met here
- **Check every task creation.** Out of internal RAM, `xTaskCreate*` returns `pdFAIL` and leaves the handle `NULL`; the first `xTaskNotifyGive` on it then asserts (`xTaskGenericNotify ... (xTaskToNotify)`) and the board reboots in a loop.
- **Waking workers from either core:** `run()` wakes the worker on the *other* core first (section 9's pitfall, generalised). Called from core 1, the old core-1-first order made the halves decode one after the other.
- **Sequence restarts:** a sender that restarts its frame numbers looks like late packets of old frames; treat a jump of more than a few dozen frames backwards as a restart.
- **`CONFIG_ESP_WIFI_RX_BA_WIN` must be at most 2 x `CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM`**, or `wifi_init.c` fails to build with an `#error`.
- **ESP-IDF 6 renamed the bandwidth constants:** `WIFI_BW20` / `WIFI_BW40`, not `WIFI_BW_HT20` / `WIFI_BW_HT40`. `esp_wifi_get_bandwidth` reports the configured bandwidth, not what the AP agreed to; the `wifi:connected ... BW20` log line shows the real one.
- **Flashing while a serial monitor holds the port** fails with "port is busy"; close the monitor first. If Windows says "a device attached to the system is not functioning", unplug and replug the board.
