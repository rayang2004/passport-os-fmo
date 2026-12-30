#include "byd_legacy_frames.h"

#include <string.h>

const uint8_t byd_legacy_wake[] = {0x5a, 0xa5, 0xd5, 0x00, 0x00, 0xf5, 0xfa};
const uint8_t byd_legacy_version[] = {
    0x5a, 0xa5, 0xd1, 0x01, 0x4a, 0xec, 0x29, 0xcd, 0xba, 0xab,
    0xf2, 0xfb, 0xe3, 0x46, 0x7c, 0xc2, 0x54, 0xc5, 0xf5, 0xfa,
};

uint8_t byd_crc8(const uint8_t *data, size_t len)
{
    uint8_t crc = 0;
    while (len--) {
        crc ^= *data++;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc << 1) ^ ((crc & 0x80) ? 0x07 : 0);
        }
    }
    return crc;
}

uint32_t byd_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = UINT32_MAX;
    while (len--) {
        crc ^= *data++;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1) ? UINT32_C(0xedb88320) : 0);
        }
    }
    return crc ^ UINT32_MAX;
}

void byd_legacy_rx_feed(byd_legacy_rx_t *rx, const uint8_t *data, size_t len,
                        void (*emit)(const uint8_t payload[BYD_REPLY_LEN], void *arg), void *arg)
{
    while (len--) {
        rx->buf[rx->len++] = *data++;
        if (rx->len < BYD_FRAME_LEN) continue;
        const uint8_t *frame = rx->buf;
        bool header = (frame[0] == 0xa5 && frame[1] == 0x5a) ||
                      (frame[0] == 0xb5 && frame[1] == 0x5b);
        if (header && frame[18] == 0xf5 && frame[19] == 0xfa && byd_crc8(frame, 17) == frame[17]) {
            emit(frame + 2, arg);
            rx->len = 0;
        } else {
            --rx->len;
            memmove(rx->buf, rx->buf + 1, rx->len);
        }
    }
}

bool byd_legacy_parse_ka(const uint8_t reply[BYD_REPLY_LEN], uint16_t *g2)
{
    *g2 = ((uint16_t)reply[3] << 8) | reply[4];
    return reply[0] == BYD_RSP_KA && *g2 != 0 && (reply[9] == 0 || reply[9] == 0xff);
}

bool byd_legacy_parse_auth(const uint8_t reply[BYD_REPLY_LEN])
{
    return reply[0] == BYD_RSP_AUTH && reply[1] == 0xe2 && reply[2] == 1;
}

bool byd_legacy_parse_control(const uint8_t reply[BYD_REPLY_LEN], uint8_t cmd, uint8_t *result)
{
    if (reply[0] != BYD_RSP_CONTROL || reply[1] != 0xe5 || reply[2] != cmd) return false;
    *result = reply[3];
    return true;
}
