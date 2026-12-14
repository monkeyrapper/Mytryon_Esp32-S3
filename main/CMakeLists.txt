idf_component_register(
    SRCS "main.c" "resource_monitor.c" "memory_lab.c" "settings.c" "commands.c"
         "web_monitor.c" "network_manager.c" "management.c" "firmware_update.c" "http_checks.c"
         "history_ring.c" "history_store.c" "history_http.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES console esp_hw_support esp_psram esp_system esp_timer
                  freertos heap log nvs_flash spi_flash esp_http_server
                  esp_wifi esp_event esp_netif app_update esp_app_format bootloader_support
    EMBED_TXTFILES "web/index.html"
)
