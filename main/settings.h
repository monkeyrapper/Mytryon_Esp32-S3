#pragma once

#include <stdint.h>
#include "esp_err.h"

esp_err_t settings_load(uint32_t *period_ms);
esp_err_t settings_save(uint32_t period_ms);
