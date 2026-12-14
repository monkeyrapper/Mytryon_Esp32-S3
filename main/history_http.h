#pragma once
#include "esp_err.h"
#include "esp_http_server.h"
esp_err_t history_http_init(void);
esp_err_t history_page_handler(httpd_req_t *req);
esp_err_t history_events_handler(httpd_req_t *req);
esp_err_t history_csv_handler(httpd_req_t *req);
