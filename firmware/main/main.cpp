#include <cinttypes>
#include <cstdio>

#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_psram.h"
#include "esp_system.h"

#include "decode_bench.hpp"
#include "net_bench.hpp"
#include "sdkconfig.h"
#include "protocol.hpp" // from shared/include, proves the shared component is wired up

// ESP-IDF calls app_main with C linkage, so a C++ file has to export it as extern "C"
extern "C" void app_main(void) {
    esp_chip_info_t chip;
    esp_chip_info(&chip);

    uint32_t flash_bytes = 0;
    esp_flash_get_size(nullptr, &flash_bytes);

    std::printf("[BitStream] ESP32-S3 rev %d, %d cores\n", chip.revision, chip.cores);
    std::printf("[BitStream] flash %" PRIu32 " MB, PSRAM %u MB\n",
                flash_bytes / (1024 * 1024), static_cast<unsigned>(esp_psram_get_size() / (1024 * 1024)));
    std::printf("[BitStream] protocol magic 0x%02X, video ports %u/%u\n",
                PROTOCOL_MAGIC, ESP1_VID_PORT_CORE0, ESP1_VID_PORT_CORE1);

#if CONFIG_BITSTREAM_APP_NET_BENCH
    net_bench_run();
#elif CONFIG_BITSTREAM_APP_STREAM_BENCH
    stream_bench_run();
#else
    decode_bench_run();
#endif
}
