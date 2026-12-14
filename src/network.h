#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "provision.h"
struct network_snapshot { char ssid[33], ap_ip[16], sta_ip[16]; uint32_t clients; };
int network_start(void);
void network_snapshot_get(struct network_snapshot *out);
struct wifi_snapshot {
    char state[20], ssid[33], saved_ssid[33], ip[16];
    bool connected, busy, saved, current_saved;
    uint32_t attempts, retry_in_ms;
    int last_error, save_error;
};
void network_wifi_get(struct wifi_snapshot *out);
int network_provision(const struct provision_request *request);

