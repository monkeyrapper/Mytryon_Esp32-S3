#include "network_manager.h"
#include <stdio.h>
#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "management.h"
#include "nvs.h"
#include "history_store.h"

typedef struct { char ssid[33], password[64]; } credentials_t;
static const char *TAG = "network";
static SemaphoreHandle_t s_mutex;
static credentials_t s_credentials;
static network_status_t s_status;
static uint32_t s_generation = 1;
static bool s_started;
static int64_t s_retry_at, s_deadline;
static char s_ap_ssid[33];
static esp_netif_t *s_ap;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }
static void lock(void) { xSemaphoreTake(s_mutex, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s_mutex); }

static void retry_later(void)
{
    unsigned shift = s_status.retries < 5 ? s_status.retries : 5;
    unsigned seconds = 1U << shift;
    if (seconds > 30) seconds = 30;
    s_status.retries++;
    s_retry_at = now_ms() + seconds * 1000;
    s_deadline = 0;
    snprintf(s_status.state, sizeof(s_status.state), "retry_wait");
}

static void network_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void) arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        lock(); s_started = true; unlock();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *event = data;
        lock();
        s_status.connected = false;
        s_status.ip[0] = 0;
        if (s_status.configured && event->ssid_len == strlen(s_credentials.ssid) &&
            memcmp(event->ssid, s_credentials.ssid, event->ssid_len) == 0) {
            s_status.reason = event->reason;
            history_note(HISTORY_WIFI_DISCONNECTED, event->reason);
            retry_later();
            ESP_LOGW(TAG, "Router disconnected reason=%u; retry=%lu", event->reason,
                     (unsigned long) s_status.retries);
        }
        unlock();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = data;
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) return;
        lock();
        if (s_status.configured && memcmp(ap.ssid, s_credentials.ssid, strlen(s_credentials.ssid)) == 0) {
            s_status.connected = true;
            history_note(HISTORY_WIFI_CONNECTED, ap.rssi);
            s_status.reason = 0;
            s_status.retries = 0;
            s_deadline = s_retry_at = 0;
            snprintf(s_status.state, sizeof(s_status.state), "connected");
            snprintf(s_status.ip, sizeof(s_status.ip), IPSTR, IP2STR(&event->ip_info.ip));
            ESP_LOGI(TAG, "ROUTER_URL=http://%s/", s_status.ip);
            esp_netif_ip_info_t ap_ip;
            if (esp_netif_get_ip_info(s_ap, &ap_ip) == ESP_OK &&
                (ap_ip.ip.addr & event->ip_info.netmask.addr) ==
                (event->ip_info.ip.addr & event->ip_info.netmask.addr)) {
                ESP_LOGW(TAG, "Router subnet overlaps hotspot; use the router IP from the router network");
            }
        }
        unlock();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        ESP_LOGI(TAG, "Hotspot client connected");
    } else if (base == IP_EVENT && id == IP_EVENT_ASSIGNED_IP_TO_CLIENT) {
        const ip_event_assigned_ip_to_client_t *event = data;
        ESP_LOGI(TAG, "DHCP client=" MACSTR " ip=" IPSTR, MAC2STR(event->mac), IP2STR(&event->ip));
    }
}

static void connection_task(void *arg)
{
    (void) arg;
    uint32_t applied = 0;
    for (;;) {
        lock();
        uint32_t generation = s_generation;
        credentials_t credentials = s_credentials;
        bool changed = applied != generation;
        if (changed) {
            s_status.connected = false;
            s_status.ip[0] = 0;
            s_status.reason = 0;
            s_status.retries = 0;
            s_deadline = 0;
            s_retry_at = now_ms() + 500;
            snprintf(s_status.state, sizeof(s_status.state), "%s",
                     s_status.configured ? "connecting" : "not_configured");
        }
        bool connect_now = !changed && s_started && s_status.configured &&
                           !s_status.connected && s_retry_at && now_ms() >= s_retry_at;
        bool timed_out = !changed && s_deadline && now_ms() >= s_deadline;
        if (connect_now) {
            s_retry_at = 0;
            s_deadline = now_ms() + 20000;
            snprintf(s_status.state, sizeof(s_status.state), "connecting");
        }
        if (timed_out) retry_later();
        unlock();
        if (changed) {
            esp_wifi_disconnect();
            wifi_config_t config = {0};
            memcpy(config.sta.ssid, credentials.ssid, strlen(credentials.ssid));
            memcpy(config.sta.password, credentials.password, strlen(credentials.password));
            config.sta.threshold.authmode = WIFI_AUTH_OPEN;
            config.sta.pmf_cfg.capable = true;
            config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
            esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &config);
            if (err != ESP_OK) ESP_LOGE(TAG, "STA config: %s", esp_err_to_name(err));
            applied = generation;
        } else if (connect_now) {
            esp_err_t err = esp_wifi_connect();
            if (err != ESP_OK) { lock(); retry_later(); unlock(); }
        } else if (timed_out) {
            esp_wifi_disconnect();
        }
        memset(&credentials, 0, sizeof(credentials));
        vTaskDelay(pdMS_TO_TICKS(250));
    }
}

esp_err_t network_manager_start(void)
{
    s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) return ESP_ERR_NO_MEM;
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("s3monitor", NVS_READONLY, &nvs);
    if (err != ESP_OK) return err;
    size_t size = sizeof(s_credentials);
    err = nvs_get_blob(nvs, "router", &s_credentials, &size);
    nvs_close(nvs);
    if (err != ESP_ERR_NVS_NOT_FOUND && err != ESP_OK) return err;
    if (err == ESP_OK && (size != sizeof(s_credentials) ||
        !memchr(s_credentials.ssid, 0, sizeof(s_credentials.ssid)) ||
        !memchr(s_credentials.password, 0, sizeof(s_credentials.password)))) return ESP_ERR_INVALID_STATE;
    s_status.configured = s_credentials.ssid[0] != 0;
    memcpy(s_status.ssid, s_credentials.ssid, sizeof(s_status.ssid));
    snprintf(s_status.state, sizeof(s_status.state), "starting");
    const char *prefix = CONFIG_MONITOR_AP_PREFIX;
    if (!strlen(prefix) || strlen(prefix) > 26 || strspn(prefix,
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != strlen(prefix) ||
        strlen(CONFIG_MONITOR_AP_PASSWORD) < 8 || strlen(CONFIG_MONITOR_AP_PASSWORD) > 63) return ESP_ERR_INVALID_ARG;
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_ap = esp_netif_create_default_wifi_ap();
    esp_netif_t *sta = esp_netif_create_default_wifi_sta();
    if (!s_ap || !sta) return ESP_ERR_NO_MEM;
    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP));
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "%s-%02X%02X", prefix, mac[4], mac[5]);
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, network_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, network_event, NULL));
    wifi_config_t config = {0};
    memcpy(config.ap.ssid, s_ap_ssid, strlen(s_ap_ssid));
    config.ap.ssid_len = strlen(s_ap_ssid);
    memcpy(config.ap.password, CONFIG_MONITOR_AP_PASSWORD, strlen(CONFIG_MONITOR_AP_PASSWORD));
    config.ap.channel = CONFIG_MONITOR_AP_CHANNEL;
    config.ap.max_connection = 4;
    config.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &config));
    ESP_ERROR_CHECK(esp_wifi_start());
    if (xTaskCreate(connection_task, "router", 4096, NULL, 4, NULL) != pdPASS) return ESP_ERR_NO_MEM;
    ESP_LOGI(TAG, "AP_SSID=%s WEB_URL=http://192.168.4.1/", s_ap_ssid);
    return ESP_OK;
}

const char *network_ap_ssid(void) { return s_ap_ssid; }
esp_netif_t *network_ap_netif(void) { return s_ap; }

esp_err_t network_reconnect(void)
{
    lock();
    bool configured = s_status.configured;
    bool connected = s_status.connected;
    if (configured && !connected) s_retry_at = now_ms();
    unlock();
    if (!configured) return ESP_ERR_INVALID_STATE;
    return connected ? esp_wifi_disconnect() : ESP_OK;
}

void network_get_status(network_status_t *status)
{
    lock(); *status = s_status; unlock();
    wifi_ap_record_t ap;
    if (status->connected && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) status->rssi = ap.rssi;
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool form_value(const char *body, const char *key, char *out, size_t capacity)
{
    bool found = false;
    size_t key_len = strlen(key);
    for (const char *p = body; *p;) {
        const char *end = strchr(p, '&');
        if (!end) end = p + strlen(p);
        if ((size_t) (end - p) > key_len && memcmp(p, key, key_len) == 0 && p[key_len] == '=') {
            if (found) return false;
            found = true;
            size_t count = 0;
            for (const char *v = p + key_len + 1; v < end; v++) {
                unsigned char c = *v;
                if (c == '+') c = ' ';
                else if (c == '%') {
                    if (end - v < 3 || hex_value(v[1]) < 0 || hex_value(v[2]) < 0) return false;
                    c = (hex_value(v[1]) << 4) | hex_value(v[2]); v += 2;
                }
                if (!c || count + 1 >= capacity) return false;
                out[count++] = c;
            }
            out[count] = 0;
        }
        p = *end ? end + 1 : end;
    }
    return found;
}

esp_err_t network_wifi_handler(httpd_req_t *req)
{
    if (!management_authorized(req)) return ESP_FAIL;
    char body[512];
    if (!req->content_len || req->content_len >= sizeof(body)) {
        httpd_resp_set_hdr(req, "Connection", "close");
        http_json(req, "400 Bad Request", "{\"ok\":false,\"message\":\"Invalid form size\"}");
        return ESP_FAIL;
    }
    size_t received = 0;
    while (received < req->content_len) {
        int count = httpd_req_recv(req, body + received, req->content_len - received);
        if (count <= 0) return ESP_FAIL;
        received += count;
    }
    body[received] = 0;
    credentials_t credentials = {0};
    char action[16];
    bool valid = !memchr(body, 0, received) && form_value(body, "action", action, sizeof(action));
    bool forget = valid && strcmp(action, "forget") == 0;
    if (!forget) {
        valid = valid && strcmp(action, "connect") == 0 &&
                form_value(body, "ssid", credentials.ssid, sizeof(credentials.ssid)) && credentials.ssid[0] &&
                form_value(body, "password", credentials.password, sizeof(credentials.password));
        size_t length = strlen(credentials.password);
        valid = valid && (length == 0 || (length >= 8 && length <= 63));
    }
    memset(body, 0, sizeof(body));
    if (!valid) return http_json(req, "400 Bad Request", "{\"ok\":false,\"message\":\"Invalid SSID or password length\"}");
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("s3monitor", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = forget ? nvs_erase_key(nvs, "router") : nvs_set_blob(nvs, "router", &credentials, sizeof(credentials));
        if (forget && err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    if (err == ESP_OK) {
        lock();
        s_credentials = credentials;
        s_generation++;
        s_status.configured = !forget;
        s_status.connected = false;
        s_status.ip[0] = 0;
        memcpy(s_status.ssid, credentials.ssid, sizeof(s_status.ssid));
        snprintf(s_status.state, sizeof(s_status.state), "%s", forget ? "not_configured" : "connecting");
        unlock();
    }
    memset(&credentials, 0, sizeof(credentials));
    if (err != ESP_OK) return http_json(req, "503 Service Unavailable", "{\"ok\":false,\"message\":\"NVS save failed\"}");
    return http_json(req, "200 OK", "{\"ok\":true,\"message\":\"Router settings saved\"}");
}
