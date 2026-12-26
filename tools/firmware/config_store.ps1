param([string]$Build = "$PSScriptRoot/../../firmware/build")
$ErrorActionPreference = 'Stop'
$src = "$PSScriptRoot/../../firmware/src"
$store = Get-Content "$src/config_store.c" -Raw -Encoding utf8
$exe = "$Build/config_store.exe"
@"
#include <assert.h>
#include <stddef.h>
#include <string.h>
#include "config_store.h"
#include <setjmp.h>
static uint8_t sectors[8192];
#define flash_data (sectors + 4096)
#define FLASH_SECTOR_SIZE 4096
#define FLASH_PAGE_SIZE 256
#define PICO_FLASH_SIZE_BYTES 8192
#define XIP_BASE ((uintptr_t)sectors)
static jmp_buf reboot;
static int cut, step;
static void change(unsigned off, const uint8_t *p, unsigned n) {
    assert(off + n <= sizeof(sectors));
    for (unsigned i = 0; i < n; ++i) {
        if (++step == cut) longjmp(reboot, 1);
        if (p) sectors[off+i] &= p[i]; else sectors[off+i] = 255;
    }
}
#define flash_range_erase(off, n) change(off, NULL, n)
#define flash_range_program(off, p, n) change(off, p, n)
#define save_and_disable_interrupts() 0
#define restore_interrupts(irq) ((void)irq)
static int safe_error;
#define flash_safe_execute(fn, p, timeout) (safe_error == 1 ? -1 : (fn(p), -safe_error))
void device_settings_defaults(device_settings_t *s) { *s = pw_defaults(); }
bool device_settings_valid(const device_settings_t *s) { return pw_settings_valid(s); }
$($store.Substring($store.IndexOf('#define CFG_MAGIC')))
static void install(const wifi_cfg_disk_t *r) {
    memset(sectors, 0xFF, sizeof sectors);
    memset(flash_data, 0, CFG_BYTES);
    memcpy(flash_data, r, sizeof *r);
}
static void install_backup(const wifi_cfg_disk_t *r) {
    memset(sectors, 0xFF, sizeof sectors);
    memcpy(sectors, r, sizeof *r);
}
int main(void) {
    device_settings_t s;
    wifi_saved_config_t wifi = {0};
    device_settings_t defaults = pw_defaults();
    memset(sectors, 255, sizeof(sectors));
    assert(!config_store_load(&wifi, &s));
    assert(!memcmp(&s, &defaults, sizeof s));
    assert(!wifi.ssid_len && !wifi.password_len && !config_store_last_slot());

    // Current-format record decoding and integrity checks.
    static wifi_cfg_disk_t base;
    memset(&base, 0, sizeof base);
    base.magic = CFG_MAGIC;
    base.version = CFG_VERSION;
    base.total_len = sizeof(base);
    base.schema = PW_SETTINGS_SCHEMA;
    base.settings = pw_defaults();
    base.settings.profile = 1;
    base.profiles[1].ssid_len = 7;
    memcpy(base.profiles[1].ssid, "current", 7);
    base.profiles[1].password_len = 11;
    memcpy(base.profiles[1].password, "current-key", 11);
    base.last_slot = 1;
    base.crc32 = crc32_update(0, (const uint8_t *)&base, offsetof(wifi_cfg_disk_t, crc32));
    install(&base);
    assert(config_store_load(&wifi, &s) && s.profile == 1 && config_store_last_slot() == 1);
    assert(config_store_profile(1, &wifi) && !strcmp(wifi.password, "current-key"));

    wifi_cfg_disk_t bad = base;
    bad.crc32 ^= 1u;
    install(&bad);
    assert(!config_store_load(&wifi, &s));
    bad = base;
    bad.magic += 1u;
    bad.crc32 = crc32_update(0, (const uint8_t *)&bad, offsetof(wifi_cfg_disk_t, crc32));
    install(&bad);
    assert(!config_store_load(&wifi, &s));
    bad = base;
    bad.version = CFG_VERSION - 1;
    bad.crc32 = crc32_update(0, (const uint8_t *)&bad, offsetof(wifi_cfg_disk_t, crc32));
    install(&bad);
    assert(!config_store_load(&wifi, &s));
    bad = base;
    bad.schema = PW_SETTINGS_SCHEMA - 1;
    bad.crc32 = crc32_update(0, (const uint8_t *)&bad, offsetof(wifi_cfg_disk_t, crc32));
    install(&bad);
    assert(!config_store_load(&wifi, &s));
    bad = base;
    bad.last_slot = PW_PROFILE_COUNT;
    bad.crc32 = crc32_update(0, (const uint8_t *)&bad, offsetof(wifi_cfg_disk_t, crc32));
    install(&bad);
    assert(!config_store_load(&wifi, &s));
    bad = base;
    bad.profiles[0].ssid_len = 4;
    memcpy(bad.profiles[0].ssid, "weak", 4);
    bad.profiles[0].password_len = 5;
    memcpy(bad.profiles[0].password, "short", 5);
    bad.crc32 = crc32_update(0, (const uint8_t *)&bad, offsetof(wifi_cfg_disk_t, crc32));
    install(&bad);
    assert(!config_store_load(&wifi, &s));
    bad = base;
    bad.total_len = sizeof(bad) - 4;
    uint32_t short_crc = crc32_update(0, (const uint8_t *)&bad, bad.total_len - 4);
    memcpy((uint8_t *)&bad + bad.total_len - 4, &short_crc, 4);
    install(&bad);
    assert(!config_store_load(&wifi, &s));

    // A damaged primary falls back to the backup; a valid primary takes precedence.
    install_backup(&base);
    assert(config_store_load(&wifi, &s) && using_backup);
    assert(!strcmp(wifi.password, "current-key") && config_store_last_slot() == 1);
    install(&base);
    assert(config_store_load(&wifi, &s) && !using_backup);
    assert(!strcmp(wifi.password, "current-key"));

    // Start from blank flash and exercise normal saves and validation.
    memset(sectors, 255, sizeof(sectors));
    assert(!config_store_load(&wifi, &s));
    s = pw_defaults();
    s.profile = 1;
    s.pid[0] = 0x34; s.pid[1] = 0x12;
    s.vid[0] = 0x34; s.vid[1] = 0x12;
    memset(s.manufacturer, 0, sizeof(s.manufacturer));
    s.manufacturer[0] = 'A'; s.manufacturer[2] = 'c'; s.manufacturer[4] = 'm'; s.manufacturer[6] = 'e';
    assert(pw_settings_valid(&s));
    assert(config_store_save_settings(&s, false));
    assert(config_store_load(&wifi, &s) && pw_pid(&s) == 0x1234 && pw_vid(&s) == 0x1234);
    assert(pw_manufacturer_valid(&s) && !wifi.ssid_len && config_store_last_slot() == 1);
    static const uint8_t acme[] = {'A', 0, 'c', 0, 'm', 0, 'e', 0};
    assert(!memcmp(s.manufacturer, acme, sizeof(acme)));
    device_settings_t bad_settings = s;
    memset(bad_settings.manufacturer, 0, sizeof(bad_settings.manufacturer));
    bad_settings.manufacturer[0] = ' ';
    assert(!pw_settings_valid(&bad_settings) && !config_store_save_settings(&bad_settings, false));
    bad_settings = s;
    bad_settings.manufacturer[0] = 0x00;
    bad_settings.manufacturer[1] = 0xD8;
    bad_settings.manufacturer[2] = 'A';
    bad_settings.manufacturer[3] = 0;
    assert(!pw_settings_valid(&bad_settings) && !config_store_save_settings(&bad_settings, false));
    bad_settings = s;
    bad_settings.vid[0] = bad_settings.vid[1] = 0xFF;
    assert(!pw_settings_valid(&bad_settings) && !config_store_save_settings(&bad_settings, false));
    assert(config_store_save_wifi(1, "next", 4, "next-key", 8));
    assert(config_store_load(&wifi, &s) && pw_pid(&s) == 0x1234 && config_store_last_slot() == 1);
    assert(pw_vid(&s) == 0x1234 && !memcmp(s.manufacturer, acme, sizeof(acme)) && pw_manufacturer_valid(&s));
    assert(!strcmp(wifi.password, "next-key"));
    assert(config_store_profile(1, &wifi) && !strcmp(wifi.password, "next-key"));
    assert(config_store_save_wifi(2, "test", 4, "test-key", 8) && config_store_has_key("test", 4));
    s.profile = 2;
    assert(config_store_save_settings(&s, true));
    assert(config_store_load(NULL, &s) && !config_store_profile(2, &wifi) && config_store_profile(1, &wifi));
    assert(config_store_last_slot() == 2 && s.profile == 2);
    assert(config_store_has_key("next", 4) && !config_store_has_key("test", 4));
    assert(config_store_has_key("next", 4) && !config_store_has_key("nex", 3) && !config_store_has_key("NEXT", 4));
    assert(config_store_save_wifi(0, "open", 4, "", 0) && !config_store_has_key("open", 4));
    static uint8_t baseline[8192];
    memcpy(baseline, sectors, sizeof(sectors));
    // Interrupt each byte of backup, erase, program and cleanup; reboot and retry.
    for (cut = 1; cut <= 2 * (CFG_BYTES + FLASH_SECTOR_SIZE); ++cut) {
        memcpy(sectors, baseline, sizeof(sectors));
        assert(config_store_load(NULL, NULL));
        step = 0;
        if (!setjmp(reboot)) {
            config_store_save_wifi(1, "edit", 4, "edit-key", 8);
            assert(0);
        }
        assert(config_store_load(NULL, NULL));
        assert((!strcmp(wifi.ssid, "next") && !strcmp(wifi.password, "next-key")) ||
               (!strcmp(wifi.ssid, "edit") && !strcmp(wifi.password, "edit-key")));
        assert(config_store_save_wifi(1, "edit", 4, "edit-key", 8));
        assert(backup_empty() && config_store_load(NULL, NULL) && config_store_has_key("edit", 4));
    }
    // Repeated resets while forgetting a network, including during recovery.
    for (int pass = 0; pass < 3; ++pass) {
        memcpy(sectors, baseline, sizeof(sectors));
        for (int attempt = 0; attempt < 2; ++attempt) {
            assert(config_store_load(NULL, &s));
            config_store_cleanup_boot();
            s.profile = 1;
            step = 0;
            cut = attempt ? 4097 : (pass == 0 ? 256 : pass == 1 ? 4609 : 5121);
            if (!setjmp(reboot)) {
                bool ok = config_store_save_settings(&s, true);
                assert(ok && pass == 2 && attempt == 1);
            }
            cut = 0;
        }
        assert(config_store_load(NULL, &s));
        config_store_cleanup_boot();
        s.profile = 1;
        assert(config_store_save_settings(&s, true));
        assert(config_store_load(NULL, NULL) && backup_empty() && !config_store_has_key("next", 4));
        for (unsigned i = 0; i + 8 <= sizeof(sectors); ++i) assert(memcmp(sectors+i, "next-key", 8));
    }
    safe_error = 1;
    assert(!config_store_save_wifi(1, "edit", 4, "edit-key", 8));
    assert(!config_store_has_key("edit", 4));
    safe_error = 2;
    assert(config_store_save_wifi(1, "edit", 4, "edit-key", 8));
    assert(config_store_has_key("edit", 4));
    flash_data[12] ^= 1;
    assert(!config_store_load(&wifi, &s) && pw_pid(&s) == 0x0001 && !wifi.ssid_len);
}
"@ | gcc -O2 -I $src -x c - -o $exe
if ($LASTEXITCODE) { throw 'Flash store test compilation failed.' }
& $exe
if ($LASTEXITCODE) { throw 'Flash store test failed.' }
'Flash store checks passed.'
