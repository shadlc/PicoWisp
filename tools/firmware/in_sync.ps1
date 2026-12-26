param([string]$Build = "$PSScriptRoot/../../firmware/build")
$ErrorActionPreference = 'Stop'
$cache = Get-Content "$Build/CMakeCache.txt" -Encoding utf8
$sdk = ($cache -match '^PICO_SDK_PATH:PATH=') -replace '^PICO_SDK_PATH:PATH=', ''
$defs = Get-ChildItem "$sdk/src/rp2350" -Recurse -Filter 'usb*.h' |
    Select-String -Encoding utf8 '#define USB_BUF_CTRL' | ForEach-Object Line
# Compile the generated driver functions, not a second implementation of the fast path.
$driver = Get-Content "$Build/rp_usb_copy64.c" -Raw -Encoding utf8
$start = $driver.IndexOf('static uint16_t __tusb_irq_path_func(sync_ep_buffer)')
$end = $driver.IndexOf('// Returns true if transfer is complete', $start)
$functions = $driver.Substring($start, $end - $start)
$exe = Join-Path $Build 'sync_compare.exe'
@'
#include <assert.h>
#include <stdint.h>
#include <string.h>
#define __tusb_irq_path_func(x) x
#define TU_LOG(...)
#define __unused
#define pico_trace(...)
#define unaligned_memcpy memcpy
#define EP_CTRL_DOUBLE_BUFFERED_BITS 2
static unsigned reads;
#define _hw_endpoint_buffer_control_get_value32(ep) (++reads, (ep)->ctrl)
struct hw_endpoint {
    uint8_t ep_addr, rx, *user_buf, *hw_data_buf;
    uint16_t wMaxPacketSize, remaining_len, xferred_len;
    uint32_t *endpoint_control, ctrl;
};
'@ + "`n" + ($defs -join "`n") + "`n" + $functions + @'
int main(void) {
    for (unsigned a = 0; a <= 64; ++a) for (unsigned b = 0; b <= 64; ++b)
    for (unsigned flags = 0; flags < 16; ++flags) for (unsigned c = 0; c <= 2; c += 2) {
        uint32_t ctrl = a | (b << 16) | ((flags & 3) << 13) | ((flags >> 2) << 29);
        struct hw_endpoint ep = {0x82, 0, 0, 0, 64, 512, 128, &c, ctrl};
        reads = 0;
        _hw_endpoint_xfer_sync(&ep);
        assert(ep.xferred_len == 128 + a + ((c && a == 64) ? b : 0));
        assert(ep.remaining_len == ((a == 64 && (!c || b == 64)) ? 512 : 0));
        assert((reads == 1) == (c && a == 64 && b == 64));
    }
}
'@ | gcc -O2 -x c - -o $exe
if ($LASTEXITCODE) { throw 'Failed to compile the generated IN sync test.' }
& $exe
if ($LASTEXITCODE) { throw 'IN sync test failed.' }
