// host/src/host.cpp
#include "host.hpp"

#include <cstring>
#include <algorithm>
#include <iostream>
#include <format>
#include <thread>

#include <chrono>

constexpr size_t MAX_MTU_PAYLOAD = 1200;

// When the screen is static nothing new is encoded or sent, except for this periodic re-send of the
// last frame: UDP gives no delivery guarantee, so a lost frame would otherwise stay on screen indefinitely
constexpr auto STATIC_REFRESH_INTERVAL = std::chrono::milliseconds(500);

namespace {
    /// @brief Builds the XOR parity payload for one FEC group (format documented in protocol.hpp).
    /// add() every chunk of the group, finish() to get the payload, reset() before the next group.
    struct FecParity {
        static constexpr size_t MAX_PAYLOAD = 2 + MAX_MTU_PAYLOAD; // 2-byte length XOR + data XOR

        std::array<uint8_t, MAX_PAYLOAD> payload{};
        uint16_t length_xor{0};
        size_t longest{0};

        void add(std::span<const uint8_t> chunk) {
            // A shorter chunk acts as if zero-padded: bytes past its end are XOR-ed with 0, i.e. untouched
            for (size_t i = 0; i < chunk.size(); ++i) {
                this->payload[2 + i] ^= chunk[i];
            }
            this->length_xor ^= static_cast<uint16_t>(chunk.size());
            this->longest = (std::max)(this->longest, chunk.size());
        }

        std::span<const uint8_t> finish() {
            this->payload[0] = static_cast<uint8_t>(this->length_xor & 0xFF); // little-endian
            this->payload[1] = static_cast<uint8_t>(this->length_xor >> 8);
            return { this->payload.data(), 2 + this->longest };
        }

        void reset() {
            this->payload.fill(0);
            this->length_xor = 0;
            this->longest = 0;
        }
    };
}

BitStreamHost::BitStreamHost(
    size_t resized_width,
    size_t resized_height,
    const std::vector<Device>& devices,
    uint8_t jpeg_quality,
    uint16_t host_listen_port
) : network(devices, host_listen_port),
    resized_width(resized_width),
    resized_height(resized_height),
    jpeg_quality(jpeg_quality)
{
    this->rate.quality = this->rate.max_quality = jpeg_quality;

    // Scaler + encoder are built in tick() once the canvas has a device (and rebuilt whenever it resets)
    if (!this->canvas.init()) {
        std::cerr << "[BitStreamHost] Canvas initialization failed, will retry on capture.\n";
    }
}

void BitStreamHost::tick() { // captures and scales on the GPU, result stays in the scaler's texture
    bool new_frame = this->canvas.capture_frame();
    this->captured_new_frame = false;

    // (Re)build the GPU pipeline on first use, or after the canvas re-initialised (access loss,
    // resolution change...): every device/texture fetched before a generation change is stale.
    // A failed build is only retried on the next generation, so it doesn't spam every frame.
    if (this->canvas.generation() != this->pipeline_generation) {
        this->pipeline_generation = this->canvas.generation();
        this->has_scaled_frame = false;
        this->markers_checked = false;
        this->jpeg_frame = {};

        const auto& monitors = this->canvas.get_monitor_offsets();
        auto device = this->canvas.get_device();
        if (monitors.empty() || !device) {   // canvas not up yet, capture_frame() keeps retrying
            this->pipeline_ready = false;
            return;
        }

        // NV12 output is already 4:2:0, so the JPEG gets subsampled chroma (~2.7x smaller than BGRA/4:4:4)
        this->pipeline_ready =
            this->scaler.init(device.Get(), {
                static_cast<uint32_t>(monitors[0].width),   // primary monitor only
                static_cast<uint32_t>(monitors[0].height),
                static_cast<uint32_t>(this->resized_width),
                static_cast<uint32_t>(this->resized_height),
                vkit::ColorFormat::NV12
            }) &&
            this->encoder.init(device.Get(), {
                static_cast<uint32_t>(this->resized_width),
                static_cast<uint32_t>(this->resized_height),
                static_cast<int>(this->rate.quality), // keeps the rate controller's quality across rebuilds
                vkit::JpegInputFormat::NV12
            });

        if (!this->pipeline_ready) {
            std::cerr << "[BitStreamHost] GPU scale/encode pipeline initialization failed.\n";
            return;
        }

        std::cout << std::format("[BitStreamHost] Pipeline ready: {}x{} -> {}x{} NV12, JPEG Q{}\n",
            monitors[0].width, monitors[0].height, this->resized_width, this->resized_height, this->rate.quality);
    }

    if (new_frame) {
        auto frame = this->canvas.get_frame_texture(0);
        if (frame && this->scaler.scale_frame(this->canvas.get_context().Get(), frame.Get())) {
            this->has_scaled_frame = true;
            this->captured_new_frame = true;
        }
    }
    // else keep the last scaled frame (and its JPEG) for periodic refreshes
}

void BitStreamHost::setup_payload() {
    if (!this->pipeline_ready || !this->has_scaled_frame) {
        this->jpeg_frame = {};
        return;
    }

    // Encode straight from VRAM; only the compressed JPEG lands in RAM
    this->jpeg_frame = this->encoder.encode_texture(this->scaler.get_scaled_texture().Get());

    // The ESP32-S3 splits frames between its cores at restart markers and drops frames without them.
    // Check the first frame after each pipeline (re)build that the encoder really emitted them.
    if (!this->markers_checked && !this->jpeg_frame.empty()) {
        this->markers_checked = true;
        size_t rst = 0;
        for (size_t i = 0; i + 1 < this->jpeg_frame.size(); ++i) {
            if (this->jpeg_frame[i] == 0xFF && (this->jpeg_frame[i + 1] & 0xF8) == 0xD0) ++rst; // RST0-7
        }
        if (rst) {
            std::cout << std::format("[BitStreamHost] Restart markers: {} per frame\n", rst);
        } else {
            std::cerr << "[BitStreamHost] WARNING: the encoder emitted no restart markers, the ESP32-S3 will drop every frame\n";
        }
    }
}

BitStreamHost::~BitStreamHost() {
    {
        std::lock_guard lock(this->send_mutex);
        this->stopping = true;
    }
    this->send_cv.notify_one();
    if (this->sender.joinable()) this->sender.join();
}

size_t BitStreamHost::wire_size(size_t jpeg_bytes) const {
    // + an 8-byte header per chunk, + one parity packet (header + 2 + up to a full chunk) per FEC group
    size_t chunks = (jpeg_bytes + MAX_MTU_PAYLOAD - 1) / MAX_MTU_PAYLOAD;
    size_t groups = this->fec_enabled ? (chunks + FEC_GROUP_SIZE - 1) / FEC_GROUP_SIZE : 0;
    return jpeg_bytes + chunks * sizeof(PacketHeader) + groups * (sizeof(PacketHeader) + FecParity::MAX_PAYLOAD);
}

void BitStreamHost::hand_off(std::span<const uint8_t> jpeg) {
    size_t wire = this->wire_size(jpeg.size());
    {
        std::lock_guard lock(this->send_mutex);
        if (this->has_pending) { // the sender is still stuck on an older frame: the newest wins
            this->stats.superseded++;
            this->rate.credit += static_cast<double>(this->pending_wire); // never sent, so give its budget back
        }
        this->pending_jpeg.assign(jpeg.begin(), jpeg.end()); // jpeg_frame is only valid until the next encode
        this->pending_wire = wire;
        this->has_pending = true;
    }
    this->send_cv.notify_one();
    this->rate.credit -= static_cast<double>(wire); // parity counts towards the bitrate too

    if (!this->sender.joinable()) this->sender = std::thread(&BitStreamHost::send_loop, this);
}

void BitStreamHost::send_loop() {
    using clock = std::chrono::steady_clock;
    std::unique_lock lock(this->send_mutex);
    clock::time_point last_start{};
    while (true) {
        this->send_cv.wait(lock, [this] { return this->has_pending || this->stopping; });
        if (this->stopping) return;

        // After a stall the waiting frame would follow the late one back to back, and a receiver still decoding
        // the first drops one of them. Keep frame starts apart; a newer frame may replace the waiting one meanwhile.
        auto earliest = last_start + this->frame_spacing;
        if (clock::now() < earliest) {
            lock.unlock();
            std::this_thread::sleep_until(earliest);
            lock.lock();
            if (this->stopping) return;
        }
        last_start = clock::now();

        std::swap(this->sending_jpeg, this->pending_jpeg); // both buffers keep their capacity, no allocation per frame
        this->has_pending = false;
        lock.unlock();

        auto t0 = clock::now();
        size_t wire = this->send_payload(this->sending_jpeg);
        double ms = std::chrono::duration<double, std::milli>(clock::now() - t0).count();

        lock.lock();
        this->sent.frames++;
        this->sent.bytes += wire;
        this->sent.time.add(ms);
    }
}

HostStats BitStreamHost::take_stats() {
    HostStats out = std::exchange(this->stats, {});
    std::lock_guard lock(this->send_mutex);
    SendCounters s = std::exchange(this->sent, {});
    out.frames_sent = s.frames;
    out.bytes_sent = s.bytes;
    out.send = s.time;
    return out;
}

size_t BitStreamHost::send_payload(std::span<const uint8_t> jpeg) {
    if (jpeg.empty()) return 0;

    this->frame_sequence_id++;

    const uint8_t* payload_data = jpeg.data();
    size_t total_bytes = jpeg.size();

    size_t sent = 0;
    size_t wire_bytes = 0; // everything put on the network: headers, chunks and parity
    uint8_t chunk_idx = 0;
    uint8_t total_chunks = static_cast<uint8_t>((total_bytes + MAX_MTU_PAYLOAD - 1) / MAX_MTU_PAYLOAD);

    // Parity packets are paced like the chunks, so they count towards the frame's packet total
    size_t fec_groups = this->fec_enabled ? (total_chunks + FEC_GROUP_SIZE - 1) / FEC_GROUP_SIZE : 0;
    size_t total_packets = total_chunks + fec_groups;
    size_t packet_idx = 0;

    std::array<uint8_t, sizeof(PacketHeader) + FecParity::MAX_PAYLOAD> pkt_buf;
    FecParity parity; // XOR of the current group's chunks so far

    // Pacing: packet i is due at start + window * i / total_packets. Sleeps only happen once a packet is
    // more than 1ms early (Windows timer granularity), so packets leave in small ~1ms bursts.
    const auto pacing_start = std::chrono::steady_clock::now();

    auto send_packet = [&](uint8_t msg_type, uint8_t index, std::span<const uint8_t> payload) {
        if (this->pacing_window.count() > 0) { // spread the frame's packets over the pacing window
            // Signed maths on purpose: with size_t the duration turns unsigned, so a late packet's negative
            // `early` would wrap to a huge value and sleep_for() would never return
            auto due = pacing_start + this->pacing_window * static_cast<int64_t>(packet_idx) / static_cast<int64_t>(total_packets);
            auto early = due - std::chrono::steady_clock::now();
            if (early > std::chrono::milliseconds(1)) std::this_thread::sleep_for(early);
        }

        PacketHeader hdr{
            .magic        = PROTOCOL_MAGIC,      // 0xB3
            .msg_type     = msg_type,            // MSG_VIDEO or MSG_VIDEO_FEC
            .sequence_id  = this->frame_sequence_id,
            .chunk_index  = index,               // chunk index, or the group index for parity
            .total_chunks = total_chunks,        // video chunks only, parity not counted
            .payload_len  = static_cast<uint16_t>(payload.size())
        };

        std::memcpy(pkt_buf.data(), &hdr, sizeof(PacketHeader));
        std::memcpy(pkt_buf.data() + sizeof(PacketHeader), payload.data(), payload.size());

        // Target Device 0, Port Index 0 (ESP1_VID_PORT_CORE0 = 8080)
        this->network.send(0, 0, std::span<const uint8_t>(pkt_buf.data(), sizeof(PacketHeader) + payload.size()));

        wire_bytes += sizeof(PacketHeader) + payload.size();
        packet_idx++;
    };

    while (sent < total_bytes) {
        size_t chunk_len = (std::min)(MAX_MTU_PAYLOAD, total_bytes - sent);
        std::span<const uint8_t> chunk(payload_data + sent, chunk_len);

        send_packet(MSG_VIDEO, chunk_idx, chunk);

        if (this->fec_enabled) {
            parity.add(chunk);

            // A group closes after FEC_GROUP_SIZE chunks, or early at the frame's last chunk
            bool group_full = (chunk_idx + 1) % FEC_GROUP_SIZE == 0;
            bool last_chunk = sent + chunk_len == total_bytes;
            if (group_full || last_chunk) {
                send_packet(MSG_VIDEO_FEC, static_cast<uint8_t>(chunk_idx / FEC_GROUP_SIZE), parity.finish());
                parity.reset();
            }
        }

        sent += chunk_len;
        chunk_idx++;
    }

    return wire_bytes;
}

void BitStreamHost::set_rate_control(double target_mbps, int fps_cap, uint8_t min_quality, double max_frame_kb) {
    this->rate.target_bytes_per_sec = target_mbps > 0.0 ? target_mbps * 1'000'000.0 / 8.0 : 0.0;
    this->rate.frame_budget = this->rate.target_bytes_per_sec / (std::max)(fps_cap, 1);
    this->rate.max_jpeg_bytes = max_frame_kb > 0.0 ? max_frame_kb * 1024.0 : 0.0;
    this->rate.min_quality = (std::min)(min_quality, this->rate.max_quality);
    this->rate.credit = 2.0 * this->rate.frame_budget;
    this->rate.last_refill = {};
}

void BitStreamHost::refill_credit(std::chrono::steady_clock::time_point now) {
    if (!this->rate.enabled()) return;
    if (this->rate.last_refill == std::chrono::steady_clock::time_point{}) this->rate.last_refill = now;

    // Capped at two frames' worth, so a quiet period can't bank a burst bigger than the link absorbs
    double dt = std::chrono::duration<double>(now - this->rate.last_refill).count();
    this->rate.credit = (std::min)(this->rate.credit + dt * this->rate.target_bytes_per_sec, 2.0 * this->rate.frame_budget);
    this->rate.last_refill = now;
}

void BitStreamHost::adapt_quality(size_t frame_bytes) {
    if (!this->rate.adapts()) return;

    // The budget covers everything on the wire, so judge the frame by its wire size, not just the JPEG
    size_t wire_bytes = this->wire_size(frame_bytes);

    // Judged against the tighter budget: the bitrate's (wire bytes) or the receiver's frame-size cap (JPEG bytes).
    // Drop fast when over budget (bigger overshoot, bigger step), recover one step at a time so it doesn't oscillate
    double ratio = 0.0;
    if (this->rate.enabled()) ratio = static_cast<double>(wire_bytes) / this->rate.frame_budget;
    if (this->rate.max_jpeg_bytes > 0.0) ratio = (std::max)(ratio, static_cast<double>(frame_bytes) / this->rate.max_jpeg_bytes);
    int quality = this->rate.quality;
    if (ratio > 1.0)       quality -= std::clamp(static_cast<int>((ratio - 1.0) * 20.0) + 1, 1, 10);
    else if (ratio < 0.85) quality += 1;
    quality = std::clamp(quality, static_cast<int>(this->rate.min_quality), static_cast<int>(this->rate.max_quality));

    if (quality != this->rate.quality && this->encoder.set_quality(quality)) {
        this->rate.quality = static_cast<uint8_t>(quality);
    }
}

void BitStreamHost::step() {
    using clock = std::chrono::steady_clock;
    auto ms = [](clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };

    auto t0 = clock::now();
    this->tick(); // DXGI capture + GPU scale
    auto t1 = clock::now();
    this->stats.steps++;
    this->stats.capture.add(ms(t1 - t0));

    if (this->captured_new_frame) {
        this->stats.new_captures++;
        this->frame_pending = true; // replaces any older frame still waiting, the scaler only holds the latest
    }

    this->refill_credit(t1);
    bool budget_ok = !this->rate.enabled() || this->rate.credit > 0.0;

    // Only encode when the screen changed; otherwise the previous JPEG is still valid for a refresh
    bool encoded = false, refresh = false;
    if (this->frame_pending) {
        if (budget_ok) {
            this->setup_payload(); // GPU JPEG encode
            this->stats.encode.add(ms(clock::now() - t1));
            this->stats.add_quality(this->rate.quality);
            this->frame_pending = false;
            encoded = true;
            this->stats.jpeg_bytes += this->jpeg_frame.size();
            this->stats.frames_encoded++;
            this->adapt_quality(this->jpeg_frame.size()); // applies from the next frame
        } else {
            this->stats.throttled++;
        }
    } else {
        refresh = budget_ok && t1 - this->last_handoff_time >= STATIC_REFRESH_INTERVAL;
    }

    // The sender thread paces it out; send time, frames and bytes sent are counted there (see take_stats)
    if ((encoded || refresh) && !this->jpeg_frame.empty()) {
        this->hand_off(this->jpeg_frame);
        this->last_handoff_time = clock::now();
        if (refresh) this->stats.refreshes++;
    }

    this->network.poll();
}

std::string HostStats::format(double elapsed_sec) const {
    double avg_kb = this->frames_sent ? (this->bytes_sent / 1024.0) / this->frames_sent : 0.0;
    double jpeg_kb = this->frames_encoded ? (this->jpeg_bytes / 1024.0) / this->frames_encoded : 0.0;
    auto timing = [](const Timing& t) { return std::format("{:5.2f}/{:5.2f}", t.avg_ms(), t.max_ms); };
    std::string quality = this->encode.count
        ? std::format("Q{:>3} ({:>2}-{:<3})", this->quality_sum / this->encode.count, this->quality_min, this->quality_max)
        : std::string("Q  - (  -   )");

    // Timings are averaged over the steps that actually did that stage (encode/send are skipped on a static screen)
    // KB/frame is what went on the wire (JPEG + headers + parity), JPEG what the receiver decodes
    // e.g. [Host] 30.0 fps |  11.98 Mbps |  49.9 KB/frame (JPEG  44.0) | Q 52 (47-58 ) | new 60/60 +0 refresh, 30 throttled | ms avg/max  capture ... | 0 superseded
    return std::format(
        "[Host] {:4.1f} fps | {:6.2f} Mbps | {:5.1f} KB/frame (JPEG {:5.1f}) | {} | new {:>2}/{:<2} +{} refresh, {} throttled | ms avg/max  capture {}  encode {}  send {} | {} superseded",
        this->frames_sent / elapsed_sec,
        (this->bytes_sent * 8.0) / (elapsed_sec * 1'000'000.0),
        avg_kb, jpeg_kb,
        quality,
        this->new_captures, this->steps, this->refreshes, this->throttled,
        timing(this->capture), timing(this->encode), timing(this->send),
        this->superseded
    );
}

size_t BitStreamHost::poll_inputs(std::span<uint8_t> out_buffer) {
    return this->network.receive(out_buffer);
}