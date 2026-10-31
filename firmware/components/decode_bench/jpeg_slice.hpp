#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

// Splits a baseline JPEG that has a restart marker at the start of every block row (RST, see
// docs/restart_markers.md) into standalone JPEGs of whole block rows, without decoding anything.
// A slice = the original headers with the height patched + that slice's rows of entropy-coded data,
// with its restart markers renumbered so they start again at RST0, + EOI.
class JpegRows {
public:
    // Indexes the block rows of `jpeg`. Fails unless the restart interval is exactly one block row.
    bool parse(const uint8_t* jpeg, size_t len);

    int rows() const { return static_cast<int>(this->row_start.size()); }
    int row_height() const { return this->mcu_height; } // pixels per block row (16 for 4:2:0)

    // Writes rows [first, first + count) as a standalone JPEG into `out`; returns its size, 0 if it doesn't fit
    size_t build_slice(int first, int count, uint8_t* out, size_t out_cap) const;

private:
    const uint8_t* jpeg = nullptr;
    size_t scan_start = 0;            // first byte of entropy-coded data (= end of the headers)
    size_t height_pos = 0;            // offset of the 16-bit image height inside SOF0
    size_t eoi_pos = 0;               // offset of the EOI marker (FF D9)
    int mcu_height = 0;
    int image_height = 0;
    std::vector<uint32_t> row_start;  // offset where each block row's data begins (just after its RST marker)
};
