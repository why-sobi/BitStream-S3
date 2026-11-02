#pragma once

// UDP receive benchmark: joins the Wi-Fi network from menuconfig ("BitStream network benchmark"), listens on
// CONFIG_BENCH_NET_PORT and reports received Mbps, packet loss and CPU load per core while tests/udp_blast.py sends
// paced packets at rising rates. Prints readable lines plus CSV rows (prefix "CSV,").
void net_bench_run();

// Joins the configured Wi-Fi network (power save off) and prints the IP; false if it couldn't. Used by other benchmarks.
bool net_connect_wifi();

// The connected AP's signal strength in dBm, 0 if not connected
int net_rssi();
