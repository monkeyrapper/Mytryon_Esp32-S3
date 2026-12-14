#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
/* One versioned NVS value keeps SSID and password consistent across power loss. */
struct wifi_credentials {
    uint8_t version, security; /* 0: open, 1: WPA2 PSK */
    char ssid[33], password[64];
};
struct provision_request { bool forget; struct wifi_credentials credentials; };
bool wifi_credentials_valid(const struct wifi_credentials *value);
int provision_parse(const char *body, size_t length, struct provision_request *out);
