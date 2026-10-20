// host/src/host.cpp
#include "host.hpp"

#include <cstring>
#include <algorithm>
#include <iostream>
#include <format>

#include <chrono>

constexpr size_t MAX_MTU_PAYLOAD = 1200;

// When the screen is static nothing new is encoded or sent, except for this periodic re-send of the
// last frame: UDP gives no delivery guarantee, so a lost frame would otherwise stay on screen indefinitely
constexpr auto STATIC_REFRESH_INTERVAL = std::chrono::milliseconds(500);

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
                static_cast<int>(this->jpeg_quality),
                vkit::JpegInputFormat::NV12
            });

        if (!this->pipeline_ready) {
            std::cerr << "[BitStreamHost] GPU scale/encode pipeline initialization failed.\n";
            return;
        }

        std::cout << std::format("[BitStreamHost] Pipeline ready: {}x{} -> {}x{} NV12, JPEG Q{}\n",
            monitors[0].width, monitors[0].height, this->resized_width, this->resized_height, this->jpeg_quality);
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
}

bool BitStreamHost::send_payload() {
    if (this->jpeg_frame.empty()) return false;

    this->frame_sequence_id++;
    
    const uint8_t* payload_data = this->jpeg_frame.data();
    size_t total_bytes = this->jpeg_frame.size();

    size_t sent = 0;
    uint8_t chunk_idx = 0;
    uint8_t total_chunks = static_cast<uint8_t>((total_bytes + MAX_MTU_PAYLOAD - 1) / MAX_MTU_PAYLOAD);

    std::array<uint8_t, sizeof(PacketHeader) + MAX_MTU_PAYLOAD> pkt_buf;

    while (sent < total_bytes) {
        size_t chunk_len = (std::min)(MAX_MTU_PAYLOAD, total_bytes - sent);

        PacketHeader hdr{
            .magic        = PROTOCOL_MAGIC,      // 0xB3
            .msg_type     = MSG_VIDEO,           // 0x01
            .sequence_id  = this->frame_sequence_id,
            .chunk_index  = chunk_idx,
            .total_chunks = total_chunks,
            .payload_len  = static_cast<uint16_t>(chunk_len)
        };

        std::memcpy(pkt_buf.data(), &hdr, sizeof(PacketHeader));
        std::memcpy(pkt_buf.data() + sizeof(PacketHeader), payload_data + sent, chunk_len);

        // Target Device 0, Port Index 0 (ESP1_VID_PORT_CORE0 = 8080)
        this->network.send(0, 0, std::span<const uint8_t>(pkt_buf.data(), sizeof(PacketHeader) + chunk_len));

        sent += chunk_len;
        chunk_idx++;
    }

    return true;
}

void BitStreamHost::step() {
    using clock = std::chrono::steady_clock;
    auto ms = [](clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };

    auto t0 = clock::now();
    this->tick(); // DXGI capture + GPU scale
    auto t1 = clock::now();
    this->stats.steps++;
    this->stats.capture.add(ms(t1 - t0));

    // Only encode when the screen changed; otherwise the previous JPEG is still valid for a refresh
    bool refresh = false;
    if (this->captured_new_frame) {
        this->setup_payload(); // GPU JPEG encode
        this->stats.encode.add(ms(clock::now() - t1));
        this->stats.new_captures++;
    } else {
        refresh = t1 - this->last_send_time >= STATIC_REFRESH_INTERVAL;
    }

    bool sent = false;
    if (this->captured_new_frame || refresh) {
        auto t2 = clock::now();
        sent = this->send_payload();
        auto t3 = clock::now();
        if (sent) {
            this->last_send_time = t3;
            this->stats.send.add(ms(t3 - t2));
        }
    }

    this->network.poll();

    if (sent) {
        if (refresh) this->stats.refreshes++;
        this->stats.frames_sent++;
        size_t chunks = (this->jpeg_frame.size() + MAX_MTU_PAYLOAD - 1) / MAX_MTU_PAYLOAD;
        this->stats.bytes_sent += this->jpeg_frame.size() + chunks * sizeof(PacketHeader);
    }
}

std::string HostStats::format(double elapsed_sec) const {
    double avg_kb = this->frames_sent ? (this->bytes_sent / 1024.0) / this->frames_sent : 0.0;
    auto timing = [](const Timing& t) { return std::format("{:5.2f}/{:5.2f}", t.avg_ms(), t.max_ms); };

    // Timings are averaged over the steps that actually did that stage (encode/send are skipped on a static screen)
    // e.g. [Host] 12.0 fps |   6.41 Mbps |  64.9 KB/frame | new 10/60 +2 refresh | ms avg/max  capture  0.30/ 2.13  encode  1.68/ 3.45  send  1.02/ 2.94
    return std::format(
        "[Host] {:4.1f} fps | {:6.2f} Mbps | {:5.1f} KB/frame | new {:>2}/{:<2} +{} refresh | ms avg/max  capture {}  encode {}  send {}",
        this->frames_sent / elapsed_sec,
        (this->bytes_sent * 8.0) / (elapsed_sec * 1'000'000.0),
        avg_kb,
        this->new_captures, this->steps, this->refreshes,
        timing(this->capture), timing(this->encode), timing(this->send)
    );
}

size_t BitStreamHost::poll_inputs(std::span<uint8_t> out_buffer) {
    return this->network.receive(out_buffer);
}