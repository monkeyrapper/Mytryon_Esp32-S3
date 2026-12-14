#include "network.h"
#include "config_store.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/dhcpv4_server.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/sys/atomic.h>

LOG_MODULE_REGISTER(monitor_network, LOG_LEVEL_INF);
BUILD_ASSERT(!IS_ENABLED(CONFIG_WIFI_STA_AUTO_DHCPV4),
             "The application Wi-Fi state machine owns STA DHCP start/stop");
static struct net_if *ap_iface, *sta_iface;
static struct net_mgmt_event_callback wifi_cb, ip_cb;
static K_SEM_DEFINE(ap_ready, 0, 1);
static atomic_t clients;
static int ap_result = -EINPROGRESS;
static char ap_ssid[33];

enum phase { IDLE, SWITCHING, CONNECTING, WAIT_IP, CONNECTED, RETRY_WAIT, FAILED };
enum event_type { CONFIGURE, LINK_UP, LINK_FAILED, LINK_DOWN, IP_BOUND };
struct network_event { enum event_type type; int status; struct provision_request request; };
K_MSGQ_DEFINE(network_events, sizeof(struct network_event), 8, 4);
K_MUTEX_DEFINE(network_lock);
static K_THREAD_STACK_DEFINE(network_stack, 4096);
static struct k_thread network_thread;
static struct wifi_snapshot view;
static struct wifi_credentials current;
static enum phase phase;
static bool pending, ever_connected;
static int64_t deadline;

static void transition(enum phase next, int error, int64_t next_deadline)
{
    static const char *const names[] = {"idle", "switching", "connecting", "getting_ip", "connected", "retry_wait", "failed"};
    phase = next; deadline = next_deadline;
    k_mutex_lock(&network_lock, K_FOREVER);
    strcpy(view.state, names[next]);
    view.connected = next == CONNECTED;
    view.busy = next == SWITCHING || next == CONNECTING || next == WAIT_IP;
    view.last_error = error;
    if (next != CONNECTED) strcpy(view.ip, "0.0.0.0");
    k_mutex_unlock(&network_lock);
    LOG_INF("Wi-Fi state: %s, error: %d", names[next], error);
}
static void queue_event(enum event_type type, int status)
{
    struct network_event event = {.type = type, .status = status};
    if (k_msgq_put(&network_events, &event, K_NO_WAIT))
        LOG_WRN("Network event queue full; connection timeout will recover");
}
static void retry_connection(int error)
{
    net_dhcpv4_stop(sta_iface);
    uint32_t attempts;
    k_mutex_lock(&network_lock, K_FOREVER);
    attempts = view.attempts;
    k_mutex_unlock(&network_lock);
    if (ever_connected || attempts < 3)
        transition(RETRY_WAIT, error, k_uptime_get() + MIN(30000U, 5000U * MAX(attempts, 1U)));
    else transition(FAILED, error, 0);
}
static void begin_attempt(void)
{
    k_mutex_lock(&network_lock, K_FOREVER);
    view.attempts++;
    k_mutex_unlock(&network_lock);
    transition(CONNECTING, 0, k_uptime_get() + 25000);
    struct wifi_connect_req_params params = {
        .ssid = (const uint8_t *)current.ssid, .ssid_length = strlen(current.ssid),
        .psk = (const uint8_t *)current.password, .psk_length = strlen(current.password),
        .security = current.security ? WIFI_SECURITY_TYPE_PSK : WIFI_SECURITY_TYPE_NONE,
        .channel = WIFI_CHANNEL_ANY, .band = WIFI_FREQ_BAND_2_4_GHZ
    };
    int rc = net_mgmt(NET_REQUEST_WIFI_CONNECT, sta_iface, &params, sizeof(params));
    if (rc) retry_connection(rc);
}
static void set_target(const struct wifi_credentials *value)
{
    current = *value;
    ever_connected = false;
    k_mutex_lock(&network_lock, K_FOREVER);
    strcpy(view.ssid, current.ssid);
    view.attempts = 0; view.save_error = 0;
    k_mutex_unlock(&network_lock);
}
static void disconnect_before_attempt(void)
{
    transition(SWITCHING, 0, k_uptime_get() + 500);
    net_dhcpv4_stop(sta_iface);
    (void)net_mgmt(NET_REQUEST_WIFI_DISCONNECT, sta_iface, NULL, 0);
}
static void worker(void *a, void *b, void *c)
{
    ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
    struct wifi_credentials boot;
    if (config_wifi_get(&boot)) { set_target(&boot); ever_connected = true; begin_attempt(); }
    memset(&boot, 0, sizeof(boot));
    while (1) {
        struct network_event event;
        int rc = k_msgq_get(&network_events, &event, K_MSEC(200));
        if (!rc) {
            if (event.type == CONFIGURE) {
                if (event.request.forget) {
                    int saved = config_wifi_forget();
                    if (!saved) {
                        transition(IDLE, 0, 0);
                        net_dhcpv4_stop(sta_iface);
                        (void)net_mgmt(NET_REQUEST_WIFI_DISCONNECT, sta_iface, NULL, 0);
                        memset(&current, 0, sizeof(current)); ever_connected = false;
                        k_mutex_lock(&network_lock, K_FOREVER);
                        view.ssid[0] = '\0'; view.attempts = 0;
                        k_mutex_unlock(&network_lock);
                    }
                    k_mutex_lock(&network_lock, K_FOREVER);
                    view.save_error = saved;
                    k_mutex_unlock(&network_lock);
                } else { set_target(&event.request.credentials); disconnect_before_attempt(); }
                k_mutex_lock(&network_lock, K_FOREVER);
                pending = false;
                k_mutex_unlock(&network_lock);
            } else if (event.type == LINK_UP && phase == CONNECTING) {
                transition(WAIT_IP, 0, k_uptime_get() + 20000);
                net_dhcpv4_start(sta_iface);
            } else if (event.type == LINK_FAILED && (phase == CONNECTING || phase == WAIT_IP)) {
                retry_connection(event.status ? event.status : -EIO);
            } else if (event.type == LINK_DOWN && (phase == CONNECTED || phase == WAIT_IP || phase == CONNECTING)) {
                retry_connection(event.status ? event.status : -ENETDOWN);
            } else if (event.type == IP_BOUND && phase == WAIT_IP) {
                struct net_in_addr *ip = net_if_ipv4_get_global_addr(sta_iface, NET_ADDR_PREFERRED);
                if (ip) {
                    char address[16];
                    net_addr_ntop(NET_AF_INET, ip, address, sizeof(address));
                    int saved = config_wifi_save(&current);
                    ever_connected = true;
                    transition(CONNECTED, 0, 0);
                    k_mutex_lock(&network_lock, K_FOREVER);
                    strcpy(view.ip, address); view.save_error = saved;
                    k_mutex_unlock(&network_lock);
                    LOG_INF("LAN dashboard: http://%s/ (settings %s)", address, saved ? "save failed" : "saved");
                }
            }
            memset(&event, 0, sizeof(event));
        }
        if (deadline && k_uptime_get() >= deadline) {
            if (phase == SWITCHING) begin_attempt();
            else if (phase == RETRY_WAIT) disconnect_before_attempt();
            else if (phase == CONNECTING || phase == WAIT_IP) retry_connection(-ETIMEDOUT);
        }
        k_mutex_lock(&network_lock, K_FOREVER);
        view.retry_in_ms = phase == RETRY_WAIT ? MAX(0, deadline - k_uptime_get()) : 0;
        k_mutex_unlock(&network_lock);
    }
}
int network_provision(const struct provision_request *request)
{
    if (!request || (!request->forget && !wifi_credentials_valid(&request->credentials))) return -EINVAL;
    k_mutex_lock(&network_lock, K_FOREVER);
    if (pending || (view.busy && !request->forget)) { k_mutex_unlock(&network_lock); return -EBUSY; }
    struct network_event event = {.type = CONFIGURE, .request = *request};
    pending = true;
    int rc = k_msgq_put(&network_events, &event, K_NO_WAIT);
    if (rc) pending = false;
    k_mutex_unlock(&network_lock);
    memset(&event, 0, sizeof(event));
    return rc;
}
void network_wifi_get(struct wifi_snapshot *out)
{
    k_mutex_lock(&network_lock, K_FOREVER);
    *out = view; out->busy |= pending;
    k_mutex_unlock(&network_lock);
    struct wifi_credentials saved;
    out->saved = config_wifi_get(&saved);
    if (out->saved) strcpy(out->saved_ssid, saved.ssid);
    out->current_saved = out->connected && !out->save_error && out->saved && !strcmp(out->ssid, saved.ssid);
    memset(&saved, 0, sizeof(saved));
}

static void wifi_event(struct net_mgmt_event_callback *cb, uint64_t event, struct net_if *iface)
{
    if (event == NET_EVENT_WIFI_AP_ENABLE_RESULT) {
        ap_result = cb->info ? ((const struct wifi_status *)cb->info)->status : -EIO;
        k_sem_give(&ap_ready);
    } else if (event == NET_EVENT_WIFI_AP_STA_CONNECTED) {
        atomic_inc(&clients);
    } else if (event == NET_EVENT_WIFI_AP_STA_DISCONNECTED) {
        if (atomic_get(&clients) > 0) atomic_dec(&clients);
    } else if (event == NET_EVENT_WIFI_CONNECT_RESULT && iface == sta_iface) {
        int status = cb->info ? ((const struct wifi_status *)cb->info)->status : -EIO;
        queue_event(status ? LINK_FAILED : LINK_UP, status);
        LOG_INF("STA connection result: %d", status);
    } else if (event == NET_EVENT_WIFI_DISCONNECT_RESULT && iface == sta_iface) {
        queue_event(LINK_DOWN, cb->info ? ((const struct wifi_status *)cb->info)->status : -ENETDOWN);
        LOG_INF("STA disconnected");
    }
}
static void ip_event(struct net_mgmt_event_callback *cb, uint64_t event, struct net_if *iface)
{
    ARG_UNUSED(cb); ARG_UNUSED(event);
    if (iface == sta_iface) {
        queue_event(IP_BOUND, 0);
    }
}
void network_snapshot_get(struct network_snapshot *out)
{
    memset(out, 0, sizeof(*out));
    strcpy(out->ssid, ap_ssid);
    strcpy(out->ap_ip, "192.168.4.1");
    strcpy(out->sta_ip, "0.0.0.0");
    out->clients = atomic_get(&clients);
    k_mutex_lock(&network_lock, K_FOREVER);
    if (view.connected) strcpy(out->sta_ip, view.ip);
    k_mutex_unlock(&network_lock);
}
int network_start(void)
{
    ap_iface = net_if_get_wifi_sap();
    sta_iface = net_if_get_wifi_sta();
    if (!ap_iface || !sta_iface) return -ENODEV;
    net_if_set_default(sta_iface);
    struct net_linkaddr *mac = net_if_get_link_addr(ap_iface);
    if (!mac || mac->len != 6) return -ENODEV;
    snprintf(ap_ssid, sizeof(ap_ssid), "Z-S3-Monitor-%02X%02X", mac->addr[4], mac->addr[5]);
    net_mgmt_init_event_callback(&wifi_cb, wifi_event,
        NET_EVENT_WIFI_AP_ENABLE_RESULT | NET_EVENT_WIFI_AP_STA_CONNECTED |
        NET_EVENT_WIFI_AP_STA_DISCONNECTED | NET_EVENT_WIFI_CONNECT_RESULT | NET_EVENT_WIFI_DISCONNECT_RESULT);
    net_mgmt_add_event_callback(&wifi_cb);
    net_mgmt_init_event_callback(&ip_cb, ip_event, NET_EVENT_IPV4_DHCP_BOUND);
    net_mgmt_add_event_callback(&ip_cb);
    struct net_in_addr addr, mask, pool;
    net_addr_pton(NET_AF_INET, "192.168.4.1", &addr);
    net_addr_pton(NET_AF_INET, "255.255.255.0", &mask);
    net_addr_pton(NET_AF_INET, "192.168.4.10", &pool);
    if (!net_if_ipv4_addr_add(ap_iface, &addr, NET_ADDR_MANUAL, 0)) return -EIO;
    net_if_ipv4_set_gw(ap_iface, &addr);
    net_if_ipv4_set_netmask_by_addr(ap_iface, &addr, &mask);
    int rc = net_dhcpv4_server_start(ap_iface, &pool);
    if (rc) return rc;
    static struct wifi_connect_req_params ap;
    ap.ssid = (const uint8_t *)ap_ssid;
    ap.ssid_length = strlen(ap_ssid);
    ap.psk = (const uint8_t *)"esp32s3lab";
    ap.psk_length = strlen((const char *)ap.psk);
    ap.channel = 6;
    ap.band = WIFI_FREQ_BAND_2_4_GHZ;
    ap.security = WIFI_SECURITY_TYPE_PSK;
    rc = net_mgmt(NET_REQUEST_WIFI_AP_ENABLE, ap_iface, &ap, sizeof(ap));
    if (rc) return rc;
    rc = k_sem_take(&ap_ready, K_SECONDS(10));
    if (rc) return rc;
    if (ap_result) return ap_result;
    LOG_INF("AP: %s, dashboard http://192.168.4.1/", ap_ssid);
    transition(IDLE, 0, 0);
    k_thread_create(&network_thread, network_stack, K_THREAD_STACK_SIZEOF(network_stack),
                    worker, NULL, NULL, NULL, 6, 0, K_NO_WAIT);
    k_thread_name_set(&network_thread, "wifi_manager");
    return 0;
}

