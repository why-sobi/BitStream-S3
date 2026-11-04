#include "host.hpp"
#include <thread>
#include <chrono>
#include <iostream>
#include <string>
#include <format>
#include <vector>

#include <windows.h>
#include <timeapi.h>
#include <immintrin.h> // For _mm_pause()

#pragma comment(lib, "winmm.lib")

void print_usage(const char* prog_name) {
    std::cout << "Usage: " << prog_name << " [options]\n"
              << "Options:\n"
              << "  -i, --ip <string>              Target IP address (default: 127.0.0.1)\n"
              << "  -w, --width <int>              Target width (default: 800)\n"
              << "  -h, --height <int>             Target height (default: 480)\n"
              << "  -max-q, --max-quality <int>    JPEG quality 1-100, the ceiling when rate control is on (default: 70)\n"
              << "  -min-q, --min-quality <int>    Rate control quality floor, below it FPS drops instead (default: 30)\n"
              << "  -b, --bitrate <Mbps>           Target bitrate incl. FEC parity, 0 = off / fixed quality (default: 13.5)\n"
              << "  -fkb, --max-frame-kb <KB>      JPEG size cap for the receiver's decoder, 0 = off (default: 0; ESP32-S3: 44)\n"
              << "  -f, --fps <int>                Target FPS cap (default: 60)\n"
              << "  --no-pace                      Send each frame as one burst instead of pacing its packets\n"
              << "  --no-fec                       Don't send XOR parity packets (saves ~12% bandwidth, loses loss recovery)\n"
              << "  --help                         Show this help message\n";
}

int main(int argc, char* argv[]) {
    std::cout << std::unitbuf; // flush every write, so logs stay live when redirected to a file/pipe

    // 1. Default CLI Configuration Parameters
    std::string ip = "127.0.0.1";
    int width = 800;
    int height = 480;
    int quality = 70; // Recommended Q70 for stable ~13 Mbps Wi-Fi stream
    int target_fps = 60;
    bool pace = true;
    bool fec = true;
    double bitrate_mbps = 13.5; // ~12 Mbps of video + ~12% FEC parity, leaves the ESP32-S3 time to decode
    int min_quality = 30;
    double max_frame_kb = 0.0; // decode time grows with JPEG size, so a slow receiver needs a cap besides the bitrate

    // 2. Simple Command-Line Argument Parser
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if ((arg == "-i" || arg == "--ip") && i + 1 < argc) {
            ip = argv[++i];
        } else if ((arg == "-w" || arg == "--width") && i + 1 < argc) {
            width = std::stoi(argv[++i]);
        } else if ((arg == "-h" || arg == "--height") && i + 1 < argc) {
            height = std::stoi(argv[++i]);
        } else if ((arg == "-max-q" || arg == "--max-quality") && i + 1 < argc) {
            quality = std::stoi(argv[++i]);
        } else if ((arg == "-min-q" || arg == "--min-quality") && i + 1 < argc) {
            min_quality = std::stoi(argv[++i]);
        } else if ((arg == "-f" || arg == "--fps") && i + 1 < argc) {
            target_fps = std::stoi(argv[++i]);
        } else if ((arg == "-b" || arg == "--bitrate") && i + 1 < argc) {
            bitrate_mbps = std::stod(argv[++i]);
        } else if ((arg == "-fkb" || arg == "--max-frame-kb") && i + 1 < argc) {
            max_frame_kb = std::stod(argv[++i]);
        } else if (arg == "--no-pace") {
            pace = false;
        } else if (arg == "--no-fec") {
            fec = false;
        } else if (arg == "--help") {
            print_usage(argv[0]);
            return 0;
        }
    }

    std::cout << "========================================\n"
              << " BitStreamHost Configuration\n"
              << " - Target IP Address : " << ip << "\n"
              << " - Resolution        : " << width << "x" << height << "\n"
              << " - Target FPS        : " << target_fps << "\n"
              << " - JPEG Quality      : " << (bitrate_mbps > 0 || max_frame_kb > 0 ? std::to_string(min_quality) + "-" : "") << quality << "\n"
              << " - Target Bitrate    : " << (bitrate_mbps > 0 ? std::format("{:g} Mbps", bitrate_mbps) : "off (fixed quality)") << "\n"
              << " - Max Frame Size    : " << (max_frame_kb > 0 ? std::format("{:g} KB JPEG", max_frame_kb) : "off") << "\n"
              << " - Packet Pacing     : " << (pace ? "on (half frame interval)" : "off (burst)") << "\n"
              << " - FEC Parity        : " << (fec ? std::format("on (1 per {} chunks)", FEC_GROUP_SIZE) : "off") << "\n"
              << "========================================\n";

    // Request 1ms scheduler granularity from Windows OS
    timeBeginPeriod(1);

    const auto frame_duration = std::chrono::microseconds(1000000 / target_fps);

    std::vector<Device> targets = {
        {
            .ip = ip,
            .ports = { ESP1_VID_PORT_CORE0 }
        }
    };

    BitStreamHost host(
        width, height,
        targets,
        quality,
        HOST_INPUT_PORT
    );

    host.set_rate_control(bitrate_mbps, target_fps, static_cast<uint8_t>(min_quality), max_frame_kb);
    host.set_fec(fec);

    // Spread each frame's packets over half the frame interval; the other half is left for capture + encode
    host.set_pacing_window(pace ? frame_duration / 2 : std::chrono::microseconds(0));
    // ESP32-S3: ~25 ms decode per frame, so two frames closer than that cost one of them
    host.set_frame_spacing(pace ? frame_duration * 9 / 10 : std::chrono::microseconds(0));

    std::cout << "[BitStreamHost] Starting streaming loop...\n";

    auto stats_start = std::chrono::high_resolution_clock::now();
    auto target_time = stats_start; // ticks sit on a fixed grid, so a short overrun is made up on the next tick

    while (true) {
        host.step();

        // Print streaming stats once per second
        auto now = std::chrono::high_resolution_clock::now();
        double elapsed_sec = std::chrono::duration<double>(now - stats_start).count();
        if (elapsed_sec >= 1.0) {
            std::cout << host.take_stats().format(elapsed_sec) << std::endl; // flushed so redirected logs stay live
            stats_start = now;
        }

        // 3. High-Precision Frame Pacing Engine (Sleep + Spin-Wait)
        auto frame_end = std::chrono::high_resolution_clock::now();
        target_time += frame_duration;
        // More than a tick behind (a hitch): resync instead of firing a burst of ticks to catch up
        if (frame_end - target_time > frame_duration) target_time = frame_end;

        if (target_time > frame_end) {
            auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(target_time - frame_end);

            // Coarse Sleep: Yield CPU if remaining time is greater than 1.5ms
            if (remaining > std::chrono::microseconds(1500)) {
                std::this_thread::sleep_for(remaining - std::chrono::microseconds(1500));
            }

            // Fine Spin-Wait: Lock to exact microsecond frame boundary
            while (std::chrono::high_resolution_clock::now() < target_time) {
                #if defined(_M_X64) || defined(_M_IX86)
                _mm_pause(); // Yield pipeline execution unit inside spinlock
                #endif
            }
        }
    }

    timeEndPeriod(1);
    return 0;
}