#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CIV_KEYS_BLOB_SIZE 76
#define CIV_KEYS_VERSION 1
#define CIV_KEYS_NVS_NS "civ_keys"
#define CIV_KEYS_NVS_KEY "blob"

typedef struct {
    uint8_t kek_gen[16];
    uint8_t key_gen[16];
    uint8_t master_00[16];
    uint8_t master_12[16];
    uint32_t crc;
} civ_keys_t;

uint32_t civ_crc32_ieee(const uint8_t *data, size_t len);

/* Parse standard Switch prod.keys text (lines of `name = hex`).
 * Extracts aes_kek_generation_source, aes_key_generation_source,
 * master_key_00, and master_key_12. */
bool civ_keys_parse_text(const char *text, size_t len,
                         civ_keys_t *out, char *err, size_t err_cap);

/* Pack/unpack exact 76-byte CIVK v1 binary format matching Civ-Autoloader. */
void civ_keys_pack(const civ_keys_t *keys, uint8_t out[CIV_KEYS_BLOB_SIZE]);
bool civ_keys_unpack(const uint8_t in[CIV_KEYS_BLOB_SIZE], civ_keys_t *out);

#ifdef ESP_PLATFORM
bool civ_keys_load_nvs(civ_keys_t *out);
bool civ_keys_save_nvs(const civ_keys_t *keys);
bool civ_keys_clear_nvs(void);
#endif

#ifdef __cplusplus
}
#endif
