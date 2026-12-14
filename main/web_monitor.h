#pragma once
#include "esp_err.h"

esp_err_t web_monitor_start(void);
/* Exercises the real HTTP handlers locally, without changing the PC network. */
esp_err_t web_monitor_self_check(void);
esp_err_t web_monitor_print_network(void);
