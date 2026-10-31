#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

#include "esp_partition.h"

// One test frame as packed by tools/pack_frames.py: the host's JPEG as-is ("plain") and the same
// frame with a restart marker every block row ("rst")
struct BenchFrame {
    char name[32];  // e.g. "tekken8/q60/frame_1"
    uint8_t quality;
    uint32_t plain_off, plain_len;
    uint32_t rst_off, rst_len;
};

// Reads the frame index and JPEG bytes from the `frames` flash partition
class FrameStore {
public:
    bool open();
    const std::vector<BenchFrame>& frames() const { return this->list; }
    bool read(uint32_t offset, uint32_t len, uint8_t* dst) const;

private:
    const esp_partition_t* partition = nullptr;
    std::vector<BenchFrame> list;
};
