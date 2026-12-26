#pragma once

#include <stdbool.h>
#include <stdint.h>

// Byte-only layout shared by the wire format and the flash record. IPv4 octets are in network order.
#define PW_SETTINGS_SCHEMA 4u
#define PW_PROFILE_COUNT 3u
#define PW_USE_SAVED_KEY 0xffu  // Wi-Fi connect: require an existing secured profile, no key bytes
#define PW_USB_MANUFACTURER_UNITS 32u
#define PW_USB_MANUFACTURER_SIZE (PW_USB_MANUFACTURER_UNITS * 2u)
#define PW_USB_DEFAULT_VID 0xCAFEu
#define PW_USB_DEFAULT_PID 0x0001u

typedef struct {
    uint8_t max_connections;
    uint8_t wifi_power_save;
    uint8_t led;
    uint8_t auto_connect;
    uint8_t reconnect;
    uint8_t join_seconds;
    uint8_t retry_seconds;
    uint8_t tcp_seconds;
    uint8_t rssi_ticks;  // 500 ms units
    uint8_t region;
    uint8_t profile;
    uint8_t ip[4];       // zero means DHCP
    uint8_t mask[4];
    uint8_t gateway[4];
    uint8_t dns[4];      // zero means DHCP DNS
    uint8_t pid[2];   // USB product ID, little endian
    uint8_t vid[2];   // USB vendor ID, little endian
    uint8_t manufacturer[PW_USB_MANUFACTURER_SIZE];  // UTF-16LE, zero padded
} device_settings_t;

static inline device_settings_t pw_defaults(void) {
    device_settings_t s = {128, 0, 0, 1, 1, 25, 2, 15, 3, 0, 0, {0}, {0}, {0}, {0}, {0x01, 0x00}, {0xFE, 0xCA},
                           {'P', 0, 'i', 0, 'c', 0, 'o', 0, 'W', 0, 'i', 0, 's', 0, 'p', 0}};
    return s;
}

static inline uint16_t pw_pid(const device_settings_t *s) {
    return (uint16_t)(s->pid[0] | (s->pid[1] << 8));
}

static inline uint16_t pw_vid(const device_settings_t *s) {
    return (uint16_t)(s->vid[0] | (s->vid[1] << 8));
}

static inline uint32_t pw_manufacturer_length(const device_settings_t *s) {
    uint32_t n = 0;
    while (n < PW_USB_MANUFACTURER_UNITS && (s->manufacturer[2 * n] | s->manufacturer[2 * n + 1])) ++n;
    return n;
}

static inline bool pw_manufacturer_valid(const device_settings_t *s) {
    uint32_t n = pw_manufacturer_length(s);
    if (!n) return false;
    for (uint32_t i = n; i < PW_USB_MANUFACTURER_UNITS; ++i) {
        if (s->manufacturer[2 * i] | s->manufacturer[2 * i + 1]) return false;
    }
    bool visible = false;
    for (uint32_t i = 0; i < n; ++i) {
        uint16_t u = (uint16_t)(s->manufacturer[2 * i] | (s->manufacturer[2 * i + 1] << 8));
        if (u >= 0xd800 && u <= 0xdbff) {
            if (++i >= n) return false;
            uint16_t low = (uint16_t)(s->manufacturer[2 * i] | (s->manufacturer[2 * i + 1] << 8));
            if (low < 0xdc00 || low > 0xdfff) return false;
        } else if ((u >= 0xdc00 && u <= 0xdfff) || u == 0xfffe || u == 0xffff) {
            return false;
        }
        if (u < 0x20 || (u >= 0x7f && u <= 0x9f)) return false;
        if (u != 0x20) visible = true;
    }
    return visible;
}

static inline uint32_t pw_ipv4(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static inline bool pw_unicast(const uint8_t *p) {
    return p[0] != 0 && p[0] != 127 && p[0] < 224;
}

static inline bool pw_settings_valid(const device_settings_t *s) {
    if (!s || !pw_pid(s) || pw_pid(s) == 0xffff || !pw_vid(s) || pw_vid(s) == 0xffff || !pw_manufacturer_valid(s) ||
        !s->max_connections || s->max_connections > 128 || s->wifi_power_save > 2 ||
        s->led > 2 || s->auto_connect > 1 || s->reconnect > 1 || s->region > 7 || s->profile >= PW_PROFILE_COUNT ||
        s->join_seconds < 10 || s->join_seconds > 60 || !s->retry_seconds || s->retry_seconds > 10 ||
        s->tcp_seconds < 5 || s->tcp_seconds > 60 || !s->rssi_ticks || s->rssi_ticks > 20) return false;
    uint32_t ip = pw_ipv4(s->ip), mask = pw_ipv4(s->mask), gw = pw_ipv4(s->gateway), dns = pw_ipv4(s->dns);
    if (dns && !pw_unicast(s->dns)) return false;
    if (!ip) return !mask && !gw;
    uint32_t host = ~mask;
    return pw_unicast(s->ip) && pw_unicast(s->gateway) && dns && mask && host >= 3 &&
           !(host & (host + 1)) && ip != gw && (ip & mask) == (gw & mask) &&
           (ip & host) && (ip & host) != host && (gw & host) && (gw & host) != host;
}
