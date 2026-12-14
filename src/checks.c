#include "checks.h"
#include "config_store.h"
#include "monitor.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/net/http/client.h>
#include <zephyr/net/socket.h>

/* Physical USB diagnostics only. This tests TCP, the HTTP parser and handlers;
 * radio delivery and phone browser behavior still require an external client. */
static uint8_t receive_buffer[1024];
static char body[2048];
static size_t body_length;
static size_t total_body;
static int response_status;
static bool complete;
static struct http_request req;
static int collect(struct http_response *rsp, enum http_final_call final, void *data)
{
    ARG_UNUSED(data);
    response_status = rsp->http_status_code;
    total_body += rsp->body_frag_len;
    size_t take = MIN(rsp->body_frag_len, sizeof(body) - 1 - body_length);
    if (take) memcpy(body + body_length, rsp->body_frag_start, take);
    body_length += take;
    body[body_length] = '\0';
    if (final == HTTP_DATA_FINAL) complete = true;
    return 0;
}
static int request(const char *path, const char *payload, int expected, const char *contains)
{
    /* A loopback request uses both a client and a server TCP context. Allow
     * closed connections to leave TIME_WAIT on this resource-limited target. */
    k_msleep(500);
    int sock = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
    if (sock < 0) return -errno;
    struct net_sockaddr_in addr = {.sin_family = NET_AF_INET, .sin_port = net_htons(80)};
    net_addr_pton(NET_AF_INET, "127.0.0.1", &addr.sin_addr);
    int rc = zsock_connect(sock, (struct net_sockaddr *)&addr, sizeof(addr));
    if (rc) { rc = -errno; zsock_close(sock); return rc; }
    const char *headers[] = {"Connection: close\r\n", NULL};
    body_length = 0; total_body = 0; response_status = 0; complete = false; body[0] = '\0';
    memset(&req, 0, sizeof(req));
    req.method = payload ? HTTP_POST : HTTP_GET;
    req.url = path; req.protocol = "HTTP/1.1"; req.host = "127.0.0.1"; req.port = "80";
    req.header_fields = headers;
    req.content_type_value = !strcmp(path, "/api/wifi") ? "application/x-www-form-urlencoded" : "application/json";
    req.payload = payload; req.payload_len = payload ? strlen(payload) : 0;
    req.response = collect; req.recv_buf = receive_buffer; req.recv_buf_len = sizeof(receive_buffer);
    rc = http_client_req(sock, &req, 10000, NULL);
    zsock_close(sock);
    if (rc < 0) return rc;
    if (!complete || response_status != expected || (contains && !strstr(body, contains))) return -EIO;
    return 0;
}
int checks_run(const struct shell *sh)
{
    struct monitor_snapshot original, snapshot;
    monitor_snapshot_get(&original);
    struct {const char *name, *path, *payload, *contains; int code;} cases[] = {
        {"page", "/", NULL, NULL, 200},
        {"status", "/api/status", NULL, "kernel_system_heap", 200},
        {"history", "/api/history", NULL, "records", 200},
        {"csv", "/api/history.csv", NULL, "psram_app_heap_free", 200},
        {"no-key-control", "/api/control", "{\"action\":\"start\"}", "true", 200},
        {"range-check", "/api/control", "{\"action\":\"period\",\"value\":1}", "false", 400},
        {"release", "/api/control", "{\"action\":\"free\"}", "true", 200},
        {"allocate-256K", "/api/control", "{\"action\":\"alloc\",\"value\":256}", "262144", 200},
        {"double-allocate", "/api/control", "{\"action\":\"alloc\",\"value\":1}", "false", 409},
        {"memory-test-64K", "/api/control", "{\"action\":\"test\",\"value\":64}", "passed", 200},
        {"release-256K", "/api/control", "{\"action\":\"free\"}", "262144", 200},
        {"wifi-status", "/api/wifi", NULL, "saved_ssid", 200},
        {"wifi-invalid-json", "/api/wifi", "{}", "false", 400},
        {"wifi-empty-ssid", "/api/wifi", "action=connect&ssid=&password=12345678&security=wpa2", "false", 400},
        {"wifi-short-password", "/api/wifi", "action=connect&ssid=test&password=123&security=wpa2", "false", 400},
        {"wifi-invalid-escape", "/api/wifi", "action=connect&ssid=%ZZ&password=12345678&security=wpa2", "false", 400},
    };
    int failed = 0;
    for (size_t i = 0; i < ARRAY_SIZE(cases); ++i) {
        int rc = request(cases[i].path, cases[i].payload, cases[i].code, cases[i].contains);
        shell_print(sh, "%s %s rc=%d status=%d", rc ? "FAIL" : "PASS", cases[i].name, rc, response_status);
        if (rc) failed++;
    }
    int private_rc = request("/api/wifi", NULL, 200, "state");
    if (strstr(body, "\"password\":") || strstr(body, "\"psk\":") || strstr(body, "\"device_key\":")) private_rc = -EIO;
    shell_print(sh, "%s wifi-response-private", private_rc ? "FAIL" : "PASS");
    failed += !!private_rc;
    static char oversized[801];
    memset(oversized, 'a', sizeof(oversized) - 1);
    private_rc = request("/api/wifi", oversized, 413, "false");
    shell_print(sh, "%s wifi-oversized-body", private_rc ? "FAIL" : "PASS");
    failed += !!private_rc;
    private_rc = request("/api/wifi", NULL, 200, "state");
    shell_print(sh, "%s wifi-after-rejected-body", private_rc ? "FAIL" : "PASS");
    failed += !!private_rc;
    int rc = request("/api/control", "{\"action\":\"stop\"}", 200, "true");
    k_msleep(30);
    monitor_snapshot_get(&snapshot);
    if (snapshot.running) rc = -EIO;
    shell_print(sh, "%s stop-state", rc ? "FAIL" : "PASS");
    failed += !!rc;
    rc = request("/api/control", "{\"action\":\"period\",\"value\":100}", 200, "true");
    k_msleep(30);
    monitor_snapshot_get(&snapshot);
    if (snapshot.running || snapshot.period_ms != 100) rc = -EIO;
    shell_print(sh, "%s change-period-while-paused", rc ? "FAIL" : "PASS");
    failed += !!rc;
    rc = request("/api/control", "{\"action\":\"start\"}", 200, "true");
    shell_print(sh, "Collecting 120 records at 100 ms (13 seconds)...");
    k_msleep(13000);
    monitor_snapshot_get(&snapshot);
    if (!snapshot.running || snapshot.period_ms != 100 || snapshot.history_count != MONITOR_HISTORY_CAPACITY) rc = -EIO;
    shell_print(sh, "%s history-wrap", rc ? "FAIL" : "PASS");
    failed += !!rc;
    rc = request("/api/history.csv", NULL, 200, "sequence");
    if (total_body < 2500) rc = -EIO;
    shell_print(sh, "%s full-csv (%zu bytes)", rc ? "FAIL" : "PASS", total_body);
    failed += !!rc;
    char restore[64];
    snprintf(restore, sizeof(restore), "{\"action\":\"period\",\"value\":%u}", original.period_ms);
    rc = request("/api/control", restore, 200, "true");
    if (!original.running) rc |= request("/api/control", "{\"action\":\"stop\"}", 200, "true");
    k_msleep(30);
    monitor_snapshot_get(&snapshot);
    if (snapshot.period_ms != original.period_ms || snapshot.running != original.running) rc = -EIO;
    shell_print(sh, "%s restore-sampling", rc ? "FAIL" : "PASS");
    failed += !!rc;
    shell_print(sh, "WEBCHECK %s (%zu cases, %d failed)", failed ? "FAIL" : "PASS", ARRAY_SIZE(cases) + 8, failed);
    return failed ? -EIO : 0;
}
