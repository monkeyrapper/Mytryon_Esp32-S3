#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "esp_http_server.h"

esp_err_t management_init(void);
/* Only the trusted physical USB console should print this value. */
const char *management_key(void);
bool management_authorized(httpd_req_t *req);
esp_err_t http_json(httpd_req_t *req, const char *status, const char *json);
bool json_escape(const char *source, char *dest, size_t capacity);
