#ifndef PICOWISP_WIFI_MANAGER_H
#define PICOWISP_WIFI_MANAGER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    WIFI_STATE_UNCONFIGURED = 0,
    WIFI_STATE_DISCONNECTED = 1,
    WIFI_STATE_CONNECTING = 2,
    WIFI_STATE_CONNECTED = 3,
    WIFI_STATE_FAILED = 4,
} wifi_state_t;

typedef enum {
    WIFI_ERROR_NONE = 0,
    WIFI_ERROR_AUTH = 1,
    WIFI_ERROR_NOT_FOUND = 2,
    WIFI_ERROR_TIMEOUT = 3,
    WIFI_ERROR_DRIVER = 4,
    WIFI_ERROR_FLASH = 5,
} wifi_error_t;

// Values are shared with the serial protocol's command results.
typedef enum {
    WIFI_RESULT_OK = 0,
    WIFI_RESULT_INVALID = 1,
    WIFI_RESULT_BUSY = 2,
    WIFI_RESULT_FLASH = 3,
    WIFI_RESULT_DRIVER = 4,
} wifi_result_t;

typedef struct {
    wifi_state_t state;
    wifi_error_t error;
    char ssid[33];
    uint8_t ssid_len;
    char ip[16];
    int16_t rssi;
} wifi_status_t;

typedef struct {
    char ssid[33];
    uint8_t ssid_len;
    int16_t rssi;
    uint8_t auth_mode;
    uint8_t channel;
} wifi_scan_result_t;

void wifi_manager_init(void);
void wifi_manager_tick(void);
void wifi_manager_get_status(wifi_status_t *out);

// Credentials are saved to the selected slot on success and reused at boot.
// A non-empty password selects WPA2-PSK/AES; an empty password selects an open network.
wifi_result_t wifi_manager_connect(const char *ssid, uint8_t ssid_len,
                                   const char *password, uint8_t password_len, uint8_t profile);
void wifi_manager_disconnect(void);
void wifi_manager_forget(uint8_t profile);

wifi_result_t wifi_manager_scan_start(void);
bool wifi_manager_scan_active(void);
bool wifi_manager_scan_ready(void);
size_t wifi_manager_scan_results(const wifi_scan_result_t **out);
bool wifi_manager_is_connected(void);

#endif
