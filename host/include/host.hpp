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
#include <thread>
#include <mutex>
#include <condition_variable>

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
    uint32_t throttled{0};    // steps where a new frame was held back because the bitrate budget was spent
    uint32_t superseded{0};   // frames replaced by a newer one before the (stalled) sender got to them
    uint64_t bytes_sent{0};   // JPEG payload + parity + packet headers
    uint64_t jpeg_bytes{0};   // JPEG payload of the newly encoded frames
    uint32_t frames_encoded{0};
    Timing capture, encode, send;

    // JPEG quality of the frames encoded this interval (count = encode.count)
    uint64_t quality_sum{0};
    uint8_t quality_min{100}, quality_max{0};
    void add_quality(uint8_t q) { quality_sum += q; if (q < quality_min) quality_min = q; if (q > quality_max) quality_max = q; }

    /// @brief One-line summary of the interval, `elapsed_sec` is the wall time it covers
    std::string format(double elapsed_sec) const;
};

/// @brief Keeps the stream under a target bitrate and each JPEG under the receiver's frame-size cap. JPEG quality
/// is adjusted per frame towards whichever budget is tighter; if frames are still over the bitrate budget at the
/// quality floor, a token bucket holds frames back so FPS drops instead of the link overflowing. (The frame-size
/// cap has no such backstop: at the floor, frames go out over it and the receiver may skip some.)
struct RateControl {
    double target_bytes_per_sec{0.0}; // 0 = no bitrate cap
    double frame_budget{0.0};         // wire bytes per frame at the FPS cap
    double max_jpeg_bytes{0.0};       // JPEG size cap, from the receiver's decode speed; 0 = none
    uint8_t min_quality{30};
    uint8_t max_quality{75};
    uint8_t quality{75};              // quality the encoder is currently set to
    double credit{0.0};               // bytes that may still be sent; refills at the target rate, may go negative
    std::chrono::steady_clock::time_point last_refill{};

    bool enabled() const { return this->target_bytes_per_sec > 0.0; }           // bitrate cap (token bucket) on
    bool adapts() const { return this->enabled() || this->max_jpeg_bytes > 0.0; } // quality follows a budget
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
    bool markers_checked{false};              // first frame checked for restart markers (see setup_payload)
    uint64_t pipeline_generation{UINT64_MAX}; // canvas.generation() the scaler/encoder were built against (MAX = never built)

    uint16_t frame_sequence_id{0};

    HostStats stats;
    bool captured_new_frame{false}; // set by tick(), whether the scaler got new screen content this step
    bool frame_pending{false};      // the scaler holds a frame that hasn't been encoded + sent yet
    RateControl rate;
    bool fec_enabled{true}; // send an XOR parity packet per FEC_GROUP_SIZE chunks (see protocol.hpp)
    std::chrono::steady_clock::time_point last_handoff_time{};
    std::chrono::microseconds pacing_window{0}; // a frame's packets are spread over this long (0 = send as one burst)
    std::chrono::microseconds frame_spacing{0}; // minimum time between two frames' first packets

    // Sender thread: sending blocks when the PC's uplink pushes back (stalls of 100-500 ms on Wi-Fi), so it runs
    // apart from capture + encode. It holds at most one waiting frame and a newer one replaces it, so after a stall
    // the newest frame goes out, not a backlog that would reach the receiver bunched up.
    struct SendCounters {
        uint32_t frames{0};
        uint64_t bytes{0};
        HostStats::Timing time;
    };
    std::thread sender;               // started on the first hand-off, once pacing and FEC are configured
    std::mutex send_mutex;            // guards everything below
    std::condition_variable send_cv;
    std::vector<uint8_t> pending_jpeg; // copy of the frame waiting for the sender
    size_t pending_wire{0};            // its wire size, charged to the bitrate budget at hand-off
    bool has_pending{false};
    bool stopping{false};
    SendCounters sent;
    std::vector<uint8_t> sending_jpeg; // sender thread only: the frame being sent

private:
    void refill_credit(std::chrono::steady_clock::time_point now);
    void adapt_quality(size_t frame_bytes);
    size_t wire_size(size_t jpeg_bytes) const; // JPEG + packet headers + parity
    void hand_off(std::span<const uint8_t> jpeg);
    void send_loop();

public:
    BitStreamHost(
        size_t resized_width, 
        size_t resized_height, 
        const std::vector<Device>& devices,
        uint8_t jpeg_quality = 75,
        uint16_t host_listen_port = HOST_INPUT_PORT
    );
    ~BitStreamHost(); // stops and joins the sender thread
    BitStreamHost(const BitStreamHost&) = delete;
    BitStreamHost& operator=(const BitStreamHost&) = delete;

    void tick();
    void setup_payload();
    size_t send_payload(std::span<const uint8_t> jpeg); // sends one frame, paced; returns the bytes put on the network
    void step(); // capture, encode, hand off to the sender thread; never blocks on the network

    /// @brief Polls the host's input devices and returns the latest state. The returned data is valid until the next call to step() or poll_inputs().
    /// @param out_buffer A buffer to hold the latest input state. Must be at least 512 bytes long.
    /// @return The number of bytes written to out_buffer. Returns 0 if no new input was received since the last call
    size_t poll_inputs(std::span<uint8_t> out_buffer);

    /// @brief Cap the stream at `target_mbps` and each JPEG at `max_frame_kb` (0 disables either). Quality moves
    /// between `min_quality` and the constructor's quality; `fps_cap` sets the per-frame bitrate budget
    /// (target / fps_cap). The frame cap is for the receiver's decoder: decode time grows with JPEG size.
    void set_rate_control(double target_mbps, int fps_cap, uint8_t min_quality, double max_frame_kb = 0.0);

    /// @brief Spread each frame's packets evenly over `window` instead of bursting them, so router/Wi-Fi
    /// queues along the path don't overflow. Must stay well below the frame interval, since sending blocks.
    void set_pacing_window(std::chrono::microseconds window) { this->pacing_window = window; }

    /// @brief Never start a frame sooner than `spacing` after the previous one, so frames that queued up behind
    /// a send stall don't reach the receiver back to back. Just under the frame interval absorbs tick jitter.
    void set_frame_spacing(std::chrono::microseconds spacing) { this->frame_spacing = spacing; }

    /// @brief Toggle XOR parity packets. Costs ~12% extra bandwidth, repairs one lost chunk per group.
    void set_fec(bool enabled) { this->fec_enabled = enabled; }

    /// @brief Returns the stats accumulated since the last call and resets them
    HostStats take_stats();
};