#include "net_bench.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "esp_event.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

namespace {
// Packet header written by tests/udp_blast.py (little-endian), the rest of the packet is padding
struct __attribute__((packed)) BlastHeader {
    char magic[2];          // "UB"
    uint8_t step;           // which rate step of the sweep this packet belongs to
    uint8_t reserved;
    uint16_t rate_tenths;   // offered rate of this step, in tenths of Mbps
    uint16_t reserved2;
    uint32_t seq;           // 0, 1, 2, ... within the step
};

EventGroupHandle_t wifi_bits;
constexpr EventBits_t GOT_IP = BIT0;
volatile bool switching_ap = false; // connect_wifi() is moving to another AP: don't reconnect on the disconnect

void on_event(void*, esp_event_base_t base, int32_t id, void*) {
    if (base == WIFI_EVENT && (id == WIFI_EVENT_STA_START || id == WIFI_EVENT_STA_DISCONNECTED)) {
        if (!switching_ap) esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(wifi_bits, GOT_IP);
    }
}

bool connect_wifi() {
    esp_err_t err = nvs_flash_init(); // the Wi-Fi driver keeps calibration data in NVS
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err != ESP_OK || std::strlen(CONFIG_BENCH_WIFI_SSID) == 0) {
        std::printf("[net] no NVS or no SSID configured (see bench/configs/wifi.local.defaults)\n");
        return false;
    }
    wifi_bits = xEventGroupCreate();
    esp_netif_init();
    esp_event_loop_create_default();
    esp_netif_t* netif = esp_netif_create_default_wifi_sta();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&init);
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, nullptr);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, nullptr);

    wifi_config_t cfg = {};
    std::strncpy(reinterpret_cast<char*>(cfg.sta.ssid), CONFIG_BENCH_WIFI_SSID, sizeof(cfg.sta.ssid));
    std::strncpy(reinterpret_cast<char*>(cfg.sta.password), CONFIG_BENCH_WIFI_PASSWORD, sizeof(cfg.sta.password));
    // Scan every channel and join the strongest AP: on a multi-AP network the default joins the first one heard
    cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    if (std::strlen(CONFIG_BENCH_WIFI_STATIC_IP) > 0) { // the netif posts GOT_IP itself on association
        esp_netif_dhcpc_stop(netif);
        esp_netif_ip_info_t fixed = {};
        fixed.ip.addr = esp_ip4addr_aton(CONFIG_BENCH_WIFI_STATIC_IP);
        fixed.gw.addr = esp_ip4addr_aton(CONFIG_BENCH_WIFI_GATEWAY);
        fixed.netmask.addr = esp_ip4addr_aton(CONFIG_BENCH_WIFI_NETMASK);
        esp_netif_set_ip_info(netif, &fixed);
        std::printf("[net] fixed IP %s (no DHCP)\n", CONFIG_BENCH_WIFI_STATIC_IP);
    }
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &cfg);
    esp_wifi_start();
    esp_wifi_set_ps(WIFI_PS_NONE); // power save off: otherwise the radio sleeps between beacons and packets queue up

    std::printf("[net] joining \"%s\" ...\n", CONFIG_BENCH_WIFI_SSID);
    // Some APs of a multi-AP network associate but never answer DHCP (seen on campus): after 8 s without an IP,
    // move to the strongest AP of the same network not tried yet
    uint8_t tried[4][6] = {};
    int n_tried = 0;
    while (!(xEventGroupWaitBits(wifi_bits, GOT_IP, pdFALSE, pdTRUE, pdMS_TO_TICKS(8000)) & GOT_IP)) {
        wifi_ap_record_t cur = {};
        if (esp_wifi_sta_get_ap_info(&cur) == ESP_OK && n_tried < 4) std::memcpy(tried[n_tried++], cur.bssid, 6);
        if (n_tried >= 4) {
            std::printf("[net] couldn't join: no IP from %d APs\n", n_tried);
            return false;
        }
        wifi_scan_config_t scan = {};
        scan.ssid = cfg.sta.ssid;
        uint16_t n = 0;
        wifi_ap_record_t aps[16];
        if (esp_wifi_scan_start(&scan, true) == ESP_OK) {
            n = 16;
            esp_wifi_scan_get_ap_records(&n, aps);
        }
        const wifi_ap_record_t* best = nullptr;
        for (int i = 0; i < n; i++) {
            bool seen = false;
            for (int t = 0; t < n_tried; t++) seen |= std::memcmp(aps[i].bssid, tried[t], 6) == 0;
            if (!seen && (!best || aps[i].rssi > best->rssi)) best = &aps[i];
        }
        if (!best) {
            std::printf("[net] no IP and no other AP to try\n");
            return false;
        }
        std::printf("[net] no IP after 8 s, trying AP %02x:%02x:%02x:%02x:%02x:%02x (channel %d, %d dBm)\n", best->bssid[0],
                    best->bssid[1], best->bssid[2], best->bssid[3], best->bssid[4], best->bssid[5], best->primary, best->rssi);
        switching_ap = true;
        esp_wifi_disconnect();
        cfg.sta.bssid_set = true;
        std::memcpy(cfg.sta.bssid, best->bssid, 6);
        esp_wifi_set_config(WIFI_IF_STA, &cfg);
        switching_ap = false;
        esp_wifi_connect();
    }
    esp_netif_ip_info_t ip = {};
    esp_netif_get_ip_info(netif, &ip);
    wifi_ap_record_t ap = {};
    esp_wifi_sta_get_ap_info(&ap);
    wifi_bandwidth_t bw = WIFI_BW20;
    esp_wifi_get_bandwidth(WIFI_IF_STA, &bw);
    std::printf("[net] connected: IP " IPSTR " | channel %d, %s, RSSI %d dBm | power save off\n", IP2STR(&ip.ip),
                ap.primary, bw == WIFI_BW40 ? "40 MHz" : "20 MHz", ap.rssi);
    std::printf("[net] send with: python tests/udp_blast.py --ip " IPSTR " --port %d\n", IP2STR(&ip.ip), CONFIG_BENCH_NET_PORT);
    return true;
}

int rssi() {
    wifi_ap_record_t ap = {};
    return esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
}

// CPU load per core from how much of the interval each core's idle task got to run
struct CpuLoad {
    uint64_t idle[2] = {};
    int64_t at = 0;
    void start() {
        for (int c = 0; c < 2; c++) this->idle[c] = ulTaskGetIdleRunTimeCounterForCore(c);
        this->at = esp_timer_get_time();
    }
    // Load in % per core since start(); restarts the interval
    void sample(float out[2]) {
        const int64_t now = esp_timer_get_time();
        for (int c = 0; c < 2; c++) {
            const uint64_t idle = ulTaskGetIdleRunTimeCounterForCore(c);
            const double frac = static_cast<double>(idle - this->idle[c]) / static_cast<double>(now - this->at);
            out[c] = static_cast<float>(100.0 * (1.0 - std::min(frac, 1.0)));
            this->idle[c] = idle;
        }
        this->at = now;
    }
};

struct Step {
    int id = -1;
    float offered = 0;
    uint32_t received = 0, max_seq = 0, reordered = 0, last_seq = 0;
    uint64_t bytes = 0;
    int64_t first_us = 0, last_us = 0;
    double load_sum[2] = {};
    int load_n = 0;
};

void report_step(const Step& s) {
    if (s.id < 0 || s.received == 0) return;
    const uint32_t sent = s.max_seq + 1; // from the highest sequence number seen
    const double secs = (s.last_us - s.first_us) / 1e6;
    const double mbps = secs > 0 ? s.bytes * 8 / secs / 1e6 : 0;
    const double loss = 100.0 * (sent - s.received) / sent;
    const double l0 = s.load_n ? s.load_sum[0] / s.load_n : 0, l1 = s.load_n ? s.load_sum[1] / s.load_n : 0;
    std::printf("[net] step %2d: offered %5.1f Mbps | received %5.1f Mbps | loss %5.2f%% (%lu of %lu) | reordered %lu | "
                "CPU core0 %4.1f%% core1 %4.1f%%\n",
                s.id, s.offered, mbps, loss, static_cast<unsigned long>(sent - s.received), static_cast<unsigned long>(sent),
                static_cast<unsigned long>(s.reordered), l0, l1);
    std::printf("CSV,step,%d,%.1f,%.2f,%lu,%lu,%lu,%.1f,%.1f,%d\n", s.id, s.offered, mbps, static_cast<unsigned long>(sent),
                static_cast<unsigned long>(s.received), static_cast<unsigned long>(s.reordered), l0, l1, rssi());
}

void receive_task(void*) {
    const int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(CONFIG_BENCH_NET_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (sock < 0 || bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        std::printf("[net] socket/bind failed\n");
        vTaskDelete(nullptr);
    }
    timeval tv = {0, 200 * 1000}; // wake up at least every 200 ms to report
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    std::printf("[net] listening on UDP %d\n", CONFIG_BENCH_NET_PORT);
    std::printf("CSV,step,step,offered_mbps,received_mbps,sent,received,reordered,core0_load,core1_load,rssi\n");

    static uint8_t buf[2048];
    Step step;
    CpuLoad load;
    load.start();
    int64_t next_tick = esp_timer_get_time() + 1000000;
    uint32_t sec_packets = 0;
    uint64_t sec_bytes = 0;

    while (true) {
        const int n = recv(sock, buf, sizeof(buf), 0);
        const int64_t now = esp_timer_get_time();
        if (n >= static_cast<int>(sizeof(BlastHeader))) {
            BlastHeader h;
            std::memcpy(&h, buf, sizeof(h));
            if (h.magic[0] == 'U' && h.magic[1] == 'B') {
                if (h.step != step.id) { // a new step: report the finished one
                    report_step(step);
                    step = Step{};
                    step.id = h.step;
                    step.offered = h.rate_tenths / 10.0f;
                    step.first_us = now;
                    load.start();
                }
                if (step.received && h.seq < step.last_seq) step.reordered++;
                step.last_seq = h.seq;
                step.max_seq = std::max(step.max_seq, h.seq);
                step.received++;
                step.bytes += n;
                step.last_us = now;
                sec_packets++;
                sec_bytes += n;
            }
        }
        if (now >= next_tick) { // once a second: rate and CPU load
            float l[2];
            load.sample(l);
            if (sec_packets) {
                step.load_sum[0] += l[0];
                step.load_sum[1] += l[1];
                step.load_n++;
                std::printf("[net]   %5.1f Mbps, %4lu pkt/s | CPU core0 %4.1f%% core1 %4.1f%% | RSSI %d\n", sec_bytes * 8 / 1e6,
                            static_cast<unsigned long>(sec_packets), l[0], l[1], rssi());
            } else if (step.id >= 0 && now - step.last_us > 2000000) { // sender went quiet: close the step
                report_step(step);
                step = Step{};
            }
            sec_packets = 0;
            sec_bytes = 0;
            next_tick = now + 1000000;
        }
    }
}
}

void net_bench_run() {
    if (!connect_wifi()) return;
    // Receive on core 0, next to the Wi-Fi and lwIP tasks, where the real receiver will run; core 1 stays free
    xTaskCreatePinnedToCore(receive_task, "udp_rx", 6144, nullptr, 12, nullptr, 0);
}

bool net_connect_wifi() { return connect_wifi(); }

int net_rssi() { return rssi(); }
