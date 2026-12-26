#include "device_settings.h"

#include <stddef.h>

#include "app_config.h"
#include "config_store.h"
#include "pico/cyw43_arch.h"
#include "protocol.h"

static device_settings_t s_settings;

static uint32_t power_policy(uint8_t mode) {
    switch (mode) {
        case PW_WIFI_PM_OFF: return CYW43_NONE_PM;
        case PW_WIFI_PM_MAX_SAVINGS: return CYW43_AGGRESSIVE_PM;
        default: return CYW43_PERFORMANCE_PM;
    }
}

static bool apply_power_policy(uint8_t mode) {
    cyw43_arch_lwip_begin();
    int rc = cyw43_wifi_pm(&cyw43_state, power_policy(mode));
    cyw43_arch_lwip_end();
    return rc == 0;
}

void device_settings_defaults(device_settings_t *out) {
    *out = pw_defaults();
}

bool device_settings_valid(const device_settings_t *settings) {
    return pw_settings_valid(settings) && settings->max_connections <= PW_TCP_MAX_CONNECTIONS;
}

uint32_t device_settings_country(void) {
    static const uint32_t countries[] = {
        CYW43_COUNTRY_CHINA, CYW43_COUNTRY_USA, CYW43_COUNTRY_JAPAN, CYW43_COUNTRY_UK,
        CYW43_COUNTRY_GERMANY, CYW43_COUNTRY_CANADA, CYW43_COUNTRY_AUSTRALIA, CYW43_COUNTRY_WORLDWIDE
    };
    if (config_store_load(NULL, &s_settings)) config_store_cleanup_boot();
    return countries[s_settings.region];
}

const device_settings_t *device_settings_current(void) {
    return &s_settings;
}

void device_settings_init(void) {
    if (!apply_power_policy(s_settings.wifi_power_save)) s_settings.wifi_power_save = PW_WIFI_PM_PERFORMANCE;
}


uint8_t device_settings_set(const device_settings_t *next, bool forget) {
    if (!device_settings_valid(next)) return PW_RESULT_INVALID;
    if (!apply_power_policy(next->wifi_power_save)) return PW_RESULT_DRIVER;
    if (!config_store_save_settings(next, forget)) {
        apply_power_policy(s_settings.wifi_power_save);
        return PW_RESULT_FLASH;
    }
    // The live USB descriptor keeps its boot identity until the next restart.
    s_settings = *next;
    return PW_RESULT_OK;
}
