#include "service.h"
#include "pico/bootrom.h"
#include "pico/time.h"
#include "lwip/stats.h"

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "app_config.h"
#include "device_settings.h"
#include "config_store.h"
#include "link.h"
#include "protocol.h"
#include "tcp_bridge.h"
#include "wifi_manager.h"

_Static_assert(sizeof(lwip_stats.mem.err) == 4, "Health requires 32-bit heap counters");
static bool s_watchdog_reset;

static void send_health(void) {
    // Counts only the lwIP dynamic heap; excludes the static receive pool and other SRAM.
    uint32_t data[] = {MEM_SIZE, lwip_stats.mem.used, lwip_stats.mem.max,
                       lwip_stats.mem.err, s_watchdog_reset};
    link_send(PW_MSG_HEALTH, (const uint8_t *)data, sizeof(data));
}

static bool s_status_valid;
static uint8_t s_last_status[64];
static uint16_t s_last_status_len;

static bool s_scan_streaming;
static uint8_t s_scan_sent;
static bool s_wifi_was_connected;
static bool s_profiles_pending;

static void send_profiles(void) {
    // Only the names are sent. Do not serialize the stored profile structure.
    uint8_t data[PW_PROFILE_COUNT * 33];
    uint16_t n = 0;
    for (uint8_t i = 0; i < PW_PROFILE_COUNT; ++i) {
        wifi_saved_config_t saved;
        uint8_t len = config_store_profile(i, &saved) ? saved.ssid_len : 0;
        data[n++] = len;
        if (len) memcpy(data + n, saved.ssid, len);
        n += len;
    }
    s_profiles_pending = !link_send(PW_MSG_PROFILES, data, n);
}

static void send_cmd_result(uint8_t request_type, uint8_t result) {
    uint8_t payload[2] = {request_type, result};
    link_send(PW_MSG_CMD_RESULT, payload, sizeof(payload));
}

static void send_settings(void) {
    uint8_t payload[1 + sizeof(device_settings_t)] = {PW_SETTINGS_SCHEMA};
    memcpy(payload + 1, device_settings_current(), sizeof(device_settings_t));
    link_send(PW_MSG_SETTINGS, payload, sizeof(payload));
}

static uint16_t encode_status(const wifi_status_t *status, uint8_t *out) {
    uint16_t i = 0;
    out[i++] = (uint8_t)status->state;
    out[i++] = (uint8_t)status->error;
    out[i++] = (uint8_t)((uint16_t)status->rssi & 0xFFu);
    out[i++] = (uint8_t)(((uint16_t)status->rssi >> 8) & 0xFFu);
    out[i++] = status->ssid_len;
    memcpy(out + i, status->ssid, status->ssid_len);
    i = (uint16_t)(i + status->ssid_len);
    uint8_t ip_len = (uint8_t)strlen(status->ip);
    out[i++] = ip_len;
    memcpy(out + i, status->ip, ip_len);
    i = (uint16_t)(i + ip_len);
    return i;
}

static void send_status(bool force) {
    wifi_status_t status;
    wifi_manager_get_status(&status);
    uint8_t payload[64];
    uint16_t len = encode_status(&status, payload);
    if (!force && s_status_valid && len == s_last_status_len &&
        memcmp(payload, s_last_status, len) == 0) return;
    if (link_send(PW_MSG_STATUS, payload, len)) {
        memcpy(s_last_status, payload, len);
        s_last_status_len = len;
        s_status_valid = true;
    }
}

static void handle_tcp_open(const uint8_t *payload, uint16_t len) {
    if (len < 5) {
        if (len >= 1) {
            uint8_t reply[2] = {payload[0], PW_TCP_CLOSE_INVALID};
            link_send(PW_MSG_TCP_CLOSED, reply, sizeof(reply));
        }
        return;
    }
    uint8_t id = payload[0];
    uint16_t port = (uint16_t)(payload[1] | ((uint16_t)payload[2] << 8));
    uint8_t host_len = payload[3];
    if (host_len == 0 || (uint16_t)(4u + host_len + 1u) != len) {
        uint8_t reply[2] = {id, PW_TCP_CLOSE_INVALID};
        link_send(PW_MSG_TCP_CLOSED, reply, sizeof(reply));
        return;
    }

    char host[256];
    memcpy(host, payload + 4, host_len);
    host[host_len] = '\0';
    pw_tcp_close_reason_t result = tcp_bridge_open(id, host, port);
    if (result != PW_TCP_CLOSE_NORMAL) {
        uint8_t reply[2] = {id, (uint8_t)result};
        link_send(PW_MSG_TCP_CLOSED, reply, sizeof(reply));
    }
}

void service_init(bool watchdog_reset) {
    s_watchdog_reset = watchdog_reset;
    s_status_valid = false;
    s_last_status_len = 0;
    s_scan_streaming = false;
    s_scan_sent = 0;
    s_wifi_was_connected = false;
}

void service_handle_frame(uint8_t type, const uint8_t *payload, uint16_t len) {
    switch (type) {
        case PW_MSG_HELLO:
            if (len != 0) {
                send_cmd_result(type, PW_RESULT_INVALID);
            } else {
                uint8_t reply[3 + sizeof(device_settings_t)] = {
                    (uint8_t)(PW_MAX_PAYLOAD & 0xFFu), (uint8_t)(PW_MAX_PAYLOAD >> 8), PW_SETTINGS_SCHEMA
                };
                memcpy(reply + 3, device_settings_current(), sizeof(device_settings_t));
                link_send(PW_MSG_HELLO_REPLY, reply, sizeof(reply));
                const uint8_t capabilities = PW_CAP_BOOTSEL | PW_CAP_WIFI_SLOT | PW_CAP_TCP_TARGET;
                link_send(PW_MSG_CAPABILITIES, &capabilities, 1);
                // Uptime in seconds, ring count, bytes per ring, then the build version.
                uint32_t seconds = (uint32_t)(time_us_64() / 1000000u);
                uint8_t info[7 + sizeof(APP_VERSION) - 1] = {
                    (uint8_t)seconds, (uint8_t)(seconds >> 8), (uint8_t)(seconds >> 16), (uint8_t)(seconds >> 24),
                    PW_TCP_RX_RINGS, (uint8_t)PW_RX_PART_SIZE, (uint8_t)(PW_RX_PART_SIZE >> 8)
                };
                memcpy(info + 7, APP_VERSION, sizeof(APP_VERSION) - 1);
                link_send(PW_MSG_DEVICE_INFO, info, sizeof(info));
                send_health();
                s_profiles_pending = true;
            }
            break;

        case PW_MSG_BOOTSEL:
            if (len == 7 && memcmp(payload, "BOOTSEL", 7) == 0) rom_reset_usb_boot(0, 0);
            send_cmd_result(type, PW_RESULT_INVALID);
            break;

        case PW_MSG_SET_SETTINGS: {
            if (len != 2 + sizeof(device_settings_t) || payload[0] != PW_SETTINGS_SCHEMA || payload[len - 1] > 1) {
                send_cmd_result(type, PW_RESULT_INVALID);
                break;
            }
            device_settings_t next;
            memcpy(&next, payload + 1, sizeof(next));
            bool forget = payload[len - 1] != 0;
            uint8_t result = device_settings_set(&next, forget);
            if (result == PW_RESULT_OK) {
                if (forget) wifi_manager_forget(next.profile);
                send_settings();
                s_profiles_pending = true;
            }
            send_cmd_result(type, result);
            break;
        }

        case PW_MSG_GET_STATUS:
            if (len != 0) {
                send_cmd_result(type, PW_RESULT_INVALID);
            } else {
                send_status(true);
            }
            break;

        case PW_MSG_WIFI_SCAN:
            if (len != 0) {
                send_cmd_result(type, PW_RESULT_INVALID);
                break;
            }
            {
                wifi_result_t result = wifi_manager_scan_start();
                if (result == WIFI_RESULT_OK) {
                    s_scan_streaming = true;
                    s_scan_sent = 0;
                } else {
                    send_cmd_result(type, (uint8_t)result);
                }
            }
            break;

        case PW_MSG_WIFI_CONNECT:
            if (len < 2) {
                send_cmd_result(type, PW_RESULT_INVALID);
                break;
            }
            {
                uint8_t ssid_len = payload[0];
                uint8_t password_len = payload[1];
                uint32_t base_len = 2u + ssid_len + (password_len == PW_USE_SAVED_KEY ? 0u : password_len);
                if ((len != base_len && len != base_len + 1u) || ssid_len > 32) {
                    send_cmd_result(type, PW_RESULT_INVALID);
                    break;
                }
                uint8_t profile = len == base_len + 1u ? payload[len - 1] : device_settings_current()->profile;
                wifi_result_t result = wifi_manager_connect(
                    (const char *)(payload + 2), ssid_len,
                    (const char *)(payload + 2 + ssid_len), password_len, profile);
                send_cmd_result(type, (uint8_t)result);
            }
            break;

        case PW_MSG_WIFI_DISCONNECT:
            if (len != 0) {
                send_cmd_result(type, PW_RESULT_INVALID);
                break;
            }
            wifi_manager_disconnect();
            tcp_bridge_abort_all(PW_TCP_CLOSE_NO_WIFI);
            s_wifi_was_connected = false;
            send_cmd_result(type, PW_RESULT_OK);
            break;

        case PW_MSG_TCP_OPEN:
            handle_tcp_open(payload, len);
            break;

        case PW_MSG_TCP_DATA_IN:
            if (len >= 2) tcp_bridge_send(payload[0], payload + 1, (uint16_t)(len - 1u));
            break;

        case PW_MSG_TCP_CONSUMED:
            if (len == 3) tcp_bridge_consumed(payload[0], (uint16_t)(payload[1] | (payload[2] << 8)));
            break;

        case PW_MSG_TCP_FIN:
            if (len == 1) tcp_bridge_fin(payload[0]);
            break;

        case PW_MSG_TCP_CLOSE:
            if (len == 1) tcp_bridge_close(payload[0]);
            break;

        default:
            break;
    }
}

void service_on_link_lost(void) {
    s_profiles_pending = false;
    s_status_valid = false;
    s_scan_streaming = false;
    tcp_bridge_on_link_lost();
}

void service_tick(void) {
    static uint32_t last_status_us;
    bool connected = wifi_manager_is_connected();
    if (s_wifi_was_connected && !connected) {
        tcp_bridge_abort_all(PW_TCP_CLOSE_NO_WIFI);
    }
    // Avoid formatting the same IP on every poll; link transitions stay immediate.
    uint32_t now = time_us_32();
    if (!s_status_valid || connected != s_wifi_was_connected || now - last_status_us >= 50000u) {
        last_status_us = now;
        send_status(false);
        static uint32_t last_health_us;
        if (now - last_health_us >= 2000000u) {
            last_health_us = now;
            send_health();
        }
    }
    if (connected && !s_wifi_was_connected) s_profiles_pending = true;
    if (s_profiles_pending && link_connected() && link_tx_free() >= PW_PROFILE_COUNT * 33 + PW_FRAME_OVERHEAD) send_profiles();
    s_wifi_was_connected = connected;

    if (!s_scan_streaming || wifi_manager_scan_active()) return;
    if (!wifi_manager_scan_ready()) return;

    const wifi_scan_result_t *results = NULL;
    size_t count = wifi_manager_scan_results(&results);
    if (count > 255u) count = 255u;
    while (s_scan_sent < count) {
        const wifi_scan_result_t *r = &results[s_scan_sent];
        uint8_t result[6 + 32];
        uint16_t n = 0;
        result[n++] = r->ssid_len;
        result[n++] = r->auth_mode;
        result[n++] = r->channel;
        result[n++] = (uint8_t)((uint16_t)r->rssi & 0xFFu);
        result[n++] = (uint8_t)(((uint16_t)r->rssi >> 8) & 0xFFu);
        memcpy(result + n, r->ssid, r->ssid_len);
        n = (uint16_t)(n + r->ssid_len);
        result[n++] = r->auth_mode && config_store_has_key(r->ssid, r->ssid_len);
        if (!link_send(PW_MSG_SCAN_RESULT, result, n)) return;
        ++s_scan_sent;
    }
    uint8_t done_count = (uint8_t)count;
    if (link_send(PW_MSG_SCAN_DONE, &done_count, 1)) {
        s_scan_streaming = false;
    }
}
