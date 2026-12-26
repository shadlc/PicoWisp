#include "config_store.h"

#include <stddef.h>
#include <string.h>

#include "hardware/regs/addressmap.h"
#include "hardware/flash.h"
#include "hardware/sync.h"
#include "pico/flash.h"
#include "pico/stdlib.h"
#include "protocol.h"

#define CFG_MAGIC       0x50574346u  /* "PWCF" */
#define CFG_VERSION     5u
#define CFG_FLASH_OFFSET (PICO_FLASH_SIZE_BYTES - FLASH_SECTOR_SIZE)
#define CFG_BACKUP_OFFSET (CFG_FLASH_OFFSET - FLASH_SECTOR_SIZE)
#define CFG_BYTES (2 * FLASH_PAGE_SIZE)

static const uint8_t *const primary = (const uint8_t *)(uintptr_t)(XIP_BASE + CFG_FLASH_OFFSET);
static const uint8_t *const backup = (const uint8_t *)(uintptr_t)(XIP_BASE + CFG_BACKUP_OFFSET);
static bool using_backup;

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t version;
    uint16_t total_len;
    uint8_t schema;
    device_settings_t settings;
    wifi_saved_config_t profiles[PW_PROFILE_COUNT];
    uint8_t last_slot;
    uint32_t crc32;
} wifi_cfg_disk_t;

_Static_assert(sizeof(wifi_cfg_disk_t) <= 2 * FLASH_PAGE_SIZE, "Flash record too large");
static wifi_cfg_disk_t s_config;

static uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t len) {
    crc = ~crc;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
        }
    }
    return ~crc;
}

static bool valid_wifi(const wifi_saved_config_t *w) {
    return w->ssid_len <= 32 && w->password_len <= 64 &&
           (!w->password_len || (w->ssid_len && w->password_len >= 8));
}

static bool read_record(const uint8_t *raw) {
    const wifi_cfg_disk_t *header = (const wifi_cfg_disk_t *)raw;
    if (header->magic != CFG_MAGIC || header->version != CFG_VERSION ||
        header->schema != PW_SETTINGS_SCHEMA || header->total_len != sizeof(s_config)) return false;
    uint32_t crc;
    memcpy(&crc, raw + sizeof(s_config) - 4, 4);
    if (crc != crc32_update(0, raw, sizeof(s_config) - 4)) return false;
    memcpy(&s_config, raw, sizeof(s_config));
    if (s_config.last_slot >= PW_PROFILE_COUNT) return false;
    for (unsigned i = 0; i < PW_PROFILE_COUNT; ++i) {
        if (!valid_wifi(&s_config.profiles[i])) return false;
    }
    return device_settings_valid(&s_config.settings);
}

bool config_store_load(wifi_saved_config_t *wifi, device_settings_t *settings) {
    memset(&s_config, 0, sizeof(s_config));
    device_settings_defaults(&s_config.settings);
    bool ok = read_record(primary);
    using_backup = false;
    if (!ok) {
        memset(&s_config, 0, sizeof(s_config));
        device_settings_defaults(&s_config.settings);
        using_backup = ok = read_record(backup);
    }
    if (!ok) {
        memset(&s_config, 0, sizeof(s_config));
        device_settings_defaults(&s_config.settings);
    }
    if (wifi) *wifi = s_config.profiles[s_config.settings.profile];
    if (settings) *settings = s_config.settings;
    return ok;
}

uint8_t config_store_last_slot(void) { return s_config.last_slot; }

bool config_store_has_key(const char *ssid, uint8_t len) {
    for (unsigned i = 0; i < PW_PROFILE_COUNT; ++i) {
        const wifi_saved_config_t *w = &s_config.profiles[i];
        if (w->password_len && w->ssid_len == len && !memcmp(w->ssid, ssid, len)) return true;
    }
    return false;
}

bool config_store_profile(uint8_t index, wifi_saved_config_t *wifi) {
    if (index >= PW_PROFILE_COUNT) return false;
    *wifi = s_config.profiles[index];
    return wifi->ssid_len != 0;
}

static bool backup_empty(void) {
    for (size_t i = 0; i < CFG_BYTES; ++i) {
        if (backup[i] != 0xff) return false;
    }
    return true;
}

// Called only before launching core 1. Finish cleanup interrupted after commit.
void config_store_cleanup_boot(void) {
    if (using_backup || backup_empty()) return;
    uint32_t irq = save_and_disable_interrupts();
    flash_range_erase(CFG_BACKUP_OFFSET, FLASH_SECTOR_SIZE);
    restore_interrupts(irq);
}

static void flash_save_cb(void *param) {
    if (!memcmp(primary, param, CFG_BYTES)) {
        flash_range_erase(CFG_BACKUP_OFFSET, FLASH_SECTOR_SIZE);
        return;
    }
    // Never erase the only valid copy. Flash programming requires an SRAM source.
    static uint8_t previous[CFG_BYTES];
    if (!using_backup) {
        memcpy(previous, primary, CFG_BYTES);
        if (!backup_empty()) flash_range_erase(CFG_BACKUP_OFFSET, FLASH_SECTOR_SIZE);
        flash_range_program(CFG_BACKUP_OFFSET, previous, CFG_BYTES);
        bool copied = !memcmp(backup, previous, CFG_BYTES);
        memset(previous, 0, sizeof(previous));
        if (!copied) return;
    }
    flash_range_erase(CFG_FLASH_OFFSET, FLASH_SECTOR_SIZE);
    flash_range_program(CFG_FLASH_OFFSET, param, CFG_BYTES);
    if (!memcmp(primary, param, CFG_BYTES)) flash_range_erase(CFG_BACKUP_OFFSET, FLASH_SECTOR_SIZE);
}

static bool write_record(void) {
    static uint8_t pages[CFG_BYTES];
    s_config.magic = CFG_MAGIC;
    s_config.version = CFG_VERSION;
    s_config.total_len = sizeof(s_config);
    s_config.schema = PW_SETTINGS_SCHEMA;
    s_config.crc32 = crc32_update(0, (const uint8_t *)&s_config, offsetof(wifi_cfg_disk_t, crc32));
    memcpy(pages, &s_config, sizeof(s_config));
    if (!memcmp(primary, pages, CFG_BYTES) && backup_empty()) return true;
    // An exit timeout can occur after programming; verify the committed bytes.
    (void)flash_safe_execute(flash_save_cb, pages, 2000);
    if (!memcmp(primary, pages, CFG_BYTES) && backup_empty()) {
        using_backup = false;
        return true;
    }
    config_store_load(NULL, NULL);
    return false;
}

bool config_store_save_wifi(uint8_t profile, const char *ssid, uint8_t ssid_len, const char *password, uint8_t password_len) {
    if (profile >= PW_PROFILE_COUNT || !ssid || !password || !ssid_len || ssid_len > 32 || password_len > 64 ||
        (password_len && password_len < 8)) return false;
    wifi_saved_config_t *w = &s_config.profiles[profile];
    memset(w, 0, sizeof(*w));
    s_config.last_slot = profile;
    w->ssid_len = ssid_len;
    w->password_len = password_len;
    memcpy(w->ssid, ssid, ssid_len);
    memcpy(w->password, password, password_len);
    return write_record();
}

bool config_store_save_settings(const device_settings_t *settings, bool forget) {
    if (!device_settings_valid(settings)) return false;
    if (settings->profile != s_config.settings.profile) s_config.last_slot = settings->profile;
    s_config.settings = *settings;
    if (forget) memset(&s_config.profiles[settings->profile], 0, sizeof(wifi_saved_config_t));
    return write_record();
}
