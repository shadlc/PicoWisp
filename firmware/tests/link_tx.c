// Host test: compile with src/link.c and src/protocol.c, including tests and src.
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "app_config.h"
#include "link.h"
#include "protocol.h"
#include "service.h"
#include "tusb.h"
#include "usb_out.h"

static uint8_t expected[PW_LINK_TX_BUF_SIZE];
static unsigned used, room;
static bool connected;

bool tud_cdc_connected(void) { return connected; }
uint32_t tud_cdc_available(void) { return 0; }
uint32_t tud_cdc_read(void *data, uint32_t size) { (void)data; (void)size; return 0; }
uint32_t tud_cdc_write_available(void) { return room; }
void tud_cdc_write_flush(void) {
    uint8_t packet[2048];
    while (room && link_tx_pending()) {
        unsigned limit = room < sizeof(packet) ? room : sizeof(packet);
        unsigned n = link_tx_pull(packet, limit);
        assert(n && n <= used && n <= limit && !memcmp(packet, expected, n));
        used -= n;
        room -= n;
        memmove(expected, expected + n, used);
    }
}
void tud_cdc_read_flush(void) {}
bool tud_cdc_write_clear(void) { return true; }
void service_on_link_lost(void) { used = 0; }
void service_handle_frame(uint8_t type, const uint8_t *p, uint16_t n) {
    (void)type; (void)p; (void)n; assert(0);
}

uint32_t tud_cdc_write(const void *data, uint32_t size) {
    assert(size && size <= room && size <= used);
    unsigned n = 1u + rand() % size;
    assert(!memcmp(data, expected, n));
    used -= n;
    room -= n;
    memmove(expected, expected + n, used);
    return n;
}

int main(void) {
    assert(pw_crc16((const uint8_t *)"123456789", 9) == 0x29B1u);
    uint8_t bytes[PW_MAX_PAYLOAD + 4];
    uint16_t ref = 0xFFFFu;
    for (unsigned i = 0; i < sizeof(bytes); ++i) {
        bytes[i] = (uint8_t)i;
        ref ^= (uint16_t)bytes[i] << 8;
        for (unsigned bit = 0; bit < 8; ++bit)
            ref = (uint16_t)((ref << 1) ^ ((ref & 0x8000u) ? 0x1021u : 0u));
        assert(pw_crc16(bytes, i + 1) == ref);
    }
    uint8_t first[64] = {0xa5, 0x5a, PW_PROTOCOL_VERSION, PW_MSG_TCP_DATA_IN};
    for (unsigned len = 0; len <= PW_MAX_PAYLOAD + 1; ++len) {
        first[4] = (uint8_t)len;
        first[5] = (uint8_t)(len >> 8);
        uint16_t left = pw_out_remaining(first, 64, 0);
        unsigned next = pw_out_next(left, 4096);
        assert(next >= 64 && next <= 1024 && next % 64 == 0);
        if (next > 64) assert(len <= PW_MAX_PAYLOAD && next + 64 <= len + PW_FRAME_OVERHEAD);
        if (len == PW_MAX_PAYLOAD) assert(next == 960);
        assert(pw_out_remaining(first, 63, left) == 0);
        assert(pw_out_next(left, 64) == 64);
    }
    // Four 1032-byte frames start at offsets 0, 8, 16, 24 within USB packets.
    uint8_t batch[4 * (PW_MAX_PAYLOAD + PW_FRAME_OVERHEAD)] = {0};
    first[4] = 0;
    first[5] = 4;
    for (unsigned pos = 0; pos < sizeof(batch); pos += sizeof(batch) / 4)
        memcpy(batch + pos, first, PW_FRAME_HEADER_SIZE);
    for (unsigned room = 64; room <= 1024; room += 64) {
        uint16_t left = 0;
        unsigned transfers = 0;
        for (unsigned pos = 0; pos < sizeof(batch); ++transfers) {
            unsigned n = pw_out_next(left, room);
            assert(n && n <= room);
            if (n > 64) assert(n <= sizeof(batch) / 4 - pos % (sizeof(batch) / 4));
            if (n > sizeof(batch) - pos) n = sizeof(batch) - pos;
            left = pw_out_remaining(batch + pos, n, left);
            pos += n;
        }
        assert(!left);
        if (room == 1024) assert(transfers == 9);
    }
    link_init();
    connected = true;
    link_flush();
    link_receive();
    for (unsigned i = 0; i < 50000; ++i) {
        uint8_t frame[PW_MAX_PAYLOAD + PW_FRAME_OVERHEAD] = {0xa5, 0x5a, PW_PROTOCOL_VERSION, (uint8_t)i};
        unsigned len = i % 3 == 0 ? PW_MAX_PAYLOAD : rand() % (PW_MAX_PAYLOAD + 1);
        frame[4] = (uint8_t)len;
        frame[5] = (uint8_t)(len >> 8);
        for (unsigned j = 0; j < len; ++j) frame[6 + j] = (uint8_t)(i + j);
        uint16_t crc = pw_crc16(frame + 2, 4 + len);
        frame[6 + len] = (uint8_t)crc;
        frame[7 + len] = (uint8_t)(crc >> 8);
        unsigned total = len + PW_FRAME_OVERHEAD;
        bool fits = used + total <= sizeof(expected);
        if (i & 1u) {
            assert(link_send(frame[3], frame + 6, len) == fits);
        } else {
            unsigned before = link_tx_free();
            uint8_t *dest = link_reserve(frame[3], len);
            assert((dest != NULL) == fits);
            if (dest) {
                memcpy(dest, frame + 6, len);
                assert(link_tx_free() == before);
                link_commit(dest);
            }
        }
        if (fits) {
            memcpy(expected + used, frame, total);
            used += total;
        }
        room = rand() % 1024;
        link_flush();
        assert(link_tx_free() == sizeof(expected) - used);
        if (i % 4001 == 4000) {
            connected = false;
            assert(!link_tx_pending());
            link_flush();
            // Reconnect before the network core notices the old session ended.
            connected = true;
            link_flush();
            link_receive();
            assert(!used && link_tx_free() == sizeof(expected));
            connected = true;
            link_flush();
            link_receive();
        }
    }
    room = sizeof(expected);
    link_flush();
    assert(!used);
}
