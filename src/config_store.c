#include "config_store.h"
#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>

static uint32_t saved_period = 1000;
static struct wifi_credentials saved_wifi;
static bool wifi_loaded;
K_MUTEX_DEFINE(settings_lock);

static int load_setting(const char *name, size_t len, settings_read_cb read_cb, void *arg)
{
    if (!strcmp(name, "period")) {
        uint32_t value;
        if (len != sizeof(value) || read_cb(arg, &value, len) != len) return -EINVAL;
        if (value < 100 || value > 10000) return -EINVAL;
        saved_period = value;
        return 0;
    }
    if (!strcmp(name, "wifi")) {
        struct wifi_credentials value;
        if (len != sizeof(value) || read_cb(arg, &value, len) != (ssize_t)len || !wifi_credentials_valid(&value)) return -EINVAL;
        saved_wifi = value;
        wifi_loaded = true;
        memset(&value, 0, sizeof(value));
        return 0;
    }
    /* Ignore the unused key left by 0.1.0. */
    return !strcmp(name, "key") ? 0 : -ENOENT;
}
SETTINGS_STATIC_HANDLER_DEFINE(s3_monitor, "s3", NULL, load_setting, NULL, NULL);

int config_store_init(void)
{
    int rc = settings_subsys_init();
    return rc ? rc : settings_load_subtree("s3");
}
uint32_t config_period_get(void)
{
    k_mutex_lock(&settings_lock, K_FOREVER);
    uint32_t value = saved_period;
    k_mutex_unlock(&settings_lock);
    return value;
}
int config_period_save(uint32_t value)
{
    if (value < 100 || value > 10000) return -EINVAL;
    k_mutex_lock(&settings_lock, K_FOREVER);
    int rc = settings_save_one("s3/period", &value, sizeof(value));
    if (!rc) saved_period = value;
    k_mutex_unlock(&settings_lock);
    return rc;
}
bool config_wifi_get(struct wifi_credentials *out)
{
    k_mutex_lock(&settings_lock, K_FOREVER);
    bool loaded = wifi_loaded;
    if (loaded) *out = saved_wifi;
    else memset(out, 0, sizeof(*out));
    k_mutex_unlock(&settings_lock);
    return loaded;
}
int config_wifi_save(const struct wifi_credentials *value)
{
    if (!wifi_credentials_valid(value)) return -EINVAL;
    k_mutex_lock(&settings_lock, K_FOREVER);
    int rc = 0;
    if (!wifi_loaded || memcmp(&saved_wifi, value, sizeof(saved_wifi)))
        rc = settings_save_one("s3/wifi", value, sizeof(*value));
    if (!rc) { saved_wifi = *value; wifi_loaded = true; }
    k_mutex_unlock(&settings_lock);
    return rc;
}
int config_wifi_forget(void)
{
    k_mutex_lock(&settings_lock, K_FOREVER);
    int rc = settings_delete("s3/wifi");
    if (!rc) { wifi_loaded = false; memset(&saved_wifi, 0, sizeof(saved_wifi)); }
    k_mutex_unlock(&settings_lock);
    return rc;
}

