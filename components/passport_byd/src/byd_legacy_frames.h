#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BYD_FRAME_LEN 20
#define BYD_REPLY_LEN 15
#define BYD_RSP_KA 0x20
#define BYD_RSP_AUTH 0x21
#define BYD_RSP_VERSION 0x22
#define BYD_RSP_CONTROL 0x24

extern const uint8_t byd_legacy_wake[7];
extern const uint8_t byd_legacy_version[BYD_FRAME_LEN];

typedef struct {
    uint8_t buf[BYD_FRAME_LEN];
    size_t len;
} byd_legacy_rx_t;

uint8_t byd_crc8(const uint8_t *data, size_t len);
uint32_t byd_crc32(const uint8_t *data, size_t len);
void byd_legacy_rx_feed(byd_legacy_rx_t *rx, const uint8_t *data, size_t len,
                        void (*emit)(const uint8_t payload[BYD_REPLY_LEN], void *arg), void *arg);
bool byd_legacy_parse_ka(const uint8_t reply[BYD_REPLY_LEN], uint16_t *g2);
bool byd_legacy_parse_auth(const uint8_t reply[BYD_REPLY_LEN]);
bool byd_legacy_parse_control(const uint8_t reply[BYD_REPLY_LEN], uint8_t cmd, uint8_t *result);
