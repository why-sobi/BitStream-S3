#include "jpeg_slice.hpp"

#include <algorithm>
#include <cstring>

namespace {
bool is_rst(uint8_t marker) { return marker >= 0xD0 && marker <= 0xD7; }

// SOF markers other than SOF0 (baseline) and the non-SOF codes sharing the 0xC_ range (DHT, JPG, DAC)
bool is_unsupported_sof(uint8_t marker) {
    return marker >= 0xC1 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC;
}
}

bool JpegRows::parse(const uint8_t* data, size_t len) {
    this->jpeg = data;
    this->scan_start = this->height_pos = this->eoi_pos = 0;
    this->row_start.clear();
    if (len < 4 || data[0] != 0xFF || data[1] != 0xD8) {
        return false;
    }

    // Walk the header segments (FF xx, 16-bit length) up to the start of scan
    int width = 0, height = 0, h_max = 0, v_max = 0;
    uint16_t restart_interval = 0;
    for (size_t i = 2; i + 4 <= len;) {
        if (data[i] != 0xFF) {
            return false;
        }
        const uint8_t marker = data[i + 1];
        if (marker == 0xFF) { // fill byte
            i++;
            continue;
        }
        const size_t seg_len = (data[i + 2] << 8) | data[i + 3];
        if (i + 2 + seg_len > len || is_unsupported_sof(marker)) {
            return false;
        }
        if (marker == 0xC0) { // SOF0: precision, height, width, components (id, sampling HV, quant table)
            this->height_pos = i + 5;
            height = (data[i + 5] << 8) | data[i + 6];
            width = (data[i + 7] << 8) | data[i + 8];
            for (int c = 0; c < data[i + 9]; c++) {
                const uint8_t sampling = data[i + 11 + 3 * c];
                h_max = std::max(h_max, sampling >> 4);
                v_max = std::max(v_max, sampling & 0x0F);
            }
        } else if (marker == 0xDD) { // DRI: restart interval in MCUs
            restart_interval = (data[i + 4] << 8) | data[i + 5];
        } else if (marker == 0xDA) { // SOS: entropy-coded data follows the segment
            this->scan_start = i + 2 + seg_len;
            break;
        }
        i += 2 + seg_len;
    }
    if (!this->scan_start || !this->height_pos || !h_max || !v_max) {
        return false;
    }

    this->mcu_height = 8 * v_max;
    this->image_height = height;
    const int mcus_per_row = (width + 8 * h_max - 1) / (8 * h_max);
    const int block_rows = (height + this->mcu_height - 1) / this->mcu_height;
    if (restart_interval != mcus_per_row) {
        return false; // needs exactly one restart marker per block row
    }

    // Inside entropy-coded data a literal 0xFF is stuffed as FF 00, so FF D0..D7 / FF D9 are always markers
    this->row_start.push_back(this->scan_start);
    for (size_t i = this->scan_start; i + 1 < len; i++) {
        if (data[i] != 0xFF) {
            continue;
        }
        const uint8_t marker = data[i + 1];
        if (is_rst(marker)) {
            this->row_start.push_back(i + 2);
            i++;
        } else if (marker == 0xD9) {
            this->eoi_pos = i;
            break;
        } else if (marker == 0x00) {
            i++;
        }
    }
    return this->eoi_pos && this->rows() == block_rows;
}

size_t JpegRows::build_slice(int first, int count, uint8_t* out, size_t out_cap) const {
    if (first < 0 || count <= 0 || first + count > this->rows()) {
        return 0;
    }
    // A row's data ends where the next row's RST marker (2 bytes) begins; the last row ends at EOI
    const size_t data_begin = this->row_start[first];
    const size_t data_end = first + count < this->rows() ? this->row_start[first + count] - 2 : this->eoi_pos;
    const size_t total = this->scan_start + (data_end - data_begin) + 2;
    if (total > out_cap) {
        return 0;
    }

    std::memcpy(out, this->jpeg, this->scan_start);
    const int height = std::min(count * this->mcu_height, this->image_height - first * this->mcu_height);
    out[this->height_pos] = static_cast<uint8_t>(height >> 8);
    out[this->height_pos + 1] = static_cast<uint8_t>(height & 0xFF);

    std::memcpy(out + this->scan_start, this->jpeg + data_begin, data_end - data_begin);
    for (int r = 1; r < count; r++) { // a decoder expects RST0, RST1, ... RST7, RST0 ... from the slice's start
        const size_t marker = this->row_start[first + r] - 2 - data_begin + this->scan_start;
        out[marker + 1] = static_cast<uint8_t>(0xD0 + ((r - 1) & 7));
    }
    out[total - 2] = 0xFF;
    out[total - 1] = 0xD9;
    return total;
}
