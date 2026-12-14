#include "http_checks.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "esp_image_format.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "management.h"
#include "network_manager.h"
#include "nvs.h"

static bool send_all(int fd, const void *data, size_t length)
{
    const char *bytes = data;
    for (size_t sent = 0; sent < length;) {
        int count = send(fd, bytes + sent, length - sent, 0);
        if (count <= 0) return false;
        sent += count;
    }
    return true;
}

static esp_err_t request(const char *path, bool auth, const char *body,
                         const esp_partition_t *image, size_t length,
                         bool truncate, bool corrupt, const char *expected)
{
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (fd < 0) return ESP_FAIL;
    struct timeval timeout = {.tv_sec = 60};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    struct sockaddr_in address = {
        .sin_family = AF_INET, .sin_port = htons(80), .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    esp_err_t err = ESP_FAIL;
    char *buffer = malloc(2048);
    if (!buffer || connect(fd, (struct sockaddr *) &address, sizeof(address)) != 0) goto finished;
    int count = snprintf(buffer, 2048,
        "POST %s HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n"
        "Content-Type: %s\r\nContent-Length: %zu\r\nX-Device-Key: %s\r\n\r\n",
        path, strcmp(path, "/api/wifi") == 0 ? "application/x-www-form-urlencoded" : "application/octet-stream",
        length, auth ? management_key() : "00000000000000000000000000000000");
    if (count < 0 || count >= 2048 || !send_all(fd, buffer, count)) goto finished;
    if (image) {
        size_t sending = truncate ? 512 : length;
        for (size_t offset = 0; offset < sending;) {
            size_t chunk = sending - offset;
            if (chunk > 2048) chunk = 2048;
            if (esp_partition_read(image, offset, buffer, chunk) != ESP_OK) goto finished;
            if (corrupt && offset + chunk == length) buffer[chunk - 1] ^= 1;
            if (!send_all(fd, buffer, chunk)) goto finished;
            offset += chunk;
        }
    } else if (length && !send_all(fd, body, length)) goto finished;
    if (truncate) shutdown(fd, SHUT_WR);
    size_t received = 0;
    buffer[0] = 0;
    while ((count = recv(fd, buffer + received, 2047 - received, 0)) > 0) {
        received += count;
        buffer[received] = 0;
        const char *end = strstr(buffer, "\r\n\r\n"), *size = strstr(buffer, "\r\nContent-Length:");
        if (end && size && received >= (size_t) (end - buffer) + 4 +
            strtoul(size + strlen("\r\nContent-Length:"), NULL, 10)) break;
        if (received == 2047) break;
    }
    if (strstr(buffer, expected)) err = ESP_OK;
finished:
    free(buffer);
    close(fd);
    printf("HTTP TEST %s -> %s\n", path, err == ESP_OK ? "PASS" : "FAIL");
    return err;
}

static esp_err_t image_length(const esp_partition_t **image, size_t *length)
{
    *image = esp_ota_get_running_partition();
    if (!*image) return ESP_ERR_NOT_FOUND;
    esp_partition_pos_t position = {.offset = (*image)->address, .size = (*image)->size};
    esp_image_metadata_t metadata;
    esp_err_t err = esp_image_get_metadata(&position, &metadata);
    if (err == ESP_OK) *length = metadata.image_len;
    return err;
}

esp_err_t http_checks_run(void)
{
    const esp_partition_t *before = esp_ota_get_boot_partition(), *image;
    size_t length;
    esp_err_t err = image_length(&image, &length);
    if (err != ESP_OK) return err;
    err = request("/api/control?action=stop", false, NULL, NULL, 0, false, false, "401 Unauthorized");
    if (err != ESP_OK) return err;
    const char *invalid = "action=connect&ssid=demo&password=short";
    err = request("/api/wifi", false, invalid, NULL, strlen(invalid), false, false, "401 Unauthorized");
    if (err != ESP_OK) return err;
    err = request("/api/wifi", true, invalid, NULL, strlen(invalid), false, false, "400 Bad Request");
    if (err != ESP_OK) return err;
    char bad_image[512] = {0};
    err = request("/api/ota", false, bad_image, NULL, sizeof(bad_image), false, false, "401 Unauthorized");
    if (err != ESP_OK) return err;
    err = request("/api/ota", true, bad_image, NULL, sizeof(bad_image), false, false, "400 Bad Request");
    if (err != ESP_OK) return err;
    err = request("/api/ota", true, NULL, image, length, true, false, "422 Unprocessable Content");
    if (err != ESP_OK) return err;
    err = request("/api/ota", true, NULL, image, length, false, true, "422 Unprocessable Content");
    if (err != ESP_OK) return err;
    const esp_partition_t *after = esp_ota_get_boot_partition();
    if (!before || !after || before->address != after->address) return ESP_FAIL;
    puts("HTTP TEST rejected/interrupted/corrupt OTA preserved boot partition");
    network_status_t network;
    network_get_status(&network);
    if (!network.configured) {
        /* Only exercise persistence while unprovisioned; never replace user credentials. */
        const char *dummy = "action=connect&ssid=S3_QA_%22%2B%E4%B8%AD%E6%96%87&password=qa-only-123";
        err = request("/api/wifi", true, dummy, NULL, strlen(dummy), false, false, "200 OK");
        if (err != ESP_OK) return err;
        nvs_handle_t nvs;
        char saved[97];
        size_t size = sizeof(saved);
        err = nvs_open("s3monitor", NVS_READONLY, &nvs);
        if (err != ESP_OK) return err;
        err = nvs_get_blob(nvs, "router", saved, &size);
        nvs_close(nvs);
        bool persisted = err == ESP_OK && size == sizeof(saved) && strcmp(saved, "S3_QA_\"+中文") == 0;
        memset(saved, 0, sizeof(saved));
        const char *forget = "action=forget";
        err = request("/api/wifi", true, forget, NULL, strlen(forget), false, false, "200 OK");
        if (err != ESP_OK || !persisted) return ESP_FAIL;
        err = nvs_open("s3monitor", NVS_READONLY, &nvs);
        if (err != ESP_OK) return err;
        size = sizeof(saved);
        err = nvs_get_blob(nvs, "router", saved, &size);
        nvs_close(nvs);
        if (err != ESP_ERR_NVS_NOT_FOUND) return ESP_FAIL;
        puts("HTTP TEST router form decoding, NVS persistence and forget -> PASS");
    } else puts("HTTP TEST kept existing router credentials");
    puts("NETWORK CHECK PASS");
    return ESP_OK;
}

esp_err_t http_checks_self_upgrade(void)
{
    const esp_partition_t *image;
    size_t length;
    esp_err_t err = image_length(&image, &length);
    if (err != ESP_OK) return err;
    printf("OTA self-upload bytes=%zu from=%s (same firmware, real HTTP path)\n", length, image->label);
    err = request("/api/ota", true, NULL, image, length, false, false, "200 OK");
    if (err == ESP_OK) puts("OTA UPLOAD PASS; reboot and startup confirmation follow");
    return err;
}
