// host/include/host.hpp
#pragma once

#include "network.hpp"

// Vkit includes
#include "canvas.hpp"
#include "scaler.hpp"
#include "encoder.hpp"

#include "shared/include/protocol.hpp"

#include <vector>
#include <cstdint>
#include <cstddef>
#include <span>
#include <utility>
#include <string>
#include <chrono>

/// @brief Per-interval timing + throughput counters, accumulated by step() and drained by take_stats()
struct HostStats {
    struct Timing {
        uint32_t count{0};
        double total_ms{0.0}, max_ms{0.0};
        void add(double ms) { count++; total_ms += ms; if (ms > max_ms) max_ms = ms; }
        double avg_ms() const { return count ? total_ms / count : 0.0; }
    };

    uint32_t steps{0};
    uint32_t frames_sent{0};
    uint32_t new_captures{0}; // frames where the screen actually changed and got scaled
    uint32_t refreshes{0};    // unchanged frames re-sent so a lost frame can't stay on screen
    uint64_t bytes_sent{0};   // JPEG payload + packet headers
    Timing capture, encode, send;

    /// @brief One-line summary of the interval, `elapsed_sec` is the wall time it covers
    std::string format(double elapsed_sec) const;
};

/// @brief To tell which is the base path for the BitStreamHost to use for scaling and encoding (CPU or GPU)
enum class PATH: uint8_t {
    CPU,
    GPU
};

class BitStreamHost {
    // GPU acceleration components
    vkit::Canvas canvas;
    vkit::Scaler scaler;
    vkit::JpegEncoder encoder;

    NetworkEngine network;

    std::span<const uint8_t> jpeg_frame; // View into the encoder's output buffer, valid until the next encode

    size_t resized_width{0},  resized_height{0};
    uint8_t jpeg_quality{75};

    bool pipeline_ready{false};               // scaler + encoder initialised on the canvas's current device
    bool has_scaled_frame{false};             // scaler holds at least one frame to encode
    uint64_t pipeline_generation{UINT64_MAX}; // canvas.generation() the scaler/encoder were built against (MAX = never built)

    uint16_t frame_sequence_id{0};

    HostStats stats;
    bool captured_new_frame{false}; // set by tick(), whether the scaler got new screen content this step
    std::chrono::steady_clock::time_point last_send_time{};

public:
    BitStreamHost(
        size_t resized_width, 
        size_t resized_height, 
        const std::vector<Device>& devices,
        uint8_t jpeg_quality = 75,
        uint16_t host_listen_port = HOST_INPUT_PORT
    );

    void tick();
    void setup_payload();
    bool send_payload();
    void step();

    size_t poll_inputs(std::span<uint8_t> out_buffer);

    /// @brief Returns the stats accumulated since the last call and resets them
    HostStats take_stats() { return std::exchange(this->stats, {}); }
};