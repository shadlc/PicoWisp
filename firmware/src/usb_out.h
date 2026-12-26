#pragma once
#include "protocol.h"

// Follow declared frame boundaries within a write, even when the FIFO only
// allowed a single packet. Never search payload bytes for a new header.
static inline uint16_t pw_out_remaining(const uint8_t *p, unsigned n, uint16_t remaining) {
    if (!n || n % 64) return 0;
    if (remaining == UINT16_MAX) return remaining;
    if (remaining >= n) return (uint16_t)(remaining - n);
    p += remaining;
    n -= remaining;
    if (n < PW_FRAME_HEADER_SIZE || p[0] != 0xa5 || p[1] != 0x5a ||
        p[2] != PW_PROTOCOL_VERSION || p[3] != PW_MSG_TCP_DATA_IN) return UINT16_MAX;
    unsigned len = p[4] | ((unsigned)p[5] << 8);
    if (len > PW_MAX_PAYLOAD || len + PW_FRAME_OVERHEAD < n) return UINT16_MAX;
    return (uint16_t)(len + PW_FRAME_OVERHEAD - n);
}

static inline unsigned pw_out_next(uint16_t remaining, unsigned available) {
    if (remaining == UINT16_MAX || remaining < 128) return 64;
    unsigned bytes = remaining < available ? remaining : available;
    return bytes / 64 * 64;
}
