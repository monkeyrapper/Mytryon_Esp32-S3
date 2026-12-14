#pragma once
#include "esp_err.h"
esp_err_t http_checks_run(void);
/* Uploads the running application through the real HTTP OTA handler, then reboots. */
esp_err_t http_checks_self_upgrade(void);
