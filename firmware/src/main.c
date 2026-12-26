#include "pico/cyw43_arch.h"
#include "pico/stdlib.h"
#include "tusb.h"
#include "hardware/watchdog.h"
#include "pico/bootrom.h"
#include "link.h"
#include "pico/multicore.h"
#include "pico/flash.h"

#include <stdatomic.h>
static atomic_bool usb_alive;

static void usb_worker(void) {
    if (!flash_safe_execute_core_init()) panic("USB core flash lockout");
    tusb_init();
    while (true) {
        tud_task();
        link_flush();
        atomic_store_explicit(&usb_alive, true, memory_order_relaxed);
    }
}

#include "device_settings.h"
#include "service.h"
#include "tcp_bridge.h"
#include "wifi_manager.h"

void usb_set_boot_identity(const device_settings_t *settings);

int main(void) {
    // Capture the previous reset cause before enabling the watchdog; the boot counter uses only scratch, so flash is not worn.
    bool timeout = watchdog_hw->reason == WATCHDOG_REASON_TIMER_BITS &&
                   watchdog_caused_reboot() && watchdog_enable_caused_reboot();
    const uint32_t starting = 0x50570000u;
    uint32_t marker = watchdog_hw->scratch[0];
    unsigned failures = timeout && marker > starting && marker <= starting + 3 ? marker - starting : 0;
    if (failures == 3) {
        watchdog_hw->scratch[0] = 0;
        rom_reset_usb_boot(0, 0);
    }
    watchdog_hw->scratch[0] = starting + failures + 1;
    watchdog_enable(8000, true);
    stdio_init_all();

    if (cyw43_arch_init_with_country(device_settings_country()) != 0) {
        while (true) tight_loop_contents();
    }
    cyw43_arch_enable_sta_mode();

    device_settings_init();
    usb_set_boot_identity(device_settings_current());
    wifi_manager_init();
    link_init();
    tcp_bridge_init();
    service_init(timeout);
    uint32_t last_check = time_us_32();
    bool starting_up = true;
    multicore_launch_core1(usb_worker);

    while (true) {
        cyw43_arch_poll();
        wifi_manager_tick();
        link_receive();
        service_tick();
        tcp_bridge_tick();
        tcp_bridge_sample();
        // Feed the watchdog only when both cores' loops have made progress.
        uint32_t now = time_us_32();
        if (now - last_check >= 250000u) {
            last_check = now;
            if (!atomic_exchange_explicit(&usb_alive, false, memory_order_relaxed)) continue;
            if (starting_up) {
                watchdog_hw->scratch[0] = 0;
                starting_up = false;
            }
            watchdog_update();
        }
    }
}
