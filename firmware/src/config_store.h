#ifndef PICOWISP_CONFIG_STORE_H
#define PICOWISP_CONFIG_STORE_H

#include <stdbool.h>
#include <stdint.h>

#include "device_settings.h"

// One CRC-protected record in the last flash sector holds the Wi-Fi
// credentials and settings. The preceding sector protects interrupted writes.
typedef struct {
    char ssid[33];
    uint8_t ssid_len;
    char password[65];
    uint8_t password_len;
} wifi_saved_config_t;

void config_store_cleanup_boot(void);
uint8_t config_store_last_slot(void);
bool config_store_has_key(const char *ssid, uint8_t len);
bool config_store_profile(uint8_t index, wifi_saved_config_t *wifi);
bool config_store_load(wifi_saved_config_t *wifi, device_settings_t *settings);
bool config_store_save_wifi(uint8_t profile, const char *ssid, uint8_t ssid_len,
                            const char *password, uint8_t password_len);
bool config_store_save_settings(const device_settings_t *settings, bool forget);

#endif
