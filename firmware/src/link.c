#include "link.h"

#include <string.h>

#include "app_config.h"
#include "protocol.h"
#include "service.h"
#include "tusb.h"

#define LINK_RX_BUF_SIZE (PW_MAX_PAYLOAD + PW_FRAME_OVERHEAD + 64u)

// Keep a wrapping frame contiguous for CRC, then copy only its overflow.
static uint8_t s_tx_buf[PW_LINK_TX_BUF_SIZE + PW_FRAME_OVERHEAD + PW_MAX_PAYLOAD];
_Static_assert((PW_LINK_TX_BUF_SIZE & (PW_LINK_TX_BUF_SIZE - 1u)) == 0, "TX counters wrap at a power of two");
// Core 1 owns TinyUSB. It stops touching the queues until core 0 acknowledges a drop.
enum { USB_OFFLINE, USB_ONLINE, USB_DROPPED };
static _Atomic unsigned s_usb_state;
static _Atomic uint32_t s_tx_head, s_tx_tail;
static _Atomic unsigned s_in_count;
static uint8_t s_in[1024];

static uint8_t s_rx_buf[LINK_RX_BUF_SIZE];
static uint16_t s_rx_len;
static bool s_connected;

static uint16_t read_u16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static void rx_drop(uint16_t count) {
    if (count >= s_rx_len) {
        s_rx_len = 0;
        return;
    }
    memmove(s_rx_buf, s_rx_buf + count, (size_t)(s_rx_len - count));
    s_rx_len = (uint16_t)(s_rx_len - count);
}

static void process_rx(void) {
    while (s_rx_len >= 2) {
        if (s_rx_buf[0] != 0xA5u || s_rx_buf[1] != 0x5Au) {
            uint16_t pos = 1;
            while (pos + 1u < s_rx_len &&
                   !(s_rx_buf[pos] == 0xA5u && s_rx_buf[pos + 1u] == 0x5Au)) {
                ++pos;
            }
            if (pos + 1u < s_rx_len) {
                rx_drop(pos);
                continue;
            }
            if (s_rx_buf[s_rx_len - 1u] == 0xA5u) {
                s_rx_buf[0] = 0xA5u;
                s_rx_len = 1;
            } else {
                s_rx_len = 0;
            }
            return;
        }

        if (s_rx_len < PW_FRAME_HEADER_SIZE) return;
        if (s_rx_buf[2] != PW_PROTOCOL_VERSION) {
            rx_drop(1);
            continue;
        }

        uint16_t payload_len = read_u16(s_rx_buf + 4);
        if (payload_len > PW_MAX_PAYLOAD) {
            rx_drop(1);
            continue;
        }

        uint16_t frame_len = (uint16_t)(PW_FRAME_OVERHEAD + payload_len);
        if (s_rx_len < frame_len) return;

        uint16_t expected_crc = read_u16(s_rx_buf + PW_FRAME_HEADER_SIZE + payload_len);
        uint16_t actual_crc = pw_crc16(s_rx_buf + 2,
                                       (uint16_t)(4u + payload_len));
        if (actual_crc != expected_crc) {
            rx_drop(1);
            continue;
        }

        uint8_t type = s_rx_buf[3];
        service_handle_frame(type, s_rx_buf + PW_FRAME_HEADER_SIZE, payload_len);
        rx_drop(frame_len);
    }
}

void link_init(void) {
    s_in_count = 0;
    s_tx_head = 0;
    s_tx_tail = 0;
    s_rx_len = 0;
    s_connected = false;
    s_usb_state = USB_OFFLINE;
}

bool link_connected(void) {
    return s_connected;
}

uint32_t link_tx_tail(void) { return s_tx_tail; }
bool link_tx_consumed(uint32_t mark) { return (int32_t)(s_tx_head - mark) >= 0; }

uint16_t link_tx_free(void) {
    return (uint16_t)(PW_LINK_TX_BUF_SIZE - (s_tx_tail - s_tx_head));
}

bool link_send(uint8_t type, const uint8_t *payload, uint16_t len) {
    uint8_t *dest = link_reserve(type, len);
    if (!dest) return false;
    if (len) memcpy(dest, payload, len);
    link_commit(dest);
    return true;
}

uint8_t *link_reserve(uint8_t type, uint16_t len) {
    if (!s_connected || len > PW_MAX_PAYLOAD || link_tx_free() < PW_FRAME_OVERHEAD + len) return NULL;

    uint16_t offset = s_tx_tail % PW_LINK_TX_BUF_SIZE;
    uint8_t *frame = s_tx_buf + offset;
    frame[0] = 0xA5u;
    frame[1] = 0x5Au;
    frame[2] = PW_PROTOCOL_VERSION;
    frame[3] = type;
    frame[4] = (uint8_t)(len & 0xFFu);
    frame[5] = (uint8_t)(len >> 8);
    return frame + PW_FRAME_HEADER_SIZE;
}

void link_commit(uint8_t *payload) {
    uint8_t *frame = payload - PW_FRAME_HEADER_SIZE;
    uint16_t offset = (uint16_t)(frame - s_tx_buf);
    uint16_t len = read_u16(frame + 4);
    uint16_t total = (uint16_t)(PW_FRAME_OVERHEAD + len);
    uint16_t crc = pw_crc16(frame + 2, (uint16_t)(4u + len));
    frame[PW_FRAME_HEADER_SIZE + len] = (uint8_t)(crc & 0xFFu);
    frame[PW_FRAME_HEADER_SIZE + len + 1u] = (uint8_t)(crc >> 8);
    if (offset + total > PW_LINK_TX_BUF_SIZE) {
        memcpy(s_tx_buf, s_tx_buf + PW_LINK_TX_BUF_SIZE, offset + total - PW_LINK_TX_BUF_SIZE);
    }
    s_tx_tail = s_tx_tail + total;
}

void link_receive(void) {
    unsigned state = s_usb_state;
    if (state == USB_DROPPED) {
        bool notify = s_connected;
        link_init();
        if (notify) service_on_link_lost();
        return;
    }
    if (state != USB_ONLINE) return;
    s_connected = true;
    unsigned count = s_in_count;
    if (!count) return;
    for (unsigned pos = 0; pos < count;) {
        unsigned n = LINK_RX_BUF_SIZE - s_rx_len;
        if (n > count - pos) n = count - pos;
        memcpy(s_rx_buf + s_rx_len, s_in + pos, n);
        s_rx_len += n;
        pos += n;
        process_rx();
    }
    s_in_count = 0;
}

// Called only by the USB core, including the CDC transfer-complete callback.
bool link_tx_pending(void) {
    return s_usb_state == USB_ONLINE && tud_cdc_connected() && s_tx_head != s_tx_tail;
}

uint16_t link_tx_pull(uint8_t *dest, uint16_t limit) {
    uint32_t head = s_tx_head;
    uint32_t n = s_tx_tail - head;
    if (n > limit) n = limit;
    uint32_t offset = head % PW_LINK_TX_BUF_SIZE;
    uint32_t first = PW_LINK_TX_BUF_SIZE - offset;
    if (first > n) first = n;
    memcpy(dest, s_tx_buf + offset, first);
    if (n > first) memcpy(dest + first, s_tx_buf, n - first);
    s_tx_head = head + n;
    return (uint16_t)n;
}

void link_flush(void) {
    unsigned state = s_usb_state;
    if (state == USB_DROPPED) return;
    if (!tud_cdc_connected()) {
        if (state == USB_ONLINE) {
            tud_cdc_write_clear();
            tud_cdc_read_flush();
            s_usb_state = USB_DROPPED;
        }
        return;
    }
    if (state == USB_OFFLINE) s_usb_state = USB_ONLINE;
    if (!s_in_count && tud_cdc_available()) s_in_count = tud_cdc_read(s_in, sizeof(s_in));
    tud_cdc_write_flush();
}
