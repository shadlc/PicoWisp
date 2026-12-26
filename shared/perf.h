#pragma once

#include <stdint.h>

typedef struct {
    uint32_t handshake_us, notify_us, dequeue_us;
    uint16_t ahead_bytes;
    uint8_t id, syn_retries;
} pw_open_timing_t;

// One little-endian uint32_t per column, in wire order.
#define PW_PERF_FIELDS(X) \
    X(end_ms) X(span_ms) X(rx_B) X(out_B) X(up_B) X(frames) X(flows) \
    X(loops) X(cdc_pending) X(queue_block) X(queue_peak_B) X(rings_peak) \
    X(rx_retry) X(low_wnd) X(rx_calls) X(no_credit) X(write_fail) X(max_loop_us)
#define PW_INDEX(name) PW_##name,
enum { PW_PERF_FIELDS(PW_INDEX) PW_PERF_COUNT };
#undef PW_INDEX
