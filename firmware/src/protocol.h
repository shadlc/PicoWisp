#ifndef PICOWISP_PROTOCOL_H
#define PICOWISP_PROTOCOL_H

#include <stdint.h>

// USB CDC carries binary frames:
//   A5 5A | version u8 | type u8 | length u16le | payload | crc16 u16le
// CRC-16/CCITT-FALSE covers version, type, length and payload.
#define PW_PROTOCOL_VERSION             2u
#define PW_FRAME_HEADER_SIZE            6u
#define PW_FRAME_OVERHEAD               (PW_FRAME_HEADER_SIZE + 2u)
#define PW_DOWNLOAD_WINDOW              32768u
#define PW_MAX_PAYLOAD                  1024u
#define PW_MAX_TCP_DATA                 (PW_MAX_PAYLOAD - 1u)

enum {
    // PC -> Pico
    PW_MSG_HELLO                    = 0x01,
    PW_MSG_GET_STATUS               = 0x02,
    PW_MSG_WIFI_SCAN                = 0x03,
    PW_MSG_WIFI_CONNECT             = 0x04,
    PW_MSG_WIFI_DISCONNECT          = 0x05,
    PW_MSG_TCP_OPEN                 = 0x06,
    PW_MSG_TCP_DATA_IN              = 0x07,
    PW_MSG_TCP_CLOSE                = 0x08,
    PW_MSG_SET_SETTINGS             = 0x09,
    PW_MSG_BOOTSEL                  = 0x0A,
    PW_MSG_TCP_CONSUMED             = 0x0B, // ID and consumed download bytes (u16le)
    PW_MSG_TCP_FIN                  = 0x0C, // End upload, keep receiving

    // Pico -> PC
    PW_MSG_HELLO_REPLY              = 0x81,
    PW_MSG_STATUS                   = 0x82,
    PW_MSG_SCAN_RESULT              = 0x83, // SSID followed by one saved-key flag, never key bytes
    PW_MSG_SCAN_DONE                = 0x84,
    PW_MSG_CMD_RESULT               = 0x85,
    PW_MSG_TCP_OPENED               = 0x86,
    PW_MSG_TCP_DATA_OUT             = 0x87,
    PW_MSG_TCP_CREDIT               = 0x88,
    PW_MSG_TCP_CLOSED               = 0x89,
    PW_MSG_SETTINGS                 = 0x8A,
    PW_MSG_PERF                     = 0x8B, // Base counters; the phase and TCP columns in shared/perf.h are not emitted.
    PW_MSG_CAPABILITIES             = 0x8C,
    PW_MSG_DEVICE_INFO              = 0x8D,
    PW_MSG_OPEN_TIMING              = 0x8E,
    PW_MSG_HEALTH                   = 0x8F,
    PW_MSG_PROFILES                 = 0x90,
    PW_MSG_TCP_TARGET               = 0x91, // Established tunnel's resolved IPv4 and destination port.
};

enum {
    PW_CAP_BOOTSEL                  = 1u << 0,
    PW_CAP_WIFI_SLOT                = 1u << 1,
    PW_CAP_TCP_TARGET               = 1u << 2,
};

// Schema 4 adds the USB vendor ID and a UTF-16LE manufacturer string. The schema is carried in the
// extended hello reply and every settings frame.
#include "../../shared/perf.h"
#include "../../shared/settings.h"

enum {
    PW_WIFI_PM_PERFORMANCE          = 0,
    PW_WIFI_PM_OFF                  = 1,
    PW_WIFI_PM_MAX_SAVINGS          = 2,
};

typedef enum {
    PW_RESULT_OK                    = 0,
    PW_RESULT_INVALID               = 1,
    PW_RESULT_BUSY                  = 2,
    PW_RESULT_FLASH                 = 3,
    PW_RESULT_DRIVER                = 4,
} pw_result_t;

typedef enum {
    PW_TCP_CLOSE_NORMAL             = 0,
    PW_TCP_CLOSE_TIMEOUT            = 1,
    PW_TCP_CLOSE_DNS                = 2,
    PW_TCP_CLOSE_CONNECT            = 3,
    PW_TCP_CLOSE_MEMORY             = 4,
    PW_TCP_CLOSE_NO_WIFI            = 5,
    PW_TCP_CLOSE_INVALID            = 6,
    PW_TCP_CLOSE_SEND_FAILED        = 7,
    PW_TCP_CLOSE_RX_OVERFLOW        = 8,
    PW_TCP_CLOSE_ABORTED            = 9,
    PW_TCP_CLOSE_PROTOCOL           = 10,
} pw_tcp_close_reason_t;

uint16_t pw_crc16(const uint8_t *data, uint16_t len);

#endif
