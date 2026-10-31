#include "decode_bench.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>

#include "driver/temperature_sensor.h"
#include "esp_heap_caps.h"
#include "esp_jpeg_dec.h"
#include "esp_jpeg_version.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "frame_store.hpp"
#include "jpeg_slice.hpp"

namespace {
constexpr int WIDTH = 800, HEIGHT = 480, BYTES_PER_PIXEL = 2; // RGB565, what the panel takes
constexpr size_t FRAME_BYTES = WIDTH * HEIGHT * BYTES_PER_PIXEL;
constexpr size_t JPEG_CAP = 256 * 1024; // largest test frame is ~135 KB
constexpr size_t SLICE_SLACK = 4096;    // a slice pair = the frame's data + one extra header + alignment
constexpr int REPS = 3;                 // each measurement is repeated; the median is reported
constexpr int QUALITIES[] = {60, 75, 90};
constexpr int MAX_ROWS = 64;
#if CONFIG_BENCH_QUICK
constexpr bool QUICK = true;  // only the 50/50 and 40/60 splits, PSRAM input only
#else
constexpr bool QUICK = false;
#endif

// Where the JPEG being decoded lives. The output (a 768 KB framebuffer) is always in PSRAM.
enum class InputMem { Psram, Internal };
const char* mem_name(InputMem m) { return m == InputMem::Psram ? "psram" : "internal"; }

// One decoder per core. Pinned task waits for a job, decodes it, timestamps, signals done.
struct Worker {
    int core = 0;
    jpeg_dec_handle_t decoder = nullptr;
    TaskHandle_t task = nullptr;
    const uint8_t* in = nullptr;
    size_t in_len = 0;
    uint8_t* out = nullptr;
    int64_t start_us = 0, end_us = 0;
    jpeg_error_t err = JPEG_ERR_OK;
    uint16_t width = 0, height = 0;
    int64_t us() const { return this->end_us - this->start_us; }
};

EventGroupHandle_t done_bits;
std::array<Worker, 2> workers;
temperature_sensor_handle_t temp_sensor = nullptr;

void worker_task(void* arg) {
    auto* w = static_cast<Worker*>(arg);
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        jpeg_dec_io_t io = {};
        jpeg_dec_header_info_t info = {};
        io.inbuf = const_cast<uint8_t*>(w->in);
        io.inbuf_len = static_cast<int>(w->in_len);

        // Timed: header parse + full decode to RGB565, i.e. everything a receiver does per frame/slice
        w->start_us = esp_timer_get_time();
        w->err = jpeg_dec_parse_header(w->decoder, &io, &info);
        if (w->err == JPEG_ERR_OK) {
            io.outbuf = w->out;
            w->err = jpeg_dec_process(w->decoder, &io);
        }
        w->end_us = esp_timer_get_time();

        w->width = info.width;
        w->height = info.height;
        xEventGroupSetBits(done_bits, BIT(w->core));
    }
}

// Starts the given cores' jobs and waits until all are done.
// Core 1's worker is woken first: this function runs on core 0 at a lower priority than the workers, so waking
// core 0's worker preempts it on the spot, and anything after that call only runs once core 0's decode is done.
void run(bool core0, bool core1) {
    const EventBits_t wanted = (core0 ? BIT(0) : 0) | (core1 ? BIT(1) : 0);
    xEventGroupClearBits(done_bits, BIT(0) | BIT(1));
    if (core1) xTaskNotifyGive(workers[1].task);
    if (core0) xTaskNotifyGive(workers[0].task);
    xEventGroupWaitBits(done_bits, wanted, pdTRUE, pdTRUE, portMAX_DELAY);
}

int64_t median(std::array<int64_t, REPS> v) {
    std::sort(v.begin(), v.end());
    return v[REPS / 2];
}

double fps(int64_t us) { return us > 0 ? 1e6 / us : 0.0; }

int quality_index(int q) {
    for (int i = 0; i < 3; i++) {
        if (QUALITIES[i] == q) return i;
    }
    return -1;
}

float chip_celsius() {
    float c = 0;
    return temp_sensor && temperature_sensor_get_celsius(temp_sensor, &c) == ESP_OK ? c : -1000.0f;
}

uint8_t* alloc_buffer(size_t size, uint32_t caps) {
    return static_cast<uint8_t*>(heap_caps_aligned_calloc(16, 1, size, caps)); // decoder output must be 16-byte aligned
}

// Single-core decode of `jpeg` on `core`, REPS times; returns the median time (-1 on error)
int64_t time_single(int core, const uint8_t* jpeg, size_t len, uint8_t* out) {
    std::array<int64_t, REPS> t{};
    Worker& w = workers[core];
    for (int r = 0; r < REPS; r++) {
        w.in = jpeg;
        w.in_len = len;
        w.out = out;
        run(core == 0, core == 1);
        if (w.err != JPEG_ERR_OK || w.width != WIDTH || w.height != HEIGHT) {
            std::printf("[bench] decode failed on core %d: err %d, %ux%u\n", core, w.err, w.width, w.height);
            return -1;
        }
        t[r] = w.us();
    }
    return median(t);
}

struct Buffers {
    uint8_t* plain;       // PSRAM: the frame as read from flash
    uint8_t* rst;         // PSRAM: the restart-marker version
    uint8_t* slices;      // PSRAM: top + bottom slice, back to back
    uint8_t* internal;    // internal RAM: decode input for InputMem::Internal (one frame or one slice pair)
    size_t internal_cap;
    uint8_t* framebuffer; // PSRAM: decode output
    uint8_t* reference;   // PSRAM: whole-frame decode of the plain JPEG, to check slices against
};

// One full pass over all frames with the decoder input in `mem`
void run_pass(const FrameStore& store, Buffers& b, InputMem mem) {
    // Per-quality sums for the summary: whole-frame times and the 2-core time at every split row
    double single_sum[3][2][2] = {};  // [quality][core][plain=0 / rst=1]
    double split_sum[3][MAX_ROWS] = {};
    bool split_measured[MAX_ROWS] = {};
    int frames_per_q[3] = {};
    int rows = 0, row_height = 0;
    const float temp_start = chip_celsius();
    float temp_max = temp_start;

    std::printf("\n[bench] ===== pass: JPEG input in %s, output in PSRAM | chip %.1f C =====\n", mem_name(mem), temp_start);

    for (const BenchFrame& f : store.frames()) {
        const int qi = quality_index(f.quality);
        const size_t biggest = std::max(f.plain_len, f.rst_len);
        if (qi < 0 || biggest > JPEG_CAP || biggest + SLICE_SLACK > b.internal_cap ||
            !store.read(f.plain_off, f.plain_len, b.plain) || !store.read(f.rst_off, f.rst_len, b.rst)) {
            std::printf("[bench] skipping %s (bad entry or too big)\n", f.name);
            continue;
        }
        frames_per_q[qi]++;

        // Decoder input: the PSRAM copy, or a copy in internal RAM (copying isn't timed)
        auto input = [&](const uint8_t* src, size_t len) -> const uint8_t* {
            if (mem == InputMem::Psram) return src;
            std::memcpy(b.internal, src, len);
            return b.internal;
        };

        // 1. Whole frame on one core: plain vs. restart markers, on each core
        int64_t single[2][2];
        for (int core = 0; core < 2; core++) {
            single[core][0] = time_single(core, input(b.plain, f.plain_len), f.plain_len, b.reference);
            single[core][1] = time_single(core, input(b.rst, f.rst_len), f.rst_len, b.framebuffer);
            for (int v = 0; v < 2; v++) {
                single_sum[qi][core][v] += single[core][v];
                std::printf("CSV,single,%s,%s,%d,%.1f,%s,%d,%lld\n", mem_name(mem), f.name, f.quality,
                            (v ? f.rst_len : f.plain_len) / 1024.0, v ? "rst" : "plain", core, single[core][v]);
            }
        }
        const bool rst_identical = std::memcmp(b.framebuffer, b.reference, FRAME_BYTES) == 0;

        // 2. Split at every block row: top slice on core 0, bottom on core 1, started together
        JpegRows index;
        if (!index.parse(b.rst, f.rst_len)) {
            std::printf("[bench] %s: can't index restart markers\n", f.name);
            continue;
        }
        rows = index.rows();
        row_height = index.row_height();
        uint8_t* slice_buf = mem == InputMem::Psram ? b.slices : b.internal;
        const size_t slice_cap = mem == InputMem::Psram ? 2 * JPEG_CAP : b.internal_cap;
        int64_t best_wall = INT64_MAX, half_wall = 0;
        int best_top = 0, mismatched_splits = 0;
        for (int top_rows = 1; top_rows < rows; top_rows++) {
            if (QUICK && top_rows != rows / 2 && top_rows * row_height != 192) {
                continue; // quick mode: 50/50 and 40/60 (192/288) only
            }
            split_measured[top_rows] = true;
            // Both slices go into one buffer, the bottom one starting on a 16-byte boundary after the top one
            const size_t top_len = index.build_slice(0, top_rows, slice_buf, slice_cap);
            const size_t bottom_off = (top_len + 15) & ~size_t{15};
            const size_t bottom_len = index.build_slice(top_rows, rows - top_rows, slice_buf + bottom_off, slice_cap - bottom_off);
            const int top_px = top_rows * row_height;
            if (!top_len || !bottom_len) {
                std::printf("[bench] %s split %d: slices don't fit\n", f.name, top_px);
                break;
            }

            std::array<int64_t, REPS> wall{}, c0{}, c1{}, gap{};
            std::memset(b.framebuffer, 0, FRAME_BYTES);
            for (int r = 0; r < REPS; r++) {
                workers[0].in = slice_buf;
                workers[0].in_len = top_len;
                workers[0].out = b.framebuffer;
                workers[1].in = slice_buf + bottom_off;
                workers[1].in_len = bottom_len;
                workers[1].out = b.framebuffer + static_cast<size_t>(top_px) * WIDTH * BYTES_PER_PIXEL;
                run(true, true);
                if (workers[0].err != JPEG_ERR_OK || workers[1].err != JPEG_ERR_OK) {
                    std::printf("[bench] %s split %d: decode error %d/%d\n", f.name, top_px, workers[0].err, workers[1].err);
                    break;
                }
                c0[r] = workers[0].us();
                c1[r] = workers[1].us();
                gap[r] = workers[0].start_us - workers[1].start_us; // ~0 when both really start together
                wall[r] = std::max(workers[0].end_us, workers[1].end_us) - std::min(workers[0].start_us, workers[1].start_us);
            }
            // Report the run with the median wall time (keeps that run's per-core times together)
            int pick = 0;
            const int64_t med = median(wall);
            while (wall[pick] != med) pick++;
            const bool match = std::memcmp(b.framebuffer, b.reference, FRAME_BYTES) == 0;
            mismatched_splits += !match;

            split_sum[qi][top_rows] += med;
            if (med < best_wall) {
                best_wall = med;
                best_top = top_px;
            }
            if (top_px == HEIGHT / 2) half_wall = med;
            std::printf("CSV,split,%s,%s,%d,%d,%d,%lld,%lld,%lld,%lld,%d\n", mem_name(mem), f.name, f.quality, top_px,
                        HEIGHT - top_px, c0[pick], c1[pick], med, gap[pick], match);
        }

        const float temp = chip_celsius();
        temp_max = std::max(temp_max, temp);
        std::printf("[bench] %-22s %5.1f KB | 1 core %5.1f ms (%4.1f fps), restart markers %+5.1f%%%s | "
                    "2 cores: 50/50 %5.1f ms (%4.1f fps), best %5.1f ms (%4.1f fps) at %d/%d%s | %.1f C\n",
                    f.name, f.plain_len / 1024.0, single[0][0] / 1000.0, fps(single[0][0]),
                    100.0 * (single[0][1] - single[0][0]) / single[0][0], rst_identical ? "" : " (PIXELS DIFFER)",
                    half_wall / 1000.0, fps(half_wall), best_wall / 1000.0, fps(best_wall), best_top, HEIGHT - best_top,
                    mismatched_splits ? " (SOME SPLITS DIFFER)" : "", temp);
    }

    // Summary: averages per quality, and the split that's fastest on average
    std::printf("[bench] ===== summary, input in %s (averages over the frames of each quality) | chip %.1f C at start, %.1f C max =====\n",
                mem_name(mem), temp_start, temp_max);
    for (int qi = 0; qi < 3; qi++) {
        const int n = frames_per_q[qi];
        if (!n) continue;
        int best = rows / 2;
        for (int t = 1; t < rows; t++) {
            if (split_measured[t] && split_sum[qi][t] < split_sum[qi][best]) best = t;
        }
        const double c0p = single_sum[qi][0][0] / n, c1p = single_sum[qi][1][0] / n;
        const double c0r = single_sum[qi][0][1] / n;
        const double half = split_sum[qi][rows / 2] / n, bestw = split_sum[qi][best] / n;
        std::printf("[bench] Q%d (%d frames): 1 core %.1f ms (%.1f fps) [core1 %.1f ms, restart markers %+.1f%%] | "
                    "2 cores 50/50 %.1f ms (%.1f fps) | best avg split %d/%d: %.1f ms (%.1f fps)\n",
                    QUALITIES[qi], n, c0p / 1000, 1e6 / c0p, c1p / 1000, 100 * (c0r - c0p) / c0p,
                    half / 1000, 1e6 / half, best * row_height, HEIGHT - best * row_height, bestw / 1000, 1e6 / bestw);
    }
}
}

void decode_bench_run() {
    std::printf("\n[bench] esp_new_jpeg %s | CPU %d MHz | %dx%d -> RGB565_LE | median of %d runs%s\n",
                esp_jpeg_get_version(), CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ, WIDTH, HEIGHT, REPS, QUICK ? " | QUICK mode" : "");
    // Everything that changes between tuning experiments, so each log says what it measured
    std::printf("[bench] config: I-cache %d KB / %d B lines | D-cache %d KB / %d B lines | PSRAM %d MHz | decoder code in %s\n",
                CONFIG_ESP32S3_INSTRUCTION_CACHE_SIZE / 1024, CONFIG_ESP32S3_INSTRUCTION_CACHE_LINE_SIZE,
                CONFIG_ESP32S3_DATA_CACHE_SIZE / 1024, CONFIG_ESP32S3_DATA_CACHE_LINE_SIZE, CONFIG_SPIRAM_SPEED,
                esp_ptr_in_iram(reinterpret_cast<const void*>(&jpeg_dec_process)) ? "IRAM" : "flash (via I-cache)");

    FrameStore store;
    if (!store.open()) {
        return;
    }
    size_t biggest = 0;
    for (const BenchFrame& f : store.frames()) {
        biggest = std::max({biggest, size_t{f.plain_len}, size_t{f.rst_len}});
    }
    std::printf("[bench] %u test frames, largest %.1f KB | internal RAM free %u KB (largest block %u KB)\n",
                static_cast<unsigned>(store.frames().size()), biggest / 1024.0,
                static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024));

    Buffers b = {};
    b.plain = alloc_buffer(JPEG_CAP, MALLOC_CAP_SPIRAM);
    b.rst = alloc_buffer(JPEG_CAP, MALLOC_CAP_SPIRAM);
    b.slices = alloc_buffer(2 * JPEG_CAP, MALLOC_CAP_SPIRAM);
    b.framebuffer = alloc_buffer(FRAME_BYTES, MALLOC_CAP_SPIRAM);
    b.reference = alloc_buffer(FRAME_BYTES, MALLOC_CAP_SPIRAM);
    b.internal_cap = biggest + SLICE_SLACK;
    b.internal = alloc_buffer(b.internal_cap, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!b.plain || !b.rst || !b.slices || !b.framebuffer || !b.reference || !b.internal) {
        std::printf("[bench] out of memory (internal buffer needs %u KB)\n", static_cast<unsigned>(b.internal_cap / 1024));
        return;
    }

    temperature_sensor_config_t temp_config = TEMPERATURE_SENSOR_CONFIG_DEFAULT(20, 100);
    if (temperature_sensor_install(&temp_config, &temp_sensor) != ESP_OK || temperature_sensor_enable(temp_sensor) != ESP_OK) {
        temp_sensor = nullptr; // keep going without temperatures
    }

    done_bits = xEventGroupCreate();
    jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
    config.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    for (int core = 0; core < 2; core++) {
        workers[core].core = core;
        if (jpeg_dec_open(&config, &workers[core].decoder) != JPEG_ERR_OK) {
            std::printf("[bench] jpeg_dec_open failed\n");
            return;
        }
        xTaskCreatePinnedToCore(worker_task, core == 0 ? "dec0" : "dec1", 8192, &workers[core], 10,
                                &workers[core].task, core);
    }

    std::printf("CSV,single,mem,frame,quality,kb,version,core,us\n");
    std::printf("CSV,split,mem,frame,quality,top_px,bottom_px,core0_us,core1_us,wall_us,start_gap_us,pixels_match\n");
    run_pass(store, b, InputMem::Psram);
    if (!QUICK) {
        run_pass(store, b, InputMem::Internal);
    }
    std::printf("[bench] done\n");
}
