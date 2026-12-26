param([string]$Build = "$PSScriptRoot/../../firmware/build")
$ErrorActionPreference = 'Stop'
$src = "$PSScriptRoot/../../firmware/src"
$wifi = Get-Content "$src/wifi_manager.c" -Raw -Encoding utf8
function Section($begin, $end) {
    $i = $wifi.IndexOf($begin)
    $wifi.Substring($i, $wifi.IndexOf($end, $i) - $i)
}
$exe = "$Build/wifi_join.exe"
@"
#include <assert.h>
#include <string.h>
#include "wifi_manager.h"
#include "app_config.h"
#include "config_store.h"
typedef struct { unsigned addr; } ip_addr_t;
enum { CYW43_LINK_DOWN, CYW43_LINK_JOIN, CYW43_LINK_NOIP, CYW43_LINK_UP,
       CYW43_LINK_FAIL, CYW43_LINK_NONET, CYW43_LINK_BADAUTH };
static device_settings_t settings;
static unsigned joins, leaves, link_state;
static bool multiple;
static uint64_t clock_us;
static unsigned save_calls, saved_slot;
static char saved_ssid[33];
const device_settings_t *device_settings_current(void) { return &settings; }
uint8_t config_store_last_slot(void) { return 0; }
bool config_store_profile(uint8_t index, wifi_saved_config_t *out) {
    *out = (wifi_saved_config_t){.ssid="test", .ssid_len=4, .password="test-key", .password_len=8};
    if (index == 1 && multiple) {
        memcpy(out->ssid, "away", 4);
        return true;
    }
    return index == 0;
}
static bool save_wifi(uint8_t profile, const char *ssid, uint8_t ssid_len, const char *password, uint8_t password_len) {
    (void)password; (void)password_len;
    ++save_calls;
    saved_slot = profile;
    memcpy(saved_ssid, ssid, ssid_len);
    saved_ssid[ssid_len] = '\0';
    return true;
}
#define config_store_save_wifi(...) save_wifi(__VA_ARGS__)
#define time_us_64() (clock_us += 1000)
#define cyw43_arch_lwip_begin() ((void)0)
#define cyw43_arch_lwip_end() ((void)0)
#define cyw43_tcpip_link_status(...) link_state
#define cyw43_wifi_get_rssi(...) 0
#define cyw43_arch_wifi_connect_async(...) (++joins, 0)
#define cyw43_wifi_leave(...) (++leaves)
typedef struct { int unused; } cyw43_wifi_scan_options_t;
typedef struct { uint8_t ssid_len; char ssid[33]; int rssi, auth_mode; } cyw43_ev_scan_result_t;
#define cyw43_wifi_scan(...) 0
static bool scan_running;
#define cyw43_wifi_scan_active(...) scan_running
#define sort_scan_results() ((void)0)
#define dns_getserver(i) (&s_dns)
#define dns_setserver(...) ((void)0)
#define update_led(now) ((void)0)
$(Section '#define WIFI_JOIN_TIMEOUT_MS' 'static void update_led')
$(Section 'static void join_saved' 'void wifi_manager_init')
$(Section 'wifi_result_t wifi_manager_connect' 'static int scan_callback')
$(Section 'void wifi_manager_tick' 'void wifi_manager_get_status')
int main(void) {
    settings = pw_defaults();
    settings.reconnect = 0;
    s_state = WIFI_STATE_FAILED;
    s_boot_remaining = 1;
    // Each clock read crosses a millisecond boundary during fallback.
    wifi_manager_tick();
    assert(s_state == WIFI_STATE_CONNECTING && joins == 1 && !leaves);
    handle_connection(s_next_retry_ms - 1);
    assert(joins == 1);
    handle_connection(s_next_retry_ms);
    assert(joins == 2);
    link_state = CYW43_LINK_JOIN;
    handle_connection(s_next_retry_ms);
    link_state = CYW43_LINK_NOIP;
    handle_connection(s_next_retry_ms + 1);
    assert(joins == 2);
    link_state = CYW43_LINK_DOWN;
    handle_connection(s_attempt_started_ms + WIFI_JOIN_TIMEOUT_MS);
    assert(s_error == WIFI_ERROR_TIMEOUT && joins == 2 && leaves == 1);
    s_state = WIFI_STATE_CONNECTING;
    link_state = CYW43_LINK_BADAUTH;
    handle_connection(s_next_retry_ms);
    assert(s_error == WIFI_ERROR_AUTH && joins == 2);
    wifi_manager_disconnect();
    link_state = CYW43_LINK_DOWN;
    handle_connection(s_next_retry_ms + 1);
    assert(s_state == WIFI_STATE_DISCONNECTED && joins == 2);
    settings.reconnect = 1;
    assert(wifi_manager_connect("else", 4, "", PW_USE_SAVED_KEY, 0) == WIFI_RESULT_INVALID);
    assert(wifi_manager_connect("test", 4, "", PW_USE_SAVED_KEY, PW_PROFILE_COUNT) == WIFI_RESULT_INVALID);
    assert(wifi_manager_connect("test", 4, "", PW_USE_SAVED_KEY, 0) == WIFI_RESULT_OK);
    assert(s_pass_len == 8 && !strcmp(s_password, "test-key"));
    link_state = CYW43_LINK_UP;
    wifi_manager_tick();
    assert(s_state == WIFI_STATE_CONNECTED);
    // A saved key can be copied to the chosen empty slot on a successful join.
    wifi_manager_disconnect();
    assert(wifi_manager_connect("test", 4, "", PW_USE_SAVED_KEY, 2) == WIFI_RESULT_OK);
    assert(s_profile == 2 && s_save_on_join && s_pass_len == 8 && !strcmp(s_password, "test-key"));
    save_calls = saved_slot = 0;
    saved_ssid[0] = '\0';
    link_state = CYW43_LINK_UP;
    wifi_manager_tick();
    assert(s_state == WIFI_STATE_CONNECTED && save_calls == 1 && saved_slot == 2 && !strcmp(saved_ssid, "test"));
    wifi_manager_disconnect();
    assert(wifi_manager_connect("test", 4, "", PW_USE_SAVED_KEY, 0) == WIFI_RESULT_OK);
    link_state = CYW43_LINK_UP;
    wifi_manager_tick();
    assert(s_state == WIFI_STATE_CONNECTED);
    link_state = CYW43_LINK_BADAUTH;
    wifi_manager_tick();
    unsigned before = joins;
    uint64_t due = s_next_retry_ms;
    assert(due == clock_us / 1000 + 10000);
    handle_connection(due - 1);
    assert(joins == before);
    handle_connection(due);
    assert(joins == before + 1);
    link_state = CYW43_LINK_BADAUTH;
    handle_connection(due + 1);
    assert(s_check_auth && s_error == WIFI_ERROR_NOT_FOUND);
    check_ap(NULL, &(cyw43_ev_scan_result_t){5, "other"});
    wifi_manager_tick();
    assert(s_auto_retry && !s_check_auth);
    handle_connection(due + 10000);
    assert(joins == before + 2);
    link_state = CYW43_LINK_BADAUTH;
    handle_connection(due + 10001);
    assert(s_check_auth);
    check_ap(NULL, &(cyw43_ev_scan_result_t){4, "test", -40, 0});
    assert(!s_ap_seen);
    check_ap(NULL, &(cyw43_ev_scan_result_t){4, "test", -70, 1});
    wifi_manager_tick();
    handle_connection(due + 50000);
    assert(joins == before + 2 && s_error == WIFI_ERROR_AUTH);
    assert(wifi_manager_connect("else", 4, "", 0, 2) == WIFI_RESULT_OK);
    assert(s_profile == 2 && s_save_on_join);
    assert(!s_pass_len);
    wifi_manager_disconnect();
    handle_connection(due + 90000);
    assert(joins == before + 3);
    // A late auth scan for the last slot must not disable the earlier retry slot.
    s_profile = 2;
    s_retry_slot = 0;
    s_state = WIFI_STATE_FAILED;
    s_auto_retry = s_check_auth = s_scan_active = s_ap_seen = true;
    scan_running = true;
    wifi_manager_tick();
    assert(s_profile == 2 && s_retry_slot == 0);
    scan_running = false;
    wifi_manager_tick();
    assert(s_profile == 0 && s_auto_retry && s_error == WIFI_ERROR_NOT_FOUND);
    s_bad_slots = 0;
    multiple = true;
    link_state = CYW43_LINK_DOWN;
    handle_connection(s_next_retry_ms);
    assert(s_selecting && s_scan_active);

    rank_ap(NULL, &(cyw43_ev_scan_result_t){4, "test", -60, 1});
    rank_ap(NULL, &(cyw43_ev_scan_result_t){4, "away", -55, 1});
    assert(s_best_slot == 0);
    rank_ap(NULL, &(cyw43_ev_scan_result_t){4, "away", -40, 0});
    assert(s_best_slot == 0);
    rank_ap(NULL, &(cyw43_ev_scan_result_t){4, "away", -45, 1});
    assert(s_best_slot == 1);
    wifi_manager_tick();
    assert(s_profile == 1 && !strcmp(s_ssid, "away") && s_state == WIFI_STATE_CONNECTING);
    link_state = CYW43_LINK_BADAUTH;
    handle_connection(s_attempt_started_ms + 1);
    check_ap(NULL, &(cyw43_ev_scan_result_t){4, "away", -45, 1});
    wifi_manager_tick();
    assert((s_bad_slots & 2) && s_auto_retry);
    handle_connection(s_next_retry_ms);
    rank_ap(NULL, &(cyw43_ev_scan_result_t){4, "away", -30, 1});
    rank_ap(NULL, &(cyw43_ev_scan_result_t){4, "test", -70, 1});
    assert(s_best_slot == 0);
    before = joins;
    wifi_manager_disconnect();
    wifi_manager_tick();
    assert(!s_auto_retry && !s_selecting && joins == before);
    // No scan result: try a hidden slot instead of retrying the rejected key.
    s_auto_retry = true;
    s_best_slot = PW_PROFILE_COUNT;
    retry_saved(now_ms());
    assert(s_profile == 0 && joins == before + 1);
    s_bad_slots = 0;
    link_state = CYW43_LINK_NOIP;
    handle_connection(s_attempt_started_ms + WIFI_JOIN_TIMEOUT_MS);
    assert(s_error == WIFI_ERROR_TIMEOUT);
    handle_connection(s_next_retry_ms);
    assert(s_selecting);
    rank_ap(NULL, &(cyw43_ev_scan_result_t){4, "test", -35, 1});
    rank_ap(NULL, &(cyw43_ev_scan_result_t){4, "away", -75, 1});
    assert(s_best_slot == 1);
    wifi_manager_tick();
    assert(s_profile == 1);
    settings.ip[0] = 192;
    assert(!has_alternative());
}
"@ | gcc -O2 -I $src -x c - -o $exe
if ($LASTEXITCODE) { throw 'Wi-Fi join test compilation failed.' }
& $exe
if ($LASTEXITCODE) { throw 'Wi-Fi join test failed.' }
'Wi-Fi join checks passed.'
