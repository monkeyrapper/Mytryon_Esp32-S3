#include "config_store.h"
#include "monitor.h"
#include "network.h"
#include "web.h"
#include "checks.h"
#include <inttypes.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/sys/atomic.h>

LOG_MODULE_REGISTER(s3_monitor, LOG_LEVEL_INF);
static atomic_t application_ready;
static int show_status(const struct shell *sh, size_t argc, char **argv)
{
    ARG_UNUSED(argc); ARG_UNUSED(argv);
    if (!atomic_get(&application_ready)) return -EAGAIN;
    struct monitor_snapshot s;
    struct network_snapshot n;
    monitor_snapshot_get(&s); network_snapshot_get(&n);
    shell_print(sh, "samples=%" PRIu64 " period=%u running=%u system_heap_free=%zu psram_app_free=%zu held=%u",
        s.samples, s.period_ms, s.running, s.internal.free, s.psram.free, s.held_bytes);
    shell_print(sh, "AP=%s http://%s/ LAN=http://%s/", n.ssid, n.ap_ip, n.sta_ip);
    return 0;
}
static int reboot_board(const struct shell *sh, size_t argc, char **argv)
{
    ARG_UNUSED(sh); ARG_UNUSED(argc); ARG_UNUSED(argv);
    sys_reboot(SYS_REBOOT_COLD);
    return 0;
}
static int show_wifi(const struct shell *sh, size_t argc, char **argv)
{
    ARG_UNUSED(argc); ARG_UNUSED(argv);
    if (!atomic_get(&application_ready)) return -EAGAIN;
    struct wifi_snapshot wifi;
    network_wifi_get(&wifi);
    shell_print(sh, "wifi_state=%s saved=%u current_saved=%u busy=%u attempts=%u ip=%s",
        wifi.state, wifi.saved, wifi.current_saved, wifi.busy, wifi.attempts, wifi.ip);
    shell_print(sh, "last_error=%d save_error=%d", wifi.last_error, wifi.save_error);
    return 0;
}
static int check_web(const struct shell *sh, size_t argc, char **argv)
{
    ARG_UNUSED(argc); ARG_UNUSED(argv);
    if (!atomic_get(&application_ready)) return -EAGAIN;
    return checks_run(sh);
}
SHELL_STATIC_SUBCMD_SET_CREATE(s3_commands,
    SHELL_CMD(status, NULL, "Show monitored resources and network addresses", show_status),
    SHELL_CMD(wifi, NULL, "Show Wi-Fi state without credentials", show_wifi),
    SHELL_CMD(webcheck, NULL, "Exercise the real HTTP server over board loopback", check_web),
    SHELL_CMD(reboot, NULL, "Reboot the development board", reboot_board),
    SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(s3, &s3_commands, "ESP32-S3 monitor", NULL);

int main(void)
{
    int rc = config_store_init();
    if (rc) { LOG_ERR("Settings init failed: %d", rc); return rc; }
    rc = monitor_init(config_period_get());
    if (rc) { LOG_ERR("Application PSRAM init failed: %d", rc); return rc; }
    rc = network_start();
    if (rc) { LOG_ERR("AP startup failed: %d", rc); return rc; }
    monitor_start();
    rc = web_start();
    if (rc) { LOG_ERR("HTTP startup failed: %d", rc); return rc; }
    atomic_set(&application_ready, 1);
    if (IS_ENABLED(CONFIG_LOG_MODE_IMMEDIATE)) {
        LOG_INF("Diagnostics: immediate logs, stack sentinel=%u, stack canaries=%u",
                IS_ENABLED(CONFIG_STACK_SENTINEL), IS_ENABLED(CONFIG_STACK_CANARIES));
    }
    LOG_INF("S3 monitor 0.2.2 ready. Web Wi-Fi setup; USB commands: s3 status, s3 wifi, s3 webcheck");
    return 0;
}
