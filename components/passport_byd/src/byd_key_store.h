#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BYD_KEY_MAGIC      0x4B445942u  /* "BYDK" */
#define BYD_KEY_VERSION    1u
#define BYD_DK_MAX_SECRET  64u

typedef enum {
    BYD_FAM_AUTO = 0,
    BYD_FAM_LEGACY = 1,
    BYD_FAM_DK = 2,
} byd_family_t;

typedef struct {
    uint8_t configured;
    uint8_t car_addr_type; /* 0 = Public, 1 = Random */
    uint8_t car_mac[6];    /* NimBLE little-endian order */
    uint8_t uid11[11];     /* ASCII digits */
    uint8_t pwd14[14];     /* 28-hex raw bytes */
    uint16_t tx_handle;
    uint16_t rx_handle;
    uint16_t cccd_handle;
} byd_legacy_cred_t;

typedef struct {
    uint8_t configured;
    uint8_t car_addr_type; /* 0 = Public, 1 = Random */
    uint8_t car_mac[6];    /* NimBLE little-endian order */
    uint8_t key_slot;
    uint8_t protocol_ver;
    uint8_t dk_len;        /* 16..64 */
    uint8_t reserved;
    uint8_t dk_bytes[BYD_DK_MAX_SECRET];
    uint64_t expire_time_ms;
    uint16_t tx_handle;
    uint16_t rx_handle;
    uint16_t cccd_handle;
} byd_dk_cred_t;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t family; /* byd_family_t */
    byd_legacy_cred_t legacy;
    byd_dk_cred_t dk;
    uint32_t crc32;
} byd_store_blob_t;

/* Pure host-testable helpers */
bool byd_parse_mac_le(const char *str, uint8_t out_le[6]);
void byd_format_mac_le(const uint8_t mac_le[6], char out[18]);
void byd_format_mac_masked(const uint8_t mac_le[6], char out[18]);
bool byd_parse_hex(const char *str, uint8_t *out, size_t max_len, size_t *out_len);
bool byd_parse_uid11(const char *str, uint8_t out[11]);
uint32_t byd_store_crc32(const void *data, size_t len);
byd_family_t byd_resolve_family(const byd_store_blob_t *store);

/* NVS persistence (ESP-IDF; no-op returning false on host) */
bool byd_store_load(byd_store_blob_t *out);
bool byd_store_save(byd_store_blob_t *blob);
bool byd_store_clear_family(byd_family_t fam);

#ifdef __cplusplus
}
#endif
