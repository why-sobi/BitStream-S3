#include "frame_store.hpp"

#include <cstdio>
#include <cstring>

namespace {
constexpr esp_partition_subtype_t FRAMES_SUBTYPE = static_cast<esp_partition_subtype_t>(0x40); // partitions.csv
constexpr size_t HEADER_SIZE = 8;  // "BSFR", u16 version, u16 count
constexpr size_t ENTRY_SIZE = 64;  // see tools/pack_frames.py

uint32_t read_u32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24); }
}

bool FrameStore::open() {
    this->partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, FRAMES_SUBTYPE, "frames");
    if (!this->partition) {
        std::printf("[bench] no `frames` partition: flash with `idf.py flash` (not app-flash) after packing\n");
        return false;
    }

    uint8_t header[HEADER_SIZE];
    if (!this->read(0, HEADER_SIZE, header) || std::memcmp(header, "BSFR", 4) != 0) {
        std::printf("[bench] `frames` partition has no frame pack: run tools/pack_frames.py, then `idf.py flash`\n");
        return false;
    }
    const uint16_t count = header[6] | (header[7] << 8);

    std::vector<uint8_t> table(ENTRY_SIZE * count);
    if (!this->read(HEADER_SIZE, table.size(), table.data())) {
        return false;
    }
    this->list.resize(count);
    for (uint16_t i = 0; i < count; i++) {
        const uint8_t* e = &table[i * ENTRY_SIZE];
        BenchFrame& f = this->list[i];
        std::memcpy(f.name, e, sizeof(f.name));
        f.name[sizeof(f.name) - 1] = '\0';
        f.quality = e[32];
        f.plain_off = read_u32(e + 36);
        f.plain_len = read_u32(e + 40);
        f.rst_off = read_u32(e + 44);
        f.rst_len = read_u32(e + 48);
    }
    return true;
}

bool FrameStore::read(uint32_t offset, uint32_t len, uint8_t* dst) const {
    return esp_partition_read(this->partition, offset, dst, len) == ESP_OK;
}
