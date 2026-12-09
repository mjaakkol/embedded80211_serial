/*
 * Wi-Fi performance (throughput) test for the host app.
 *
 * Brings up IPv4 over Wi-Fi on its own (independent of the functional E2E
 * test, and with no Bluetooth activity to disturb radio coexistence) and runs
 * zperf (iperf2-compatible) TX/RX throughput sessions against a host iperf
 * server. Parameters (server IP, ports, duration, protocol) come from Kconfig
 * (HOST_TEST_PERF_*), set at build time by scripts/run_e2e_wifi_perf.sh.
 *
 * TX (upload):  guest -> host iperf2 server   (zperf_tcp_upload / udp_upload)
 * RX (download): host iperf2 client -> guest   (zperf_tcp_download / udp_download)
 *
 * Log markers (consumed by scripts/run_e2e_wifi_perf.sh):
 *   PERF: READY ip=<addr>
 *   PERF: PRECHECK PING sent=<n> recv=<n> loss=<n>%
 *   PERF: TX PROTOCOL=<p> SERVER=<ip:port> DURATION=<s>
 *   PERF: TX PROTOCOL=<p> KBPS=<n> BYTES=<n> PACKETS=<n>
 *   PERF: RX PROTOCOL=<p> PORT=<n> LISTENING
 *   PERF: RX PROTOCOL=<p> KBPS=<n> BYTES=<n> PACKETS=<n>
 *   PERF: OK
 *   PERF: FAIL reason=<...>
 */

#ifndef E80211_HOST_PERF_TEST_H
#define E80211_HOST_PERF_TEST_H

void perf_test_start(void);

#endif /* E80211_HOST_PERF_TEST_H */