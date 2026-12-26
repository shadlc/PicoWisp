param([string]$Build = "$PSScriptRoot/../../firmware/build")
$ErrorActionPreference = 'Stop'
$main = Get-Content "$PSScriptRoot/../../firmware/src/main.c" -Raw -Encoding utf8
$start = $main.IndexOf('    bool timeout =')
$end = $main.IndexOf('    stdio_init_all();', $start)
$feed = $main.IndexOf('        uint32_t now = time_us_32();')
$stop = $main.IndexOf('            watchdog_update();', $feed) + '            watchdog_update();'.Length
$exe = "$Build/watchdog.exe"
@"
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdatomic.h>
#define WATCHDOG_REASON_TIMER_BITS 1
struct { uint32_t reason, scratch[8]; } hw, *watchdog_hw = &hw;
static bool normal, enabled, starting_up;
static atomic_bool usb_alive;
static uint32_t now_us, last_check, feeds;
#define watchdog_caused_reboot() normal
#define watchdog_enable_caused_reboot() enabled
#define rom_reset_usb_boot(a,b) return -1
#define watchdog_enable(ms,pause) assert(ms == 8000)
#define watchdog_update() ++feeds
#define time_us_32() now_us
static int boot(void) {
$($main.Substring($start,$end-$start))
    starting_up = true;
    return timeout;
}
static void poll(void) {
    do {
$($main.Substring($feed,$stop-$feed))
        }
    } while (0);
}
int main(void) {
    assert(boot() == 0);
    enabled = normal = true;
    hw.reason = 1;
    assert(boot() == 1);
    assert(boot() == 1);
    assert(boot() == -1 && !hw.scratch[0]);
    hw.reason = 2;
    assert(boot() == 0);
    hw.reason = 1;
    normal = false;
    assert(boot() == 0);
    normal = true; enabled = false;
    assert(boot() == 0);
    enabled = true;
    now_us = 250000;
    poll();
    assert(!feeds && hw.scratch[0]);
    usb_alive = true;
    now_us += 250000;
    poll();
    assert(feeds == 1 && !hw.scratch[0]);
    now_us += 250000;
    poll();
    assert(feeds == 1);
    assert(boot() == 1);
}
"@ | Set-Content "$Build/watchdog_test.c" -Encoding utf8
gcc -O2 "$Build/watchdog_test.c" -o $exe
if ($LASTEXITCODE) { throw 'Watchdog test compilation failed.' }
& $exe
if ($LASTEXITCODE) { throw 'Watchdog test failed.' }
'Watchdog checks passed.'
