#include "protocol.h"

uint16_t pw_crc16(const uint8_t *data, uint16_t len) {
    // Expand the eight single-bit remainders into a byte table at compile time.
#define CRC2(x) (x), (x) ^ 0x1021
#define CRC4(x) CRC2(x), CRC2((x) ^ 0x2042)
#define CRC8(x) CRC4(x), CRC4((x) ^ 0x4084)
#define CRC16_ROW(x) CRC8(x), CRC8((x) ^ 0x8108)
    static const uint16_t table[256] = {
        CRC16_ROW(0x0000), CRC16_ROW(0x1231), CRC16_ROW(0x2462), CRC16_ROW(0x3653),
        CRC16_ROW(0x48C4), CRC16_ROW(0x5AF5), CRC16_ROW(0x6CA6), CRC16_ROW(0x7E97),
        CRC16_ROW(0x9188), CRC16_ROW(0x83B9), CRC16_ROW(0xB5EA), CRC16_ROW(0xA7DB),
        CRC16_ROW(0xD94C), CRC16_ROW(0xCB7D), CRC16_ROW(0xFD2E), CRC16_ROW(0xEF1F)
    };
#undef CRC16_ROW
#undef CRC8
#undef CRC4
#undef CRC2
    uint16_t crc = 0xFFFFu;
    for (uint16_t i = 0; i < len; ++i) {
        crc = (uint16_t)((crc << 8) ^ table[(crc >> 8) ^ data[i]]);
    }
    return crc;
}
