#include "web_monitor.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "esp_chip_info.h"
#include "esp_event.h"
#include "esp_flash.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_psram.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "memory_lab.h"
#include "resource_monitor.h"
#include "settings.h"
#include "management.h"
#include "network_manager.h"
#include "firmware_update.h"
#include "history_store.h"
#include "history_http.h"
#include "lwip/sockets.h"

static const char *TAG = "web_monitor";
static uint32_t s_flash_bytes;
static portMUX_TYPE s_network_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_tcp_connections;
static uint32_t s_http_requests;
static uint32_t s_http_errors;
static char s_last_peer[48] = "none";
static char s_last_uri[64] = "none";
extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");

static void peer_address(int fd, char *text, size_t capacity)
{
    struct sockaddr_storage address;
    socklen_t length = sizeof(address);
    snprintf(text, capacity, "unknown");
    if (getpeername(fd, (struct sockaddr *) &address, &length) == 0) {
        if (address.ss_family == AF_INET) {
            struct sockaddr_in *ipv4 = (struct sockaddr_in *) &address;
            inet_ntop(AF_INET, &ipv4->sin_addr, text, capacity);
        } else if (address.ss_family == AF_INET6) {
            struct sockaddr_in6 *ipv6 = (struct sockaddr_in6 *) &address;
            inet_ntop(AF_INET6, &ipv6->sin6_addr, text, capacity);
        }
    }
}

static esp_err_t connection_opened(httpd_handle_t server, int fd)
{
    (void) server;
    char peer[48] = {0};
    peer_address(fd, peer, sizeof(peer));
    portENTER_CRITICAL(&s_network_lock);
    s_tcp_connections++;
    portEXIT_CRITICAL(&s_network_lock);
    ESP_LOGI(TAG, "TCP client=%s", peer);
    return ESP_OK;
}

static void request_received(httpd_req_t *req)
{
    char peer[48] = {0}, uri[64] = {0};
    peer_address(httpd_req_to_sockfd(req), peer, sizeof(peer));
    snprintf(uri, sizeof(uri), "%.63s", req->uri);
    portENTER_CRITICAL(&s_network_lock);
    bool changed_peer = strcmp(s_last_peer, peer) != 0;
    s_http_requests++;
    memcpy(s_last_peer, peer, sizeof(peer));
    memcpy(s_last_uri, uri, sizeof(uri));
    portEXIT_CRITICAL(&s_network_lock);
    if (changed_peer || strcmp(req->uri, "/") == 0) {
        ESP_LOGI(TAG, "HTTP client=%s uri=%s", peer, req->uri);
    }
}

static esp_err_t request_error(httpd_req_t *req, httpd_err_code_t code)
{
    portENTER_CRITICAL(&s_network_lock);
    s_http_errors++;
    portEXIT_CRITICAL(&s_network_lock);
    ESP_LOGW(TAG, "HTTP parser error=%d", (int) code);
    return httpd_resp_send_err(req, code, NULL);
}

static esp_err_t json_reply(httpd_req_t *req, const char *status, const char *json)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t page_handler(httpd_req_t *req)
{
    request_received(req);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_send(req, index_html_start, index_html_end - index_html_start - 1);
}

static esp_err_t status_handler(httpd_req_t *req)
{
    request_received(req);
    monitor_status_t state;
    resource_monitor_get_status(&state);
    memory_stats_t internal, psram;
    resource_monitor_read_memory(&internal, &psram);
    wifi_sta_list_t stations = {0};
    esp_wifi_ap_get_sta_list(&stations);
    network_status_t network;
    network_get_status(&network);
    firmware_status_t firmware;
    firmware_get_status(&firmware);
    history_stats_t history;
    history_get_stats(&history);
    char router_ssid[193], version[193];
    if (!json_escape(network.ssid, router_ssid, sizeof(router_ssid)) ||
        !json_escape(firmware.version, version, sizeof(version))) return ESP_FAIL;
    /* HTTP handlers are serialized by the HTTP server task. */
    static char json[4096];
    int length = snprintf(json, sizeof(json),
        "{\"chip\":\"%s\",\"idf\":\"%s\",\"uptime_ms\":%" PRId64 ","
        "\"flash_bytes\":%" PRIu32 ",\"psram_bytes\":%zu,\"ssid\":\"%s\","
        "\"clients\":%d,\"tasks\":%u,\"running\":%s,\"period_ms\":%" PRIu32 ","
        "\"samples\":%" PRIu64 ",\"sampled_at_ms\":%" PRId64 ",\"sample_cpu\":%d,"
        "\"stack_min_bytes\":%" PRIu32 ",\"held_bytes\":%zu,"
        "\"internal\":{\"total\":%zu,\"free\":%zu,\"largest\":%zu,\"minimum\":%zu},"
        "\"psram\":{\"total\":%zu,\"free\":%zu,\"largest\":%zu,\"minimum\":%zu},"
        "\"sample_internal_free\":%zu,\"sample_psram_free\":%zu,"
        "\"router\":{\"configured\":%s,\"connected\":%s,\"ssid\":\"%s\",\"ip\":\"%s\","
        "\"state\":\"%s\",\"rssi\":%d,\"reason\":%d,\"retries\":%lu},"
        "\"firmware\":{\"version\":\"%s\",\"partition\":\"%s\",\"state\":\"%s\",\"capacity\":%zu},"
        "\"history\":{\"boot_id\":\"%s\",\"count\":%zu,\"capacity\":%zu,\"bytes\":%zu,"
        "\"oldest_seq\":%" PRIu64 ",\"newest_seq\":%" PRIu64 ",\"overwritten\":%" PRIu64 ","
        "\"recorded\":%" PRIu64 ",\"dropped_samples\":%" PRIu32 ",\"dropped_events\":%" PRIu32 ","
        "\"probe_dropped\":%" PRIu32 ",\"queue_depth\":%zu,\"queue_peak\":%zu,\"queue_capacity\":%u,"
        "\"logger_stack_min\":%" PRIu32 ",\"events_total\":%" PRIu64 ",\"wifi_disconnects\":%" PRIu32 ","
        "\"allocation_failures\":%" PRIu32 ",\"internal_threshold\":%" PRIu32 ",\"internal_low\":%s,\"psram_low\":%s}}",
        CONFIG_IDF_TARGET, esp_get_idf_version(), esp_timer_get_time() / 1000,
        s_flash_bytes, esp_psram_get_size(), network_ap_ssid(), stations.num,
        (unsigned) uxTaskGetNumberOfTasks(), state.config.running ? "true" : "false",
        state.config.period_ms, state.sample_count, state.sampled_at_ms, state.core,
        state.stack_min_bytes, memory_lab_held_bytes(),
        internal.total, internal.free, internal.largest, internal.minimum,
        psram.total, psram.free, psram.largest, psram.minimum,
        state.internal.free, state.psram.free,
        network.configured ? "true" : "false", network.connected ? "true" : "false",
        router_ssid, network.ip, network.state, network.rssi, network.reason,
        (unsigned long) network.retries, version, firmware.partition, firmware.state, firmware.capacity,
        history.boot_id, history.count, history.capacity, history.record_bytes,
        history.oldest_sequence, history.newest_sequence, history.overwritten, history.recorded,
        history.dropped_samples, history.dropped_events, history.dropped_probes,
        history.queue_depth, history.queue_peak, HISTORY_QUEUE_CAPACITY, history.logger_stack_min,
        history.event_total, history.wifi_disconnects, history.allocation_failures,
        history.internal_threshold, history.internal_low ? "true" : "false", history.psram_low ? "true" : "false");
    if (length < 0 || length >= sizeof(json)) {
        return json_reply(req, "500 Internal Server Error", "{\"ok\":false,\"message\":\"Status too large\"}");
    }
    return json_reply(req, "200 OK", json);
}

static bool query_number(const char *query, uint32_t min, uint32_t max, uint32_t *value)
{
    char text[16];
    if (httpd_query_key_value(query, "value", text, sizeof(text)) != ESP_OK || text[0] == '\0') {
        return false;
    }
    for (const char *p = text; *p; p++) {
        if (*p < '0' || *p > '9') {
            return false;
        }
    }
    errno = 0;
    unsigned long number = strtoul(text, NULL, 10);
    if (errno != 0 || number < min || number > max) {
        return false;
    }
    *value = (uint32_t) number;
    return true;
}

static esp_err_t control_handler(httpd_req_t *req)
{
    request_received(req);
    if (!management_authorized(req)) return ESP_FAIL;
    char query[128], action[16];
    if (httpd_req_get_url_query_len(req) >= sizeof(query) ||
        httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "action", action, sizeof(action)) != ESP_OK) {
        return json_reply(req, "400 Bad Request", "{\"ok\":false,\"message\":\"Invalid action\"}");
    }
    if (req->content_len != 0) {
        httpd_resp_set_hdr(req, "Connection", "close");
        json_reply(req, "400 Bad Request", "{\"ok\":false,\"message\":\"Use query parameters, no request body\"}");
        return ESP_FAIL;
    }

    monitor_status_t state;
    resource_monitor_get_status(&state);
    esp_err_t err = ESP_OK;
    uint32_t value = 0;
    size_t bytes = 0;
    int64_t elapsed_ms = 0;
    const char *message = "Done";
    if (strcmp(action, "start") == 0 || strcmp(action, "stop") == 0) {
        state.config.running = strcmp(action, "start") == 0;
        err = resource_monitor_configure(state.config);
        message = state.config.running ? "Sampling started" : "Sampling paused";
    } else if (strcmp(action, "period") == 0) {
        if (!query_number(query, MONITOR_MIN_PERIOD_MS, MONITOR_MAX_PERIOD_MS, &value)) {
            err = ESP_ERR_INVALID_ARG;
        } else {
            state.config.period_ms = value;
            err = resource_monitor_configure(state.config);
        }
        message = "Period updated; Save keeps it after restart";
    } else if (strcmp(action, "alloc") == 0 || strcmp(action, "test") == 0) {
        if (!query_number(query, 1, MEMORY_LAB_MAX_KIB, &value)) {
            err = ESP_ERR_INVALID_ARG;
        } else if (strcmp(action, "alloc") == 0) {
            err = memory_lab_allocate(value);
            bytes = err == ESP_OK ? (size_t) value * 1024U : 0;
            message = "PSRAM buffer allocated";
        } else {
            memory_test_result_t result;
            err = memory_lab_test(value, &result);
            bytes = result.bytes;
            elapsed_ms = result.elapsed_ms;
            message = "PSRAM test passed; temporary buffer released";
        }
    } else if (strcmp(action, "free") == 0) {
        bytes = memory_lab_release();
        message = "PSRAM buffer released";
    } else if (strcmp(action, "save") == 0) {
        err = settings_save(state.config.period_ms);
        message = "Period saved to NVS";
    } else if (strcmp(action, "alarm") == 0) {
        err = query_number(query, 8, 512, &value) ? history_set_internal_threshold(value) : ESP_ERR_INVALID_ARG;
        message = "Alarm threshold updated";
    } else {
        err = ESP_ERR_INVALID_ARG;
    }

    char json[256];
    if (err != ESP_OK) {
        snprintf(json, sizeof(json), "{\"ok\":false,\"message\":\"%s\"}", esp_err_to_name(err));
        const char *status = err == ESP_ERR_INVALID_ARG ? "400 Bad Request" :
                             err == ESP_ERR_INVALID_STATE ? "409 Conflict" : "503 Service Unavailable";
        return json_reply(req, status, json);
    }
    snprintf(json, sizeof(json), "{\"ok\":true,\"message\":\"%s\",\"bytes\":%zu,\"elapsed_ms\":%" PRId64 "}",
             message, bytes, elapsed_ms);
    return json_reply(req, "200 OK", json);
}

static esp_err_t history_handler(httpd_req_t *req)
{
    request_received(req);
    return history_page_handler(req);
}

static esp_err_t events_handler(httpd_req_t *req)
{
    request_received(req);
    return history_events_handler(req);
}

static esp_err_t csv_handler(httpd_req_t *req)
{
    request_received(req);
    return history_csv_handler(req);
}

esp_err_t web_monitor_start(void)
{
    ESP_ERROR_CHECK(history_http_init());
    ESP_ERROR_CHECK(esp_flash_get_size(NULL, &s_flash_bytes));
    ESP_ERROR_CHECK(network_manager_start());

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 8192;
    config.max_uri_handlers = 12;
    config.max_open_sockets = 4;
    config.lru_purge_enable = true;
    config.recv_wait_timeout = 10;
    config.send_wait_timeout = 10;
    config.open_fn = connection_opened;
    httpd_handle_t server;
    esp_err_t err = httpd_start(&server, &config);
    if (err != ESP_OK) {
        return err;
    }
    const httpd_uri_t routes[] = {
        {.uri = "/", .method = HTTP_GET, .handler = page_handler},
        {.uri = "/api/status", .method = HTTP_GET, .handler = status_handler},
        {.uri = "/api/control", .method = HTTP_POST, .handler = control_handler},
        {.uri = "/api/wifi", .method = HTTP_POST, .handler = network_wifi_handler},
        {.uri = "/api/ota", .method = HTTP_POST, .handler = firmware_upload_handler},
        {.uri = "/api/history", .method = HTTP_GET, .handler = history_handler},
        {.uri = "/api/events", .method = HTTP_GET, .handler = events_handler},
        {.uri = "/api/history.csv", .method = HTTP_GET, .handler = csv_handler},
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        err = httpd_register_uri_handler(server, &routes[i]);
        if (err != ESP_OK) {
            httpd_stop(server);
            return err;
        }
    }
    ESP_ERROR_CHECK(httpd_register_err_handler(server, HTTPD_400_BAD_REQUEST, request_error));
    ESP_ERROR_CHECK(httpd_register_err_handler(server, HTTPD_431_REQ_HDR_FIELDS_TOO_LARGE, request_error));
    ESP_LOGI(TAG, "WEB_URL=http://192.168.4.1/ (hotspot); type 'key' on USB for management");
    return ESP_OK;
}

esp_err_t web_monitor_print_network(void)
{
    if (network_ap_netif() == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_netif_ip_info_t ip;
    esp_err_t err = esp_netif_get_ip_info(network_ap_netif(), &ip);
    if (err != ESP_OK) {
        return err;
    }
    esp_netif_dhcp_status_t dhcp;
    err = esp_netif_dhcps_get_status(network_ap_netif(), &dhcp);
    if (err != ESP_OK) {
        return err;
    }
    printf("ap_ssid=%s ap_ip=" IPSTR " netmask=" IPSTR " http_port=80 dhcp=%s\n",
           network_ap_ssid(), IP2STR(&ip.ip), IP2STR(&ip.netmask),
           dhcp == ESP_NETIF_DHCP_STARTED ? "started" : "stopped");
    wifi_sta_list_t stations = {0};
    err = esp_wifi_ap_get_sta_list(&stations);
    if (err != ESP_OK) {
        return err;
    }
    printf("wifi_clients=%d\n", stations.num);
    if (stations.num > 0) {
        esp_netif_pair_mac_ip_t clients[4] = {0};
        int count = stations.num > 4 ? 4 : stations.num;
        for (int i = 0; i < count; i++) {
            memcpy(clients[i].mac, stations.sta[i].mac, sizeof(clients[i].mac));
        }
        err = esp_netif_dhcps_get_clients_by_mac(network_ap_netif(), count, clients);
        if (err != ESP_OK) {
            return err;
        }
        for (int i = 0; i < count; i++) {
            printf("client=" MACSTR " ip=" IPSTR "\n", MAC2STR(clients[i].mac), IP2STR(&clients[i].ip));
        }
    }
    network_status_t router;
    network_get_status(&router);
    printf("router_state=%s router_ssid=%s router_ip=%s rssi=%d reason=%d retries=%lu\n",
           router.state, router.ssid, router.ip, router.rssi, router.reason, (unsigned long) router.retries);
    char peer[48], uri[64];
    uint32_t connections, requests, errors;
    portENTER_CRITICAL(&s_network_lock);
    connections = s_tcp_connections;
    requests = s_http_requests;
    errors = s_http_errors;
    memcpy(peer, s_last_peer, sizeof(peer));
    memcpy(uri, s_last_uri, sizeof(uri));
    portEXIT_CRITICAL(&s_network_lock);
    printf("tcp_connections=%" PRIu32 " http_requests=%" PRIu32 " http_errors=%" PRIu32
           " last_peer=%s last_uri=%s\n", connections, requests, errors, peer, uri);
    return ESP_OK;
}

static esp_err_t check_http_route(const char *method, const char *path, const char *expected)
{
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (fd < 0) {
        return ESP_FAIL;
    }
    struct timeval timeout = {.tv_sec = 10};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_port = htons(80),
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    esp_err_t err = ESP_FAIL;
    if (connect(fd, (struct sockaddr *) &address, sizeof(address)) != 0) {
        goto finished;
    }
    char request[384];
    int length = snprintf(request, sizeof(request),
                          "%s %s HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\nContent-Length: 0\r\nX-Device-Key: %s\r\n\r\n",
                          method, path, management_key());
    for (int sent = 0; sent < length;) {
        int count = send(fd, request + sent, length - sent, 0);
        if (count <= 0) {
            goto finished;
        }
        sent += count;
    }
    char prefix[1536], chunk[512];
    size_t kept = 0, received = 0, expected_bytes = 0;
    int count;
    while ((count = recv(fd, chunk, sizeof(chunk), 0)) > 0) {
        received += (size_t) count;
        size_t copy = (size_t) count;
        if (copy > sizeof(prefix) - 1 - kept) {
            copy = sizeof(prefix) - 1 - kept;
        }
        memcpy(prefix + kept, chunk, copy);
        kept += copy;
        prefix[kept] = '\0';
        char *headers_end = strstr(prefix, "\r\n\r\n");
        char *content_length = strstr(prefix, "\r\nContent-Length:");
        if (headers_end != NULL && content_length != NULL) {
            expected_bytes = (size_t) (headers_end - prefix) + 4 +
                             strtoul(content_length + strlen("\r\nContent-Length:"), NULL, 10);
        }
        /* HTTP is framed by Content-Length, not by the peer closing TCP. */
        if (expected_bytes != 0 && received >= expected_bytes) {
            break;
        }
    }
    prefix[kept] = '\0';
    if (expected_bytes != 0 && received >= expected_bytes &&
        strstr(prefix, "HTTP/1.1 200") != NULL && strstr(prefix, expected) != NULL) {
        printf("HTTP CHECK %s %s -> PASS\n", method, path);
        err = ESP_OK;
    } else {
        printf("HTTP CHECK %s %s -> FAIL received=%zu expected=%zu first=%.100s\n",
               method, path, received, expected_bytes, prefix);
    }
finished:
    close(fd);
    return err;
}

esp_err_t web_monitor_self_check(void)
{
    esp_err_t err = check_http_route("GET", "/", "<title>S3 Lab");
    if (err == ESP_OK) {
        err = check_http_route("GET", "/api/status", "\"psram_bytes\":8388608");
    }
    if (err == ESP_OK) {
        err = check_http_route("POST", "/api/control?action=test&value=256", "\"ok\":true");
    }
    if (err == ESP_OK) {
        err = check_http_route("GET", "/api/history?limit=1", "\"records\":[");
    }
    if (err == ESP_OK) {
        err = check_http_route("GET", "/api/events", "\"events\":[");
    }
    if (err == ESP_OK) {
        puts("HTTP CHECK PASS (local TCP; use a phone to verify the Wi-Fi link)");
    }
    return err;
}
