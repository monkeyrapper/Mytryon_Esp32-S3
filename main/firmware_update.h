#pragma once
#include <stddef.h>
#include "esp_err.h"
#include "esp_http_server.h"

typedef struct {
    const char *version, *partition, *state;
    size_t capacity;
} firmware_status_t;

void firmware_get_status(firmware_status_t *status);
esp_err_t firmware_upload_handler(httpd_req_t *req);
esp_err_t firmware_start_confirmation(void);
