#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_http_server.h"
#include "esp_netif.h"

typedef struct {
    bool configured, connected;
    char ssid[33], ip[16], state[24];
    int rssi, reason;
    uint32_t retries;
} network_status_t;

esp_err_t network_manager_start(void);
const char *network_ap_ssid(void);
esp_netif_t *network_ap_netif(void);
void network_get_status(network_status_t *status);
/* Disconnect this station once; the normal retry task reconnects it. */
esp_err_t network_reconnect(void);
esp_err_t network_wifi_handler(httpd_req_t *req);
