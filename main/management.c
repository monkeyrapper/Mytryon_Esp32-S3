#include "management.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "esp_random.h"
#include "nvs.h"

static char s_key[33];

esp_err_t management_init(void)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("s3monitor", NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    size_t length = sizeof(s_key);
    err = nvs_get_str(nvs, "admin_key", s_key, &length);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        uint8_t random[16];
        esp_fill_random(random, sizeof(random));
        for (size_t i = 0; i < sizeof(random); i++) {
            snprintf(s_key + i * 2, 3, "%02x", random[i]);
        }
        err = nvs_set_str(nvs, "admin_key", s_key);
        if (err == ESP_OK) err = nvs_commit(nvs);
    } else if (err == ESP_OK && (length != sizeof(s_key) || strspn(s_key, "0123456789abcdef") != 32)) {
        err = ESP_ERR_INVALID_STATE;
    }
    nvs_close(nvs);
    return err;
}

const char *management_key(void) { return s_key; }

esp_err_t http_json(httpd_req_t *req, const char *status, const char *json)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

bool management_authorized(httpd_req_t *req)
{
    char supplied[33] = {0};
    unsigned difference = 0;
    bool valid = httpd_req_get_hdr_value_len(req, "X-Device-Key") == 32 &&
                 httpd_req_get_hdr_value_str(req, "X-Device-Key", supplied, sizeof(supplied)) == ESP_OK;
    for (size_t i = 0; i < 32; i++) difference |= (unsigned char) supplied[i] ^ (unsigned char) s_key[i];
    if (valid && difference == 0) return true;
    httpd_resp_set_hdr(req, "Connection", "close");
    http_json(req, "401 Unauthorized", "{\"ok\":false,\"message\":\"Management key required\"}");
    return false;
}

bool json_escape(const char *source, char *dest, size_t capacity)
{
    size_t used = 0;
    for (const unsigned char *p = (const unsigned char *) source; *p; p++) {
        char part[7];
        size_t count = 1;
        part[0] = *p;
        if (*p == '"' || *p == '\\') { part[0] = '\\'; part[1] = *p; count = 2; }
        else if (*p < 0x20) { snprintf(part, sizeof(part), "\\u%04x", *p); count = 6; }
        if (used + count >= capacity) return false;
        memcpy(dest + used, part, count);
        used += count;
    }
    if (used >= capacity) return false;
    dest[used] = 0;
    return true;
}
