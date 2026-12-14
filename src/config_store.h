#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "provision.h"
int config_store_init(void);
uint32_t config_period_get(void);
int config_period_save(uint32_t period_ms);
bool config_wifi_get(struct wifi_credentials *out);
int config_wifi_save(const struct wifi_credentials *value);
int config_wifi_forget(void);

