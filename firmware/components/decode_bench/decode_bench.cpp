#include "decode_bench.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cstdio>
#include <cstring>

#include "driver/temperature_sensor.h"
#include "esp_async_memcpy.h"
#include "esp_rom_crc.h"
#include "esp_heap_caps.h"
#include "esp_jpeg_dec.h"
#include "esp_jpeg_version.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "frame_store.hpp"
#include "lwip/sockets.h"
#include "net_bench.hpp"
#include "protocol.hpp"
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
#if CONFIG_BENCH_FORMAT_PROBE
constexpr bool FORMAT_PROBE = true;  // only the output-format probe (format_probe)
#else
constexpr bool FORMAT_PROBE = false;
#endif

// Where the JPEG being decoded lives. The output (a 768 KB framebuffer) is always in PSRAM.
enum class InputMem { Psram, Internal };
const char* mem_name(InputMem m) { return m == InputMem::Psram ? "psram" : "internal"; }

// How the decoded pixels reach the PSRAM framebuffer (see docs/esp32s3_decode_tuning.md, E3):
//  Psram:    the decoder writes straight into the framebuffer (CPU writes to PSRAM, through the shared D-cache)
//  Sram:     block mode, 16-row strips into internal RAM, never copied out. Not a usable image: the ceiling,
//            decode cost with no PSRAM writes at all
//  SramCpu:  block mode, each strip copied to the framebuffer with memcpy by the decoding core
//  SramDma:  block mode, two strips per core in turns; GDMA copies one to the framebuffer while the core decodes the next
enum class Output { Psram, Sram, SramCpu, SramDma };
constexpr Output OUTPUTS[] = {Output::Psram, Output::Sram, Output::SramCpu, Output::SramDma};
constexpr int N_OUTPUTS = 4;
const char* output_name(Output o) {
    switch (o) {
    case Output::Psram: return "psram";
    case Output::Sram: return "sram";
    case Output::SramCpu: return "sram+cpu";
    case Output::SramDma: return "sram+dma";
    }
    return "?";
}
bool writes_image(Output o) { return o != Output::Sram; }

constexpr size_t STRIP_BYTES = WIDTH * 16 * BYTES_PER_PIXEL; // one 4:2:0 block row: 25.6 KB

// One decoder per core. Pinned task waits for a job, decodes it, timestamps, signals done.
struct Worker {
    int core = 0;
    jpeg_dec_handle_t decoder = nullptr;       // whole-image mode (Output::Psram)
    jpeg_dec_handle_t block_decoder = nullptr; // block mode (strip outputs)
    TaskHandle_t task = nullptr;
    const uint8_t* in = nullptr;
    size_t in_len = 0;
    uint8_t* out = nullptr;
    Output output = Output::Psram;
    uint8_t* strip[2] = {};                     // internal RAM, DMA-capable
    SemaphoreHandle_t strip_free[2] = {};       // given when the strip may be decoded into again
    async_memcpy_handle_t dma = nullptr;
    int64_t start_us = 0, end_us = 0;
    int64_t row_end_us[MAX_ROWS] = {};         // strip outputs: when each block row was decoded (and its copy queued)
    int rows_done = 0;
    jpeg_error_t err = JPEG_ERR_OK;
    uint16_t width = 0, height = 0;
    int64_t us() const { return this->end_us - this->start_us; }
};

EventGroupHandle_t done_bits;
std::array<Worker, 2> workers;
temperature_sensor_handle_t temp_sensor = nullptr;

// GDMA finished copying a strip: it may be decoded into again
bool strip_copied(async_memcpy_handle_t, async_memcpy_event_t*, void* arg) {
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(static_cast<SemaphoreHandle_t>(arg), &woken);
    return woken == pdTRUE;
}

// Block-mode decode: one strip per jpeg_dec_process call, alternating between the two strip buffers
jpeg_error_t decode_strips(Worker* w, jpeg_dec_io_t& io) {
    int count = 0;
    jpeg_error_t err = jpeg_dec_get_process_count(w->block_decoder, &count);
    w->rows_done = 0;
    uint8_t* dst = w->out;
    for (int k = 0; err == JPEG_ERR_OK && k < count; k++) {
        const int i = k & 1;
        xSemaphoreTake(w->strip_free[i], portMAX_DELAY); // DMA mode: waits until this strip's last copy is done
        io.outbuf = w->strip[i];
        err = jpeg_dec_process(w->block_decoder, &io);
        if (err != JPEG_ERR_OK) {
            xSemaphoreGive(w->strip_free[i]);
            break;
        }
        const size_t n = static_cast<size_t>(io.out_size);
        if (w->output == Output::SramDma &&
            esp_async_memcpy(w->dma, dst, w->strip[i], n, strip_copied, w->strip_free[i]) == ESP_OK) {
            // freed by strip_copied
        } else {
            if (w->output == Output::SramDma) err = JPEG_ERR_FAIL;
            if (w->output == Output::SramCpu) std::memcpy(dst, w->strip[i], n);
            xSemaphoreGive(w->strip_free[i]);
        }
        dst += n;
        if (k < MAX_ROWS) w->row_end_us[k] = esp_timer_get_time();
        w->rows_done = k + 1;
    }
    // The frame is only done once both strips' copies have landed
    for (SemaphoreHandle_t s : w->strip_free) xSemaphoreTake(s, portMAX_DELAY);
    for (SemaphoreHandle_t s : w->strip_free) xSemaphoreGive(s);
    return err;
}

void worker_task(void* arg) {
    auto* w = static_cast<Worker*>(arg);
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        jpeg_dec_io_t io = {};
        jpeg_dec_header_info_t info = {};
        io.inbuf = const_cast<uint8_t*>(w->in);
        io.inbuf_len = static_cast<int>(w->in_len);
        jpeg_dec_handle_t dec = w->output == Output::Psram ? w->decoder : w->block_decoder;

        // Timed: header parse + full decode to RGB565 (+ getting it into the framebuffer), i.e. everything a
        // receiver does per frame/slice
        w->start_us = esp_timer_get_time();
        w->err = jpeg_dec_parse_header(dec, &io, &info);
        if (w->err == JPEG_ERR_OK) {
            if (w->output == Output::Psram) {
                io.outbuf = w->out;
                w->err = jpeg_dec_process(dec, &io);
            } else {
                w->err = decode_strips(w, io);
            }
        }
        w->end_us = esp_timer_get_time();

        w->width = info.width;
        w->height = info.height;
        xEventGroupSetBits(done_bits, BIT(w->core));
    }
}

// Starts the given cores' jobs and waits until all are done.
// The worker on the *other* core is woken first: the caller runs at a lower priority than the workers, so waking
// the worker on its own core preempts it on the spot, and anything after that call only runs once that decode is
// done. (The decode benchmark calls this from core 0, the stream controller from core 1.)
void run(bool core0, bool core1) {
    const EventBits_t wanted = (core0 ? BIT(0) : 0) | (core1 ? BIT(1) : 0);
    const bool wanted_core[2] = {core0, core1};
    const int own = xPortGetCoreID(), other = 1 - own;
    xEventGroupClearBits(done_bits, BIT(0) | BIT(1));
    if (wanted_core[other]) xTaskNotifyGive(workers[other].task);
    if (wanted_core[own]) xTaskNotifyGive(workers[own].task);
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

// Decoder output must be 16-byte aligned; GDMA into PSRAM wants cache-line (64 B) alignment
uint8_t* alloc_buffer(size_t size, uint32_t caps) {
    return static_cast<uint8_t*>(heap_caps_aligned_calloc(64, 1, size, caps));
}

// Single-core decode of `jpeg` on `core`, REPS times; returns the median time (-1 on error)
int64_t time_single(int core, const uint8_t* jpeg, size_t len, uint8_t* out, Output output = Output::Psram) {
    std::array<int64_t, REPS> t{};
    Worker& w = workers[core];
    w.output = output;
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
    double single_out_sum[3][N_OUTPUTS] = {};    // core 0, plain frame, per output mode
    double split_out_sum[3][N_OUTPUTS][2] = {};  // per output mode: [0] 50/50, [1] 40/60
    int output_mismatches[N_OUTPUTS] = {};
    bool split_measured[MAX_ROWS] = {};
    int frames_per_q[3] = {};
    int rows = 0, row_height = 0;
    const float temp_start = chip_celsius();
    float temp_max = temp_start;

    std::printf("\n[bench] ===== pass: JPEG input in %s, output in PSRAM | chip %.1f C =====\n", mem_name(mem), temp_start);

    for (const BenchFrame& f : store.frames()) {
        const int qi = quality_index(f.quality);
        const size_t biggest = std::max(f.plain_len, f.rst_len);
        if (qi < 0 || biggest > JPEG_CAP || (mem == InputMem::Internal && biggest + SLICE_SLACK > b.internal_cap) ||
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

        // 1b. Whole frame on core 0 with each way of getting the pixels into PSRAM
        int64_t single_out[N_OUTPUTS] = {};
        for (int o = 0; o < N_OUTPUTS; o++) {
            const Output out = OUTPUTS[o];
            if (out == Output::Psram) {
                single_out[o] = single[0][0];
            } else {
                std::memset(b.framebuffer, 0, FRAME_BYTES);
                single_out[o] = time_single(0, input(b.plain, f.plain_len), f.plain_len, b.framebuffer, out);
                if (writes_image(out) && std::memcmp(b.framebuffer, b.reference, FRAME_BYTES) != 0) {
                    output_mismatches[o]++;
                    std::printf("[bench] %s: %s output differs from the reference (1 core)\n", f.name, output_name(out));
                }
            }
            single_out_sum[qi][o] += single_out[o];
            std::printf("CSV,single_out,%s,%s,%d,%.1f,%s,%lld\n", mem_name(mem), f.name, f.quality, f.plain_len / 1024.0,
                        output_name(out), single_out[o]);
        }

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
        int64_t half_out[N_OUTPUTS] = {};
        for (int top_rows = 1; top_rows < rows; top_rows++) {
            const bool key_split = top_rows == rows / 2 || top_rows * row_height == 192; // 50/50 or 40/60 (192/288)
            if (QUICK && !key_split) {
                continue; // quick mode: the key splits only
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

            // Every split with the direct output; the key splits also with each strip output
            for (int o = 0; o < (key_split ? N_OUTPUTS : 1); o++) {
                const Output out = OUTPUTS[o];
                std::array<int64_t, REPS> wall{}, c0{}, c1{}, gap{};
                std::memset(b.framebuffer, 0, FRAME_BYTES);
                for (int r = 0; r < REPS; r++) {
                    workers[0].in = slice_buf;
                    workers[0].in_len = top_len;
                    workers[0].out = b.framebuffer;
                    workers[1].in = slice_buf + bottom_off;
                    workers[1].in_len = bottom_len;
                    workers[1].out = b.framebuffer + static_cast<size_t>(top_px) * WIDTH * BYTES_PER_PIXEL;
                    workers[0].output = workers[1].output = out;
                    run(true, true);
                    if (workers[0].err != JPEG_ERR_OK || workers[1].err != JPEG_ERR_OK) {
                        std::printf("[bench] %s split %d %s: decode error %d/%d\n", f.name, top_px, output_name(out),
                                    workers[0].err, workers[1].err);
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
                const bool match = writes_image(out) && std::memcmp(b.framebuffer, b.reference, FRAME_BYTES) == 0;
                if (writes_image(out) && !match) {
                    if (out == Output::Psram) {
                        mismatched_splits++;
                    } else {
                        output_mismatches[o]++;
                        std::printf("[bench] %s split %d: %s output differs from the reference\n", f.name, top_px, output_name(out));
                    }
                }

                if (key_split) split_out_sum[qi][o][top_rows == rows / 2 ? 0 : 1] += med;
                if (top_rows == rows / 2) half_out[o] = med;
                if (out == Output::Psram) {
                    split_sum[qi][top_rows] += med;
                    if (med < best_wall) {
                        best_wall = med;
                        best_top = top_px;
                    }
                    if (top_px == HEIGHT / 2) half_wall = med;
                }
                std::printf("CSV,split,%s,%s,%d,%d,%d,%s,%lld,%lld,%lld,%lld,%d\n", mem_name(mem), f.name, f.quality, top_px,
                            HEIGHT - top_px, output_name(out), c0[pick], c1[pick], med, gap[pick], match);
            }
        }

        const float temp = chip_celsius();
        temp_max = std::max(temp_max, temp);
        std::printf("[bench] %-22s %5.1f KB | 1 core %5.1f ms (%4.1f fps), restart markers %+5.1f%%%s | "
                    "2 cores: 50/50 %5.1f ms (%4.1f fps), best %5.1f ms (%4.1f fps) at %d/%d%s | %.1f C\n",
                    f.name, f.plain_len / 1024.0, single[0][0] / 1000.0, fps(single[0][0]),
                    100.0 * (single[0][1] - single[0][0]) / single[0][0], rst_identical ? "" : " (PIXELS DIFFER)",
                    half_wall / 1000.0, fps(half_wall), best_wall / 1000.0, fps(best_wall), best_top, HEIGHT - best_top,
                    mismatched_splits ? " (SOME SPLITS DIFFER)" : "", temp);
        std::printf("[bench] %-22s outputs, 1 core / 2 cores 50/50 (ms):", "");
        for (int o = 0; o < N_OUTPUTS; o++) {
            std::printf(" %s %.1f / %.1f%s", output_name(OUTPUTS[o]), single_out[o] / 1000.0, half_out[o] / 1000.0,
                        o + 1 < N_OUTPUTS ? " |" : "\n");
        }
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
        for (int o = 0; o < N_OUTPUTS; o++) {
            const double s = single_out_sum[qi][o] / n, h = split_out_sum[qi][o][0] / n, s46 = split_out_sum[qi][o][1] / n;
            std::printf("[bench]   output %-8s: 1 core %.1f ms (%.1f fps) | 2 cores 50/50 %.1f ms (%.1f fps), 40/60 %.1f ms "
                        "(%.1f fps) | speed-up %.2fx\n",
                        output_name(OUTPUTS[o]), s / 1000, 1e6 / s, h / 1000, 1e6 / h, s46 / 1000, 1e6 / s46, s / h);
        }
    }
    for (int o = 0; o < N_OUTPUTS; o++) {
        if (writes_image(OUTPUTS[o]) && OUTPUTS[o] != Output::Psram) {
            std::printf("[bench]   output %s: %s\n", output_name(OUTPUTS[o]),
                        output_mismatches[o] ? "SOME DECODES DIFFER from the reference" : "all decodes byte-identical to the reference");
        }
    }
}
}

// ---------------------------------------------------------------------------------------------------------------
// Adaptive split: where to cut the next frame, from moving averages of how long the last frames took.
// Keeps an EMA of each core's total time and of each block row's time (from the strip decoder's per-row
// timestamps). While one core's average is behind, rows at the boundary move to the other core, one at a time,
// as long as each move shrinks the gap (a row moves only if it costs less than the gap: a dead band of ~1 row,
// so the split doesn't flip back and forth). It doesn't need to know why a core is slower: content or load.
namespace {
constexpr float EMA_ALPHA = 0.25f; // weight of the newest frame: settles in ~5-10 frames
constexpr int ORACLE_RANGE = 6;    // the oracle tries splits within this many rows of the middle
constexpr int LAPS = 6;            // each game's 4 frames are played this many times as a stand-in stream

class SplitBalancer {
public:
    void reset(int rows) {
        this->rows = rows;
        this->top = rows / 2;
        this->ready = false;
    }
    int split() const { return this->top; }

    void update(const Worker& w0, const Worker& w1) {
        float t[MAX_ROWS];
        row_times(w0, 0, this->top, t);
        row_times(w1, this->top, this->rows, t);
        const float a = this->ready ? EMA_ALPHA : 1.0f;
        for (int r = 0; r < this->rows; r++) this->row_us[r] += a * (t[r] - this->row_us[r]);
        this->core_us[0] += a * (w0.us() - this->core_us[0]);
        this->core_us[1] += a * (w1.us() - this->core_us[1]);
        this->ready = true;

        // Move boundary rows from the slower core to the faster one while that shrinks the gap. Moving a row
        // takes its time off one core and adds it to the other, so the gap changes by twice the row's time.
        float gap = this->core_us[0] - this->core_us[1];
        while (gap > 0 && this->top > 1 && this->row_us[this->top - 1] < gap) {
            const float moved = this->row_us[--this->top];
            gap -= 2 * moved;
            this->core_us[0] -= moved;
            this->core_us[1] += moved;
        }
        while (gap < 0 && this->top < this->rows - 1 && this->row_us[this->top] < -gap) {
            const float moved = this->row_us[this->top++];
            gap += 2 * moved;
            this->core_us[0] += moved;
            this->core_us[1] -= moved;
        }
    }

private:
    // Per-row decode times of rows [first, last) from one core's strip timestamps
    static void row_times(const Worker& w, int first, int last, float* t) {
        int64_t prev = w.start_us;
        for (int r = first; r < last; r++) {
            const int k = r - first;
            const int64_t end = k < w.rows_done ? w.row_end_us[k] : w.end_us;
            t[r] = static_cast<float>(end - prev);
            prev = end;
        }
    }

    int rows = 0, top = 0;
    bool ready = false;
    float row_us[MAX_ROWS] = {};
    float core_us[2] = {};
};

// Stand-in for Wi-Fi on core 0: a higher-priority task that busy-waits `load_busy_us` of every 10 ms tick
volatile int64_t load_busy_us = 0;

void load_task(void*) {
    while (true) {
        const int64_t busy = load_busy_us;
        if (busy > 0) {
            const int64_t t = esp_timer_get_time();
            while (esp_timer_get_time() - t < busy) {
            }
        }
        vTaskDelay(1);
    }
}

// Both slices of `top` rows into b.slices, decoded on both cores at once with the strips + DMA output.
// Returns the wall time, -1 on error.
int64_t decode_split(const JpegRows& index, int top, Buffers& b) {
    const size_t top_len = index.build_slice(0, top, b.slices, 2 * JPEG_CAP);
    const size_t bottom_off = (top_len + 15) & ~size_t{15};
    const size_t bottom_len = index.build_slice(top, index.rows() - top, b.slices + bottom_off, 2 * JPEG_CAP - bottom_off);
    if (!top_len || !bottom_len) return -1;
    workers[0].in = b.slices;
    workers[0].in_len = top_len;
    workers[0].out = b.framebuffer;
    workers[1].in = b.slices + bottom_off;
    workers[1].in_len = bottom_len;
    workers[1].out = b.framebuffer + static_cast<size_t>(top * index.row_height()) * WIDTH * BYTES_PER_PIXEL;
    workers[0].output = workers[1].output = Output::SramDma;
    run(true, true);
    if (workers[0].err != JPEG_ERR_OK || workers[1].err != JPEG_ERR_OK) return -1;
    return std::max(workers[0].end_us, workers[1].end_us) - std::min(workers[0].start_us, workers[1].start_us);
}

// Fixed 50/50 vs. adaptive split vs. the best split per frame (oracle), strips + DMA output, input in PSRAM.
// Each game+quality's 4 frames are played LAPS times in a row as a stand-in stream; the first lap is warm-up.
void run_adaptive(const FrameStore& store, Buffers& b, int load_pct) {
    load_busy_us = load_pct * 10000 / 100; // per 10 ms tick
    std::printf("\n[bench] ===== adaptive split | core 0 load %d%% | strips + DMA output =====\n", load_pct);
    std::array<uint8_t*, 4> seq{};
    for (auto& p : seq) p = alloc_buffer(JPEG_CAP, MALLOC_CAP_SPIRAM);
    double sum[3][3] = {}; // [quality][fixed, adaptive, oracle]
    int groups[3] = {};

    const auto& frames = store.frames();
    for (size_t g = 0; g < frames.size();) {
        // A group: consecutive frames with the same "game/qNN/" prefix
        const char* slash = std::strrchr(frames[g].name, '/');
        const size_t prefix = slash ? slash - frames[g].name + 1 : 0;
        size_t n = 0;
        std::array<JpegRows, 4> index;
        while (g + n < frames.size() && n < seq.size() && std::strncmp(frames[g + n].name, frames[g].name, prefix) == 0) {
            const BenchFrame& f = frames[g + n];
            if (f.rst_len > JPEG_CAP || !store.read(f.rst_off, f.rst_len, seq[n]) || !index[n].parse(seq[n], f.rst_len)) break;
            n++;
        }
        const int qi = quality_index(frames[g].quality);
        if (!n || qi < 0) {
            g += std::max<size_t>(n, 1);
            continue;
        }
        const int rows = index[0].rows();

        // Oracle and fixed: every split near the middle, median of REPS, per frame
        double fixed = 0, oracle = 0;
        int oracle_top[4] = {};
        for (size_t i = 0; i < n; i++) {
            int64_t best = INT64_MAX;
            for (int top = rows / 2 - ORACLE_RANGE; top <= rows / 2 + ORACLE_RANGE; top++) {
                std::array<int64_t, REPS> t{};
                for (auto& x : t) x = decode_split(index[i], top, b);
                const int64_t med = median(t);
                if (top == rows / 2) fixed += med;
                if (med < best) {
                    best = med;
                    oracle_top[i] = top;
                }
            }
            oracle += best;
        }

        // Adaptive: one decode per frame, like a real stream
        SplitBalancer balancer;
        balancer.reset(rows);
        double adaptive = 0;
        int counted = 0;
        char last_lap[64] = "";
        for (int lap = 0; lap < LAPS; lap++) {
            for (size_t i = 0; i < n; i++) {
                const int top = balancer.split();
                const int64_t wall = decode_split(index[i], top, b);
                if (wall < 0) {
                    std::printf("[bench] %s: adaptive decode failed\n", frames[g + i].name);
                    break;
                }
                balancer.update(workers[0], workers[1]);
                std::printf("CSV,adapt,%d,%s,%d,%d,%d,%lld,%lld,%lld\n", load_pct, frames[g + i].name, frames[g + i].quality,
                            lap, top * index[i].row_height(), wall, workers[0].us(), workers[1].us());
                if (lap > 0) {
                    adaptive += wall;
                    counted++;
                }
                if (lap == LAPS - 1) {
                    const size_t len = std::strlen(last_lap);
                    std::snprintf(last_lap + len, sizeof(last_lap) - len, "%s%d", i ? "," : "", top * index[i].row_height());
                }
            }
        }
        fixed /= n;
        oracle /= n;
        adaptive /= std::max(counted, 1);
        char oracle_splits[64] = "";
        for (size_t i = 0; i < n; i++) {
            const size_t len = std::strlen(oracle_splits);
            std::snprintf(oracle_splits + len, sizeof(oracle_splits) - len, "%s%d", i ? "," : "", oracle_top[i] * index[i].row_height());
        }
        std::printf("[bench] %-.*s load %2d%% | 50/50 %5.1f ms | adaptive %5.1f ms (splits %s) | oracle %5.1f ms (splits %s)\n",
                    static_cast<int>(prefix ? prefix - 1 : 0), frames[g].name, load_pct, fixed / 1000, adaptive / 1000,
                    last_lap, oracle / 1000, oracle_splits);
        sum[qi][0] += fixed;
        sum[qi][1] += adaptive;
        sum[qi][2] += oracle;
        groups[qi]++;
        g += n;
    }
    for (int qi = 0; qi < 3; qi++) {
        if (!groups[qi]) continue;
        const double f = sum[qi][0] / groups[qi], a = sum[qi][1] / groups[qi], o = sum[qi][2] / groups[qi];
        std::printf("[bench] adaptive summary Q%d, load %d%%: 50/50 %.1f ms (%.1f fps) | adaptive %.1f ms (%.1f fps) | "
                    "oracle %.1f ms (%.1f fps) | adaptive recovers %.0f%% of what the oracle gains\n",
                    QUALITIES[qi], load_pct, f / 1000, 1e6 / f, a / 1000, 1e6 / a, o / 1000, 1e6 / o,
                    f > o ? 100 * (f - a) / (f - o) : 0.0);
    }
    for (auto p : seq) heap_caps_free(p);
    load_busy_us = 0;
}
}

// Decoders, strip buffers, GDMA channels and one pinned decode task per core: shared by both benchmarks
// `whole_image` also opens the whole-frame decoders (Output::Psram); the streaming path only needs the strip ones.
bool start_decoders(bool whole_image = true) {
    // Strip outputs: two 25.6 KB strips per core in internal, DMA-capable RAM, and one GDMA channel per core
    for (Worker& w : workers) {
        for (int i = 0; i < 2; i++) {
            w.strip[i] = alloc_buffer(STRIP_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
            w.strip_free[i] = xSemaphoreCreateBinary();
            if (!w.strip[i] || !w.strip_free[i]) {
                std::printf("[bench] out of internal RAM for the strip buffers\n");
                return false;
            }
            xSemaphoreGive(w.strip_free[i]);
        }
        async_memcpy_config_t dma_config = ASYNC_MEMCPY_DEFAULT_CONFIG();
        dma_config.dma_burst_size = 32;
        if (esp_async_memcpy_install(&dma_config, &w.dma) != ESP_OK) {
            std::printf("[bench] can't install async memcpy (GDMA)\n");
            return false;
        }
    }
    std::printf("[bench] strip outputs: 4 x %u KB strips | internal RAM free after %u KB (largest block %u KB)\n",
                static_cast<unsigned>(STRIP_BYTES / 1024), static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024));

    done_bits = xEventGroupCreate();
    jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
    config.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    for (int core = 0; core < 2; core++) {
        workers[core].core = core;
        jpeg_dec_config_t block_config = config;
        block_config.block_enable = true;
        if ((whole_image && jpeg_dec_open(&config, &workers[core].decoder) != JPEG_ERR_OK) ||
            jpeg_dec_open(&block_config, &workers[core].block_decoder) != JPEG_ERR_OK) {
            std::printf("[bench] jpeg_dec_open failed\n");
            return false;
        }
        if (xTaskCreatePinnedToCore(worker_task, core == 0 ? "dec0" : "dec1", 8192, &workers[core], 10,
                                    &workers[core].task, core) != pdPASS) {
            std::printf("[bench] couldn't create decode task %d (internal RAM free %u KB)\n", core,
                        static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
            return false;
        }
    }

    return true;
}

#if CONFIG_BENCH_FORMAT_PROBE
// Where the decoder's time goes. The same frames (restart-marker versions, as streamed) decoded whole on one core into
// the PSRAM framebuffer (block mode only opens for RGB565), in the decoder's output formats: RGB565 - CbYCrY (packed
// YUV 4:2:2, both 2 bytes per pixel) = colour conversion and RGB packing. (RGB888 would overflow the 768 KB
// framebuffer.) How each grows with frame size = entropy (Huffman) decoding, which every format pays in full.
void format_probe(const FrameStore& store, Buffers& b) {
    struct Format {
        jpeg_pixel_format_t type;
        const char* name;
    };
    const Format formats[] = {{JPEG_PIXEL_FORMAT_RGB565_LE, "rgb565"}, {JPEG_PIXEL_FORMAT_CbYCrY, "cbycry"}};
    std::printf("CSV,probe,format,frame,quality,kb,us\n");
    for (const Format& fmt : formats) {
        bool opened = true;
        for (Worker& w : workers) {
            if (w.decoder) jpeg_dec_close(w.decoder);
            w.decoder = nullptr;
            jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
            config.output_type = fmt.type;
            opened &= jpeg_dec_open(&config, &w.decoder) == JPEG_ERR_OK;
        }
        if (!opened) {
            std::printf("[probe] %s can't be opened, skipped\n", fmt.name);
            continue;
        }
        double sum_us = 0, sum_kb = 0;
        int n = 0;
        for (const BenchFrame& f : store.frames()) {
            if (f.rst_len > JPEG_CAP || !store.read(f.rst_off, f.rst_len, b.rst)) continue;
            const int64_t us = time_single(1, b.rst, f.rst_len, b.framebuffer, Output::Psram);
            if (us < 0) continue;
            std::printf("CSV,probe,%s,%s,%d,%.1f,%lld\n", fmt.name, f.name, f.quality, f.rst_len / 1024.0, static_cast<long long>(us));
            sum_us += us;
            sum_kb += f.rst_len / 1024.0;
            n++;
        }
        std::printf("[probe] %-6s %2d frames, avg %5.1f KB: %5.1f ms per frame on one core\n", fmt.name, n, sum_kb / std::max(n, 1),
                    sum_us / 1000.0 / std::max(n, 1));
    }
}
#endif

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
    if (!b.plain || !b.rst || !b.slices || !b.framebuffer || !b.reference) {
        std::printf("[bench] out of PSRAM\n");
        return;
    }

    // The internal-RAM input pass (full mode only) needs a frame-sized buffer in internal RAM as well
    if (!QUICK && !FORMAT_PROBE) {
        b.internal_cap = biggest + SLICE_SLACK;
        b.internal = alloc_buffer(b.internal_cap, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!b.internal) {
            std::printf("[bench] out of memory (internal buffer needs %u KB)\n", static_cast<unsigned>(b.internal_cap / 1024));
            return;
        }
    }

    temperature_sensor_config_t temp_config = TEMPERATURE_SENSOR_CONFIG_DEFAULT(20, 100);
    if (temperature_sensor_install(&temp_config, &temp_sensor) != ESP_OK || temperature_sensor_enable(temp_sensor) != ESP_OK) {
        temp_sensor = nullptr; // keep going without temperatures
    }

    if (!start_decoders()) return;
#if CONFIG_BENCH_FORMAT_PROBE
    format_probe(store, b);
    std::printf("[bench] done\n");
    return;
#endif

    std::printf("CSV,single,mem,frame,quality,kb,version,core,us\n");
    std::printf("CSV,single_out,mem,frame,quality,kb,output,us\n");
    std::printf("CSV,split,mem,frame,quality,top_px,bottom_px,output,core0_us,core1_us,wall_us,start_gap_us,pixels_match\n");
    run_pass(store, b, InputMem::Psram);
    if (!QUICK) {
        run_pass(store, b, InputMem::Internal);
    }

    std::printf("CSV,adapt,load_pct,frame,quality,lap,top_px,wall_us,core0_us,core1_us\n");
    xTaskCreatePinnedToCore(load_task, "load0", 2048, nullptr, 15, nullptr, 0); // above the decoders (10)
    run_adaptive(store, b, 0);
    run_adaptive(store, b, 25);
    std::printf("[bench] done\n");
}

// ---------------------------------------------------------------------------------------------------------------
// Streaming benchmark: the full receive path without a display. tests/stream_replay.py sends the stored frames
// over Wi-Fi exactly as the host would (protocol.hpp chunks + XOR parity, paced, 30 fps). Core 0 receives and
// reassembles each frame into PSRAM and repairs single losses from parity; a controller on core 1 takes the newest
// complete frame, checks its CRC against the original and decodes it on both cores (strips + DMA, adaptive split),
// so core 0 decodes while it keeps receiving.
namespace {
constexpr size_t CHUNK = 1200;               // = host's MAX_MTU_PAYLOAD
constexpr int MAX_CHUNKS = 255;              // total_chunks is a uint8_t
constexpr size_t FRAME_CAP = CHUNK * MAX_CHUNKS;
constexpr int MAX_GROUPS = (MAX_CHUNKS + FEC_GROUP_SIZE - 1) / FEC_GROUP_SIZE;
constexpr uint8_t MSG_BENCH_PHASE = 0x7F;    // stream_replay.py only: "a new test phase starts", + name and frame CRCs

struct Phase {
    char name[24] = "";
    uint32_t crc[8] = {}; // this phase's frames and the previous phase's (frames in flight at the switch)
};

// Three frame buffers: one being filled by the receiver, one complete and waiting, one being decoded.
// Only the newest complete frame is kept: a waiting frame that gets replaced counts as skipped.
struct Frames {
    uint8_t* buf[3] = {};
    size_t len[3] = {};
    int filling = 0, pending = -1, decoding = -1;
    portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
    int free_slot() const {
        for (int i = 0; i < 3; i++) {
            if (i != this->filling && i != this->pending && i != this->decoding) return i;
        }
        return -1;
    }
};

struct StreamStats { // written by the receiver (core 0) and the controller (core 1), read once a second
    std::atomic<uint32_t> bytes{0}, complete{0}, repaired{0}, incomplete{0}, missing{0}, skipped{0};
    std::atomic<uint32_t> decoded{0}, crc_bad{0}, no_markers{0}, decode_us{0}, split_rows{0};
    // Loss diagnostics: video chunks missing from incomplete frames, the longest run of consecutive missing chunks
    // in one frame (bursts point at buffers overflowing, scattered losses at the air), the longest gap between two
    // received packets while a frame was arriving (the receive task starved or the air stalled)
    std::atomic<uint32_t> chunks_lost{0}, max_burst{0}, max_gap_us{0};
};

void atomic_max(std::atomic<uint32_t>& a, uint32_t v) {
    uint32_t cur = a.load();
    while (v > cur && !a.compare_exchange_weak(cur, v)) {}
}

Frames frames;
StreamStats st;
Phase phase;
std::atomic<int> phase_id{0};
std::atomic<bool> have_phase{false}; // false = a live host (no phase packets): no CRCs to check against
std::atomic<bool> core1_only{false}; // set per phase by stream_replay.py --modes core1 (diagnostic)
std::atomic<bool> rx_only{false};    // set per phase by stream_replay.py --modes rx: receive and repair, don't decode
portMUX_TYPE phase_lock = portMUX_INITIALIZER_UNLOCKED;
TaskHandle_t controller = nullptr;
Buffers stream_buffers = {};

// Reassembly of the frame currently arriving
struct Assembly {
    bool started = false, done = false;
    uint16_t seq = 0;
    int total = 0;
    std::bitset<256> have;
    uint16_t chunk_len[256] = {};
    std::bitset<MAX_GROUPS> parity_have;
    uint16_t parity_len[MAX_GROUPS] = {};
    uint8_t* parity = nullptr; // MAX_GROUPS x (2 + CHUNK), PSRAM

    // Rebuild the one missing chunk of `group` from its XOR parity (format: protocol.hpp)
    void try_repair(int group, uint8_t* frame) {
        const int first = group * FEC_GROUP_SIZE, last = std::min(first + FEC_GROUP_SIZE, this->total);
        int missing = -1, n_missing = 0;
        for (int i = first; i < last; i++) {
            if (!this->have[i]) {
                missing = i;
                n_missing++;
            }
        }
        if (n_missing != 1 || !this->parity_have[group]) return;
        const uint8_t* p = this->parity + group * (2 + CHUNK);
        const int width = this->parity_len[group] - 2;
        uint16_t length = p[0] | (p[1] << 8);
        uint8_t* out = frame + missing * CHUNK;
        std::memcpy(out, p + 2, width);
        for (int i = first; i < last; i++) {
            if (i == missing) continue;
            length ^= this->chunk_len[i];
            const uint8_t* c = frame + i * CHUNK;
            for (int k = 0; k < this->chunk_len[i]; k++) out[k] ^= c[k];
        }
        if (length > width || length > CHUNK) return; // corrupt parity: leave the frame incomplete
        this->chunk_len[missing] = length;
        this->have.set(missing);
        st.repaired++;
    }
};

void publish(size_t len) {
    portENTER_CRITICAL(&frames.lock);
    frames.len[frames.filling] = len;
    const int old_pending = frames.pending;
    if (old_pending >= 0) st.skipped++;
    frames.pending = frames.filling;
    frames.filling = old_pending >= 0 ? old_pending : frames.free_slot();
    portEXIT_CRITICAL(&frames.lock);
    st.complete++;
    xTaskNotifyGive(controller);
}

void stream_receive_task(void*) {
    const int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(ESP1_VID_PORT_CORE0);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (sock < 0 || bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        std::printf("[stream] socket/bind failed\n");
        vTaskDelete(nullptr);
    }
    std::printf("[stream] listening on UDP %u\n", ESP1_VID_PORT_CORE0);
    static uint8_t pkt[1600];
    Assembly a;
    int64_t last_rx = 0;
    a.parity = alloc_buffer(MAX_GROUPS * (2 + CHUNK), MALLOC_CAP_SPIRAM);

    while (true) {
        const int n = recv(sock, pkt, sizeof(pkt), 0);
        if (n < static_cast<int>(sizeof(PacketHeader))) continue;
        PacketHeader h;
        std::memcpy(&h, pkt, sizeof(h));
        if (h.magic != PROTOCOL_MAGIC || sizeof(PacketHeader) + h.payload_len > static_cast<size_t>(n)) continue;
        const uint8_t* payload = pkt + sizeof(PacketHeader);
        st.bytes += n;
        const int64_t now = esp_timer_get_time();
        if (a.started && !a.done && h.sequence_id == a.seq) atomic_max(st.max_gap_us, static_cast<uint32_t>(now - last_rx));
        last_rx = now;

        if (h.msg_type == MSG_BENCH_PHASE && h.payload_len >= 24 + 16) {
            portENTER_CRITICAL(&phase_lock);
            if (std::strncmp(phase.name, reinterpret_cast<const char*>(payload), 24) != 0) {
                std::memcpy(phase.crc + 4, phase.crc, 16); // keep the previous phase's CRCs for frames in flight
                std::memcpy(phase.name, payload, 24);
                phase.name[23] = 0;
                std::memcpy(phase.crc, payload + 24, 16);
                // mode byte: 1 = decode on core 1 only, 2 = don't decode
                core1_only = h.payload_len > 24 + 16 && payload[40] == 1;
                rx_only = h.payload_len > 24 + 16 && payload[40] == 2;
                have_phase = true;
                phase_id++;
            }
            portEXIT_CRITICAL(&phase_lock);
            continue;
        }
        if (h.msg_type != MSG_VIDEO && h.msg_type != MSG_VIDEO_FEC) continue;

        if (!a.started || h.sequence_id != a.seq) {
            if (a.started) {
                const uint16_t diff = h.sequence_id - a.seq;
                const uint16_t back = a.seq - h.sequence_id;
                if (diff >= 0x8000 && back <= 64) continue; // late packet of a recent older frame
                if (diff < 0x8000) st.missing += diff - 1;   // a big jump backwards = the sender restarted: resync

                if (!a.done && (a.have.any() || a.parity_have.any())) {
                    st.incomplete++;
                    int run = 0, longest = 0;
                    for (int i = 0; i < a.total; i++) {
                        run = a.have[i] ? 0 : run + 1;
                        longest = std::max(longest, run);
                    }
                    st.chunks_lost += a.total - static_cast<int>(a.have.count());
                    atomic_max(st.max_burst, longest);
                }
            }
            a.started = true;
            a.seq = h.sequence_id;
            a.total = h.total_chunks;
            a.have.reset();
            a.parity_have.reset();
            a.done = false;
        }
        if (a.done || a.total == 0) continue;

        uint8_t* frame = frames.buf[frames.filling]; // only this task changes `filling`
        int group;
        if (h.msg_type == MSG_VIDEO) {
            if (h.chunk_index >= a.total || h.payload_len > CHUNK || a.have[h.chunk_index]) continue;
            std::memcpy(frame + h.chunk_index * CHUNK, payload, h.payload_len);
            a.chunk_len[h.chunk_index] = h.payload_len;
            a.have.set(h.chunk_index);
            group = h.chunk_index / FEC_GROUP_SIZE;
        } else {
            if (h.chunk_index >= MAX_GROUPS || h.payload_len < 2 || h.payload_len > 2 + CHUNK) continue;
            std::memcpy(a.parity + h.chunk_index * (2 + CHUNK), payload, h.payload_len);
            a.parity_len[h.chunk_index] = h.payload_len;
            a.parity_have.set(h.chunk_index);
            group = h.chunk_index;
        }
        a.try_repair(group, frame);
        if (static_cast<int>(a.have.count()) == a.total) {
            a.done = true;
            publish((a.total - 1) * CHUNK + a.chunk_len[a.total - 1]);
        }
    }
}

struct PhaseTotals {
    char name[24] = "";
    int seconds = 0;
    double mbps = 0, complete = 0, decoded = 0, repaired = 0, lost = 0, skipped = 0, decode_ms = 0, rows = 0, load0 = 0, load1 = 0;
    double chunks_lost = 0, rssi = 0;
    uint32_t crc_bad = 0, no_markers = 0, max_burst = 0, max_gap_us = 0;
    void print() const {
        if (!this->seconds) return;
        const double s = this->seconds, d = std::max(this->decoded, 1.0);
        std::printf("[stream] PHASE %-16s %2d s | %5.1f Mbps | received %4.1f fps, decoded %4.1f fps | decode %5.1f ms, split %3.0f/%3.0f | "
                    "repaired %4.1f chunks/s, lost %4.2f frames/s, skipped %4.2f/s | CPU core0 %4.1f%% core1 %4.1f%% | CRC bad %lu, no markers %lu\n",
                    this->name, this->seconds, this->mbps / s, this->complete / s, this->decoded / s, this->decode_ms / d,
                    16 * this->rows / d, HEIGHT - 16 * this->rows / d, this->repaired / s, this->lost / s, this->skipped / s,
                    this->load0 / s, this->load1 / s, static_cast<unsigned long>(this->crc_bad), static_cast<unsigned long>(this->no_markers));
        std::printf("[stream]       loss detail: %.1f chunks lost/s, longest burst %lu chunks, longest packet gap in a frame %.1f ms | RSSI %.0f dBm\n",
                    this->chunks_lost / s, static_cast<unsigned long>(this->max_burst), this->max_gap_us / 1000.0, this->rssi / s);
        std::printf("CSV,phase,%s,%d,%.2f,%.2f,%.2f,%.2f,%.1f,%.2f,%.3f,%.3f,%.1f,%.1f,%lu,%lu,%.2f,%lu,%.1f,%.0f\n", this->name, this->seconds,
                    this->mbps / s, this->complete / s, this->decoded / s, this->decode_ms / d, 16 * this->rows / d, this->repaired / s,
                    this->lost / s, this->skipped / s, this->load0 / s, this->load1 / s, static_cast<unsigned long>(this->crc_bad),
                    static_cast<unsigned long>(this->no_markers), this->chunks_lost / s, static_cast<unsigned long>(this->max_burst),
                    this->max_gap_us / 1000.0, this->rssi / s);
    }
};

void stream_controller_task(void*) {
    SplitBalancer balancer;
    int balancer_rows = 0;
    JpegRows index;
    PhaseTotals totals;
    int seen_phase = 0;
    uint64_t idle[2] = {ulTaskGetIdleRunTimeCounterForCore(0), ulTaskGetIdleRunTimeCounterForCore(1)};
    int64_t tick_at = esp_timer_get_time();

    while (true) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
        int slot = -1;
        portENTER_CRITICAL(&frames.lock);
        if (frames.pending >= 0) {
            slot = frames.decoding = frames.pending;
            frames.pending = -1;
        }
        portEXIT_CRITICAL(&frames.lock);

        if (slot >= 0) {
            const uint8_t* jpeg = frames.buf[slot];
            const size_t len = frames.len[slot];
            if (have_phase) { // replayed frames: check against the phase's CRCs; a live host's frames can't be checked
                const uint32_t crc = esp_rom_crc32_le(0, jpeg, len);
                bool known = false;
                portENTER_CRITICAL(&phase_lock);
                for (uint32_t c : phase.crc) known |= c == crc;
                portEXIT_CRITICAL(&phase_lock);
                if (!known) st.crc_bad++;
            }

            if (rx_only) {
                // diagnostic: frames are taken and dropped, so the receive path runs alone on the same link
            } else if (core1_only) { // diagnostic: core 0 only receives, core 1 decodes the whole frame
                Worker& w = workers[1];
                w.in = jpeg;
                w.in_len = len;
                w.out = stream_buffers.framebuffer;
                w.output = Output::SramDma;
                run(false, true);
                if (w.err == JPEG_ERR_OK) {
                    st.decoded++;
                    st.decode_us += static_cast<uint32_t>(w.us());
                }
            } else if (!index.parse(jpeg, len)) {
                st.no_markers++;
            } else {
                if (index.rows() != balancer_rows) {
                    balancer.reset(index.rows());
                    balancer_rows = index.rows();
                }
                const int top = balancer.split();
                const int64_t wall = decode_split(index, top, stream_buffers);
                if (wall > 0) {
                    balancer.update(workers[0], workers[1]);
                    st.decoded++;
                    st.decode_us += static_cast<uint32_t>(wall);
                    st.split_rows += top;
                }
            }
            portENTER_CRITICAL(&frames.lock);
            frames.decoding = -1;
            portEXIT_CRITICAL(&frames.lock);
        }

        const int64_t now = esp_timer_get_time();
        if (now - tick_at < 1000000) continue;
        // Once a second: this second's numbers, added to the current phase's totals
        float load[2];
        for (int c = 0; c < 2; c++) {
            const uint64_t i = ulTaskGetIdleRunTimeCounterForCore(c);
            load[c] = 100.0f * (1.0f - std::min(1.0f, static_cast<float>(i - idle[c]) / static_cast<float>(now - tick_at)));
            idle[c] = i;
        }
        tick_at = now;
        const uint32_t bytes = st.bytes.exchange(0), complete = st.complete.exchange(0), decoded = st.decoded.exchange(0);
        const uint32_t repaired = st.repaired.exchange(0), lost = st.incomplete.exchange(0) + st.missing.exchange(0);
        const uint32_t skipped = st.skipped.exchange(0), dus = st.decode_us.exchange(0), rows = st.split_rows.exchange(0);
        const uint32_t crc_bad = st.crc_bad.exchange(0), no_markers = st.no_markers.exchange(0);
        const uint32_t chunks_lost = st.chunks_lost.exchange(0), burst = st.max_burst.exchange(0), gap_us = st.max_gap_us.exchange(0);
        const int rssi = net_rssi();

        if (phase_id != seen_phase) { // a new phase started: close the previous one
            totals.print();
            totals = PhaseTotals{};
            portENTER_CRITICAL(&phase_lock);
            std::memcpy(totals.name, phase.name, sizeof(totals.name));
            portEXIT_CRITICAL(&phase_lock);
            seen_phase = phase_id;
        }
        if (!have_phase && !totals.name[0]) std::strcpy(totals.name, "live");
        if (!bytes) {
            if (totals.seconds) { // sender went quiet
                totals.print();
                totals = PhaseTotals{};
            }
            continue;
        }
        std::printf("[stream] %-16s %5.1f Mbps | rx %2lu fps, decoded %2lu fps, %5.1f ms, split %3lu | repaired %2lu, lost %lu, skipped %lu | "
                    "CPU %4.1f%% / %4.1f%% | chunks lost %lu, burst %lu, gap %.1f ms | %d dBm%s\n",
                    totals.name, bytes * 8 / 1e6, static_cast<unsigned long>(complete), static_cast<unsigned long>(decoded),
                    decoded ? dus / 1000.0 / decoded : 0.0, decoded ? static_cast<unsigned long>(16 * rows / decoded) : 0ul,
                    static_cast<unsigned long>(repaired), static_cast<unsigned long>(lost), static_cast<unsigned long>(skipped),
                    load[0], load[1], static_cast<unsigned long>(chunks_lost), static_cast<unsigned long>(burst), gap_us / 1000.0, rssi,
                    crc_bad || no_markers ? " | CRC/MARKER ERRORS" : "");
        totals.seconds++;
        totals.mbps += bytes * 8 / 1e6;
        totals.complete += complete;
        totals.decoded += decoded;
        totals.repaired += repaired;
        totals.lost += lost;
        totals.skipped += skipped;
        totals.decode_ms += dus / 1000.0;
        totals.rows += rows;
        totals.load0 += load[0];
        totals.load1 += load[1];
        totals.crc_bad += crc_bad;
        totals.no_markers += no_markers;
        totals.chunks_lost += chunks_lost;
        totals.max_burst = std::max(totals.max_burst, burst);
        totals.max_gap_us = std::max(totals.max_gap_us, gap_us);
        totals.rssi += rssi;
    }
}
}

// Decodes one stored frame (2 cores, 50/50, strips + DMA) a few times and prints the median: a fixed reference
// to compare the streaming build against the decode benchmark, and Wi-Fi on vs. off
namespace {
void calibrate(const char* when) {
    FrameStore store;
    if (!store.open()) return;
    for (const BenchFrame& f : store.frames()) {
        if (std::strcmp(f.name, "darksouls3/q60/frame_1") != 0 && std::strcmp(f.name, "tekken8/q60/frame_1") != 0) continue;
        uint8_t* jpeg = frames.buf[0]; // free at this point
        JpegRows index;
        if (!store.read(f.rst_off, f.rst_len, jpeg) || !index.parse(jpeg, f.rst_len)) continue;
        std::array<int64_t, 5> t{}, c0{}, c1{};
        for (size_t r = 0; r < t.size(); r++) {
            t[r] = decode_split(index, index.rows() / 2, stream_buffers);
            c0[r] = workers[0].us();
            c1[r] = workers[1].us();
        }
        std::sort(t.begin(), t.end());
        std::printf("[stream] calibration (%s): %s 50/50 strips+DMA %.1f ms (core0 %.1f, core1 %.1f ms, last run)\n", when,
                    f.name, t[2] / 1000.0, c0[4] / 1000.0, c1[4] / 1000.0);
    }
}
}

void stream_bench_run() {
    std::printf("\n[stream] receive + repair + decode benchmark | decoder code in %s | D-cache %d KB\n",
                esp_ptr_in_iram(reinterpret_cast<const void*>(&jpeg_dec_process)) ? "IRAM" : "flash",
                CONFIG_ESP32S3_DATA_CACHE_SIZE / 1024);
    Buffers& b = stream_buffers;
    b.slices = alloc_buffer(2 * JPEG_CAP, MALLOC_CAP_SPIRAM);
    b.framebuffer = alloc_buffer(FRAME_BYTES, MALLOC_CAP_SPIRAM);
    for (auto& f : frames.buf) f = alloc_buffer(FRAME_CAP, MALLOC_CAP_SPIRAM);
    if (!b.slices || !b.framebuffer || !frames.buf[0] || !frames.buf[1] || !frames.buf[2]) {
        std::printf("[stream] out of PSRAM\n");
        return;
    }
    std::printf("[stream] internal RAM free %u KB (largest block %u KB) at start\n",
                static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024));
    if (!start_decoders(false)) return;
    calibrate("Wi-Fi off");
    if (!net_connect_wifi()) return;
    std::printf("[stream] internal RAM free %u KB (largest block %u KB) with decoders and Wi-Fi\n",
                static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024));
    calibrate("Wi-Fi up, idle");
    std::printf("CSV,phase,name,seconds,mbps,rx_fps,decoded_fps,decode_ms,split_top_px,repaired_per_s,lost_per_s,skipped_per_s,core0_load,core1_load,crc_bad,"
                "no_markers,chunks_lost_per_s,max_burst_chunks,max_gap_ms,rssi\n");
    // Controller on core 1 below the decoders (10); receiver on core 0 above them, so receiving preempts decoding.
    // Their stacks go in PSRAM: internal RAM is nearly all used by Wi-Fi, the decoders and the strips
    if (xTaskCreatePinnedToCoreWithCaps(stream_controller_task, "stream_ctl", 8192, nullptr, 5, &controller, 1, MALLOC_CAP_SPIRAM) != pdPASS ||
        xTaskCreatePinnedToCoreWithCaps(stream_receive_task, "stream_rx", 6144, nullptr, 12, nullptr, 0, MALLOC_CAP_SPIRAM) != pdPASS) {
        std::printf("[stream] couldn't create the receive/controller tasks\n");
    }
}
