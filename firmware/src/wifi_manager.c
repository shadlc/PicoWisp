#include "wifi_manager.h"

#include <stddef.h>
#include <string.h>

#include "app_config.h"
#include "config_store.h"
#include "pico/cyw43_arch.h"
#include "pico/stdlib.h"
#include "pico/time.h"

#include "lwip/dhcp.h"
#include "lwip/dns.h"

#define WIFI_JOIN_TIMEOUT_MS     (device_settings_current()->join_seconds * 1000u)
#define WIFI_RETRY_INTERVAL_MS   (device_settings_current()->retry_seconds * 1000u)
#define WIFI_RSSI_INTERVAL_MS    (device_settings_current()->rssi_ticks * 500u)

static uint8_t s_profile;
static uint8_t s_boot_remaining;
static uint8_t s_boot_slot;
static uint8_t s_retry_slot = PW_PROFILE_COUNT;
static ip_addr_t s_dns;

static wifi_state_t s_state = WIFI_STATE_UNCONFIGURED;
static wifi_error_t s_error = WIFI_ERROR_NONE;

static char s_ssid[33];
static uint8_t s_ssid_len;
static char s_password[65];
static uint8_t s_pass_len;
static bool s_have_creds;
static bool s_save_on_join;
static bool s_auto_retry;
#define SAVED_RETRY_MS 10000u

static uint64_t s_attempt_started_ms;
static uint64_t s_next_retry_ms;
static uint64_t s_last_rssi_ms;
static int16_t s_rssi;
static bool s_led_on;

// A lost link can also report BADAUTH. Verify that the AP is visible before stopping retries.
static bool s_check_auth;
static bool s_selecting;
static uint8_t s_bad_slots;
static uint8_t s_tried_slots;
static uint8_t s_best_slot;
static int s_best_score;
static bool s_ap_seen;
static bool s_scan_active;
static bool s_scan_done;
static wifi_scan_result_t s_scan_results[WIFI_SCAN_MAX_RESULTS];
static size_t s_scan_count;

static uint64_t now_ms(void) {
    return time_us_64() / 1000u;
}

static void clear_runtime_credentials(void) {
    memset(s_ssid, 0, sizeof(s_ssid));
    memset(s_password, 0, sizeof(s_password));
    s_ssid_len = 0;
    s_pass_len = 0;
    s_have_creds = false;
}

static void set_runtime_credentials(const char *ssid, uint8_t ssid_len,
                                    const char *password, uint8_t pass_len) {
    memset(s_ssid, 0, sizeof(s_ssid));
    memset(s_password, 0, sizeof(s_password));
    if (ssid_len != 0) memcpy(s_ssid, ssid, ssid_len);
    s_ssid_len = ssid_len;
    if (pass_len != 0) memcpy(s_password, password, pass_len);
    s_pass_len = pass_len;
    s_have_creds = true;
}

static int issue_join(void) {
    if (!s_have_creds) return -1;
    return cyw43_arch_wifi_connect_async(
        s_ssid, s_pass_len != 0 ? s_password : NULL,
        s_pass_len != 0 ? CYW43_AUTH_WPA2_AES_PSK : CYW43_AUTH_OPEN);
}

static void fail_connection(wifi_error_t error) {
    s_save_on_join = false;
    if (error == WIFI_ERROR_AUTH || error == WIFI_ERROR_FLASH) s_auto_retry = false;
    // Keep the first eligible boot profile when later fallback slots also fail.
    if (s_auto_retry && s_boot_remaining && s_retry_slot == PW_PROFILE_COUNT) s_retry_slot = s_profile;
    if (s_auto_retry) s_next_retry_ms = now_ms() + SAVED_RETRY_MS;
    s_state = WIFI_STATE_FAILED;
    s_error = error;
    s_rssi = 0;
    cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
}

static int check_ap(void *env, const cyw43_ev_scan_result_t *result) {
    (void)env;
    if (result && !!result->auth_mode == !!s_pass_len && result->ssid_len == s_ssid_len && !memcmp(result->ssid, s_ssid, s_ssid_len))
        s_ap_seen = true;
    return 0;
}

// Keep background selection separate from the scan list being sent to the PC.
static bool eligible(uint8_t slot, wifi_saved_config_t *saved) {
    return !(s_bad_slots & (1u << slot)) && config_store_profile(slot, saved);
}

static bool has_alternative(void) {
    if (pw_ipv4(device_settings_current()->ip)) return false;
    wifi_saved_config_t saved;
    for (uint8_t i = 0; i < PW_PROFILE_COUNT; ++i) {
        if (i != s_profile && eligible(i, &saved)) return true;
    }
    return false;
}

static int rank_ap(void *env, const cyw43_ev_scan_result_t *result) {
    (void)env;
    if (!result || !result->ssid_len || result->ssid_len > 32) return 0;
    wifi_saved_config_t saved;
    for (uint8_t i = 0; i < PW_PROFILE_COUNT; ++i) {
        if ((s_tried_slots & (1u << i)) || !eligible(i, &saved) || saved.ssid_len != result->ssid_len ||
            !!saved.password_len != !!result->auth_mode || memcmp(saved.ssid, result->ssid, saved.ssid_len)) continue;
        int score = result->rssi + (i == config_store_last_slot() ? 6 : 0);
        if (s_best_slot == PW_PROFILE_COUNT || score > s_best_score) {
            s_best_slot = i;
            s_best_score = score;
        }
    }
    return 0;
}

static void retry_saved(uint64_t now) {
    wifi_saved_config_t saved;
    bool dynamic_ip = !pw_ipv4(device_settings_current()->ip);
    // A hidden AP never appears in scan results. Rotate through untried slots.
    if (dynamic_ip && s_best_slot == PW_PROFILE_COUNT) {
        for (unsigned n = 0; n < PW_PROFILE_COUNT; ++n) {
            uint8_t slot = (s_profile + n) % PW_PROFILE_COUNT;
            if (!(s_tried_slots & (1u << slot)) && eligible(slot, &saved)) {
                s_best_slot = slot;
                break;
            }
        }
    }
    if (dynamic_ip && s_best_slot < PW_PROFILE_COUNT && eligible(s_best_slot, &saved)) {
        s_profile = s_best_slot;
        set_runtime_credentials(saved.ssid, saved.ssid_len, saved.password, saved.password_len);
    }
    // Hidden networks may be absent from the scan. Never retry a rejected key.
    if (s_bad_slots & (1u << s_profile)) {
        s_next_retry_ms = now + SAVED_RETRY_MS;
        if (!has_alternative()) s_auto_retry = false;
        return;
    }
    s_tried_slots |= (uint8_t)(1u << s_profile);
    s_state = WIFI_STATE_CONNECTING;
    s_error = WIFI_ERROR_NONE;
    s_attempt_started_ms = now;
    if (now >= s_next_retry_ms) s_next_retry_ms = now + SAVED_RETRY_MS;
    if (issue_join() != 0) fail_connection(WIFI_ERROR_DRIVER);
}

static void handle_connection(uint64_t now) {
    int link;

    cyw43_arch_lwip_begin();
    link = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
    if (link == CYW43_LINK_UP && s_state == WIFI_STATE_CONNECTED &&
        (s_last_rssi_ms == 0 || now - s_last_rssi_ms >= WIFI_RSSI_INTERVAL_MS)) {
        int32_t rssi_now = 0;
        if (cyw43_wifi_get_rssi(&cyw43_state, &rssi_now) == 0) {
            s_rssi = (int16_t)rssi_now;
            s_last_rssi_ms = now;
        }
    }
    cyw43_arch_lwip_end();

    if (s_state == WIFI_STATE_CONNECTED) {
        if (link != CYW43_LINK_UP) {
            if (!device_settings_current()->reconnect) {
                wifi_manager_disconnect();
                return;
            }
            s_auto_retry = true;
            fail_connection(WIFI_ERROR_NOT_FOUND);
        }
        return;
    }

    if (s_state == WIFI_STATE_FAILED && s_auto_retry && !s_scan_active && now >= s_next_retry_ms) {
        if (!device_settings_current()->reconnect) { s_auto_retry = false; return; }
        s_best_slot = PW_PROFILE_COUNT;
        if (has_alternative()) {
            // A strong AP that never completes DHCP must not starve other slots.
            wifi_saved_config_t saved;
            uint8_t i = 0;
            while (i < PW_PROFILE_COUNT && ((s_tried_slots & (1u << i)) || !eligible(i, &saved))) ++i;
            if (i == PW_PROFILE_COUNT) s_tried_slots = 0;
            cyw43_wifi_scan_options_t opts = {0};
            if (cyw43_wifi_scan(&cyw43_state, &opts, NULL, rank_ap) == 0) {
                s_selecting = s_scan_active = true;
                s_next_retry_ms = now + SAVED_RETRY_MS;
                return;
            }
        }
        retry_saved(now);
        return;
    }
    if (s_state != WIFI_STATE_CONNECTING) return;

    if (link == CYW43_LINK_UP) {
        // A mistyped password must not replace a working profile.
        if ((s_save_on_join || config_store_last_slot() != s_profile) &&
            !config_store_save_wifi(s_profile, s_ssid, s_ssid_len, s_password, s_pass_len)) {
            fail_connection(WIFI_ERROR_FLASH);
            return;
        }
        s_save_on_join = false;
        s_auto_retry = false;
        s_retry_slot = PW_PROFILE_COUNT;
        s_boot_remaining = 0;
        s_tried_slots = 0;
        s_bad_slots &= (uint8_t)~(1u << s_profile);
        s_state = WIFI_STATE_CONNECTED;
        s_error = WIFI_ERROR_NONE;
        s_last_rssi_ms = 0;
        return;
    }

    if (link == CYW43_LINK_BADAUTH && s_auto_retry) {
        uint64_t due = s_next_retry_ms;
        fail_connection(WIFI_ERROR_NOT_FOUND);
        s_next_retry_ms = due;
        cyw43_wifi_scan_options_t opts = {0};
        s_ap_seen = false;
        if (s_pass_len && cyw43_wifi_scan(&cyw43_state, &opts, NULL, check_ap) == 0)
            s_check_auth = s_scan_active = true;
        return;
    }
    if (link == CYW43_LINK_BADAUTH) {
        fail_connection(WIFI_ERROR_AUTH);
        return;
    }

    if (s_auto_retry && (link == CYW43_LINK_NONET || link == CYW43_LINK_FAIL ||
                         (link == CYW43_LINK_DOWN && now >= s_next_retry_ms))) {
        uint64_t due = s_next_retry_ms;
        fail_connection(WIFI_ERROR_NOT_FOUND);
        s_next_retry_ms = due;
        return;
    }
    if (now - s_attempt_started_ms >= WIFI_JOIN_TIMEOUT_MS) {
        fail_connection(link == CYW43_LINK_NONET ? WIFI_ERROR_NOT_FOUND
                                                 : WIFI_ERROR_TIMEOUT);
        return;
    }

    if (!s_auto_retry && (link == CYW43_LINK_DOWN || link == CYW43_LINK_NONET || link == CYW43_LINK_FAIL) &&
        now >= s_next_retry_ms) {
        s_next_retry_ms = now + WIFI_RETRY_INTERVAL_MS;
        if (issue_join() != 0) fail_connection(WIFI_ERROR_DRIVER);
    }
}

static void update_led(uint64_t now) {
    bool on;
    uint8_t mode = device_settings_current()->led;
    if (mode == 2 || (mode == 1 && s_state != WIFI_STATE_FAILED)) {
        on = false;
    } else if (s_state == WIFI_STATE_CONNECTED) {
        on = true;
    } else if (s_state == WIFI_STATE_CONNECTING) {
        on = ((now / 250u) & 1u) != 0;
    } else if (s_state == WIFI_STATE_FAILED) {
        on = ((now / 120u) & 1u) != 0;
    } else {
        on = false;
    }
    if (on != s_led_on) {
        s_led_on = on;
        cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, on);
    }
}

// Try the selected slot first, then the other slots in cyclic order at boot only.
static void join_saved(void) {
    wifi_saved_config_t saved;
    while (s_boot_remaining) {
        uint8_t slot = s_boot_slot;
        s_boot_slot = (uint8_t)((s_boot_slot + 1u) % PW_PROFILE_COUNT);
        --s_boot_remaining;
        if (!config_store_profile(slot, &saved)) continue;
        s_auto_retry = device_settings_current()->reconnect;
        s_profile = slot;
        set_runtime_credentials(saved.ssid, saved.ssid_len, saved.password, saved.password_len);
        s_state = WIFI_STATE_CONNECTING;
        s_error = WIFI_ERROR_NONE;
        s_attempt_started_ms = now_ms();
        s_next_retry_ms = s_attempt_started_ms + (s_auto_retry ? SAVED_RETRY_MS : WIFI_RETRY_INTERVAL_MS);
        if (issue_join() != 0) fail_connection(WIFI_ERROR_DRIVER);
        return;
    }
}

void wifi_manager_init(void) {
    const device_settings_t *s = device_settings_current();
    memcpy(&s_dns.addr, s->dns, 4);
    if (pw_ipv4(s->ip)) {
        struct netif *n = &cyw43_state.netif[CYW43_ITF_STA];
        ip4_addr_t ip, mask, gateway;
        memcpy(&ip.addr, s->ip, 4);
        memcpy(&mask.addr, s->mask, 4);
        memcpy(&gateway.addr, s->gateway, 4);
        dhcp_stop(n);
        netif_set_addr(n, &ip, &mask, &gateway);
    }
    if (s->auto_connect) {
        // Never bring a static address onto a different saved network automatically.
        s_boot_slot = pw_ipv4(s->ip) ? s->profile : config_store_last_slot();
        s_boot_remaining = pw_ipv4(s->ip) ? 1 : PW_PROFILE_COUNT;
        join_saved();
    }
}

void wifi_manager_forget(uint8_t profile) {
    s_bad_slots &= (uint8_t)~(1u << profile);
    if (s_have_creds && s_profile == profile) {
        clear_runtime_credentials();
        wifi_manager_disconnect();
    }
}

wifi_result_t wifi_manager_connect(const char *ssid, uint8_t ssid_len,
                                   const char *password, uint8_t password_len, uint8_t profile) {
    if (ssid == NULL || password == NULL || ssid_len == 0 || ssid_len > 32 || profile >= PW_PROFILE_COUNT) {
        return WIFI_RESULT_INVALID;
    }
    bool require_key = password_len == PW_USE_SAVED_KEY;
    if (require_key) password_len = 0;
    if (password_len != 0 && (password_len < 8 || password_len > 64)) {
        return WIFI_RESULT_INVALID;
    }
    if (memchr(ssid, '\0', ssid_len) != NULL ||
        (password_len != 0 && memchr(password, '\0', password_len) != NULL)) {
        return WIFI_RESULT_INVALID;
    }
    if (s_scan_active || s_state == WIFI_STATE_CONNECTING) {
        return WIFI_RESULT_BUSY;
    }

    uint8_t target = profile;
    bool was_connected = (s_state == WIFI_STATE_CONNECTED);
    // Saved-key joins may reuse a key from another slot, but only save to the chosen slot.
    wifi_saved_config_t saved;
    if (require_key) {
        for (unsigned i = 0; i < PW_PROFILE_COUNT; ++i) {
            uint8_t slot = (target + i) % PW_PROFILE_COUNT;
            if (!config_store_profile(slot, &saved) || saved.ssid_len != ssid_len ||
                memcmp(saved.ssid, ssid, ssid_len)) continue;
            if (!saved.password_len) continue;
            password = saved.password;
            password_len = saved.password_len;
            break;
        }
    }
    if (require_key && !password_len) return WIFI_RESULT_INVALID;
    s_retry_slot = PW_PROFILE_COUNT;
    s_profile = target;
    s_auto_retry = false;
    s_save_on_join = true;
    s_boot_remaining = 0;
    set_runtime_credentials(ssid, ssid_len, password, password_len);
    s_state = WIFI_STATE_CONNECTING;
    s_error = WIFI_ERROR_NONE;
    s_attempt_started_ms = now_ms();
    s_next_retry_ms = s_attempt_started_ms + WIFI_RETRY_INTERVAL_MS;
    s_rssi = 0;
    s_last_rssi_ms = 0;

    if (was_connected) cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
    if (issue_join() != 0) {
        fail_connection(WIFI_ERROR_DRIVER);
        return WIFI_RESULT_DRIVER;
    }
    return WIFI_RESULT_OK;
}

void wifi_manager_disconnect(void) {
    s_tried_slots = 0;
    s_retry_slot = PW_PROFILE_COUNT;
    s_auto_retry = false;
    s_save_on_join = false;
    s_boot_remaining = 0;
    s_state = s_have_creds ? WIFI_STATE_DISCONNECTED : WIFI_STATE_UNCONFIGURED;
    s_error = WIFI_ERROR_NONE;
    s_rssi = 0;
    cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
}

static int scan_callback(void *env, const cyw43_ev_scan_result_t *result) {
    (void)env;
    if (result == NULL || result->ssid_len == 0 || result->ssid_len > 32) return 0;

    for (size_t i = 0; i < s_scan_count; ++i) {
        wifi_scan_result_t *old = &s_scan_results[i];
        if (old->ssid_len == result->ssid_len &&
            memcmp(old->ssid, result->ssid, result->ssid_len) == 0) {
            if (result->rssi > old->rssi) {
                old->rssi = result->rssi;
                old->auth_mode = result->auth_mode;
                old->channel = (uint8_t)result->channel;
            }
            return 0;
        }
    }
    if (s_scan_count >= WIFI_SCAN_MAX_RESULTS) return 0;

    wifi_scan_result_t *dst = &s_scan_results[s_scan_count++];
    memset(dst, 0, sizeof(*dst));
    dst->ssid_len = result->ssid_len;
    memcpy(dst->ssid, result->ssid, result->ssid_len);
    dst->ssid[result->ssid_len] = '\0';
    dst->rssi = result->rssi;
    dst->auth_mode = result->auth_mode;
    dst->channel = (uint8_t)result->channel;
    return 0;
}

static void sort_scan_results(void) {
    for (size_t i = 1; i < s_scan_count; ++i) {
        wifi_scan_result_t key = s_scan_results[i];
        size_t j = i;
        while (j > 0 && s_scan_results[j - 1].rssi < key.rssi) {
            s_scan_results[j] = s_scan_results[j - 1];
            --j;
        }
        s_scan_results[j] = key;
    }
}

void wifi_manager_tick(void) {
    cyw43_arch_lwip_begin();
    bool selected = false;
    if (s_scan_active && !cyw43_wifi_scan_active(&cyw43_state)) {
        s_scan_active = false;
        if (s_selecting) {
            s_selecting = false;
            selected = true;
        } else if (s_check_auth) {
            s_check_auth = false;
            if (s_ap_seen && s_auto_retry && s_state == WIFI_STATE_FAILED) {
                s_bad_slots |= (uint8_t)(1u << s_profile);
                s_auto_retry = has_alternative();
                if (s_retry_slot == s_profile) s_retry_slot = PW_PROFILE_COUNT;
                s_error = WIFI_ERROR_AUTH;
            }
        } else {
            s_scan_done = true;
            sort_scan_results();
        }
    }
    cyw43_arch_lwip_end();

    if (selected && s_state == WIFI_STATE_FAILED && s_auto_retry && device_settings_current()->reconnect) {
        retry_saved(now_ms());
    }
    if (s_state == WIFI_STATE_FAILED && s_boot_remaining && !s_scan_active) join_saved();
    if (s_state == WIFI_STATE_FAILED && !s_scan_active && !s_boot_remaining && s_retry_slot < PW_PROFILE_COUNT) {
        wifi_saved_config_t saved;
        if (s_retry_slot != s_profile && config_store_profile(s_retry_slot, &saved)) {
            s_profile = s_retry_slot;
            set_runtime_credentials(saved.ssid, saved.ssid_len, saved.password, saved.password_len);
            s_auto_retry = true;
            s_error = WIFI_ERROR_NOT_FOUND;
            s_next_retry_ms = now_ms() + SAVED_RETRY_MS;
        }
        s_retry_slot = PW_PROFILE_COUNT;
    }
    // A fallback join starts a new timeout; never subtract its start from an older tick.
    uint64_t now = now_ms();
    handle_connection(now);
    if (s_state == WIFI_STATE_CONNECTED && s_dns.addr &&
        (dns_getserver(0)->addr != s_dns.addr || dns_getserver(1)->addr)) {
        dns_setserver(0, &s_dns);
        dns_setserver(1, NULL);
    }
    update_led(now);
}

void wifi_manager_get_status(wifi_status_t *out) {
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    out->state = s_state;
    out->error = s_error;
    if (s_have_creds) {
        out->ssid_len = s_ssid_len;
        memcpy(out->ssid, s_ssid, s_ssid_len);
        out->ssid[out->ssid_len] = '\0';
    }
    out->rssi = s_state == WIFI_STATE_CONNECTED ? s_rssi : 0;

    if (s_state == WIFI_STATE_CONNECTED) {
        const ip4_addr_t *ip = netif_ip4_addr(&cyw43_state.netif[CYW43_ITF_STA]);
        if (!ip4_addr_isany(ip)) ip4addr_ntoa_r(ip, out->ip, sizeof(out->ip));
    }
}

wifi_result_t wifi_manager_scan_start(void) {
    if (s_scan_active || s_state == WIFI_STATE_CONNECTING) {
        return WIFI_RESULT_BUSY;
    }
    cyw43_wifi_scan_options_t opts;
    memset(&opts, 0, sizeof(opts));
    s_scan_count = 0;
    s_scan_done = false;
    s_scan_active = true;
    int rc = cyw43_wifi_scan(&cyw43_state, &opts, NULL, scan_callback);
    if (rc != 0) {
        s_scan_active = false;
        return WIFI_RESULT_DRIVER;
    }
    return WIFI_RESULT_OK;
}

bool wifi_manager_scan_active(void) {
    return s_scan_active;
}

bool wifi_manager_scan_ready(void) {
    return s_scan_done && !s_scan_active;
}

bool wifi_manager_is_connected(void) {
    return s_state == WIFI_STATE_CONNECTED;
}

size_t wifi_manager_scan_results(const wifi_scan_result_t **out) {
    if (!s_scan_done || s_scan_active) {
        if (out != NULL) *out = NULL;
        return 0;
    }
    if (out != NULL) *out = s_scan_results;
    return s_scan_count;
}
