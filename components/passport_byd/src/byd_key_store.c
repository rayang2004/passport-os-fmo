#include "byd_key_store.h"

#include <stdio.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "mbedtls/platform_util.h"
static const char *TAG = "byd_store";
#define BYD_NVS_NS  "byd_keys"
#define BYD_NVS_KEY "blob_v1"
#endif

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool byd_parse_mac_le(const char *str, uint8_t out_le[6]) {
    if (!str || !out_le) return false;
    uint8_t bytes[6];
    int count = 0;
    const char *p = str;
    while (*p && count < 6) {
        if (*p == ':' || *p == '-' || *p == ' ') {
            ++p;
            continue;
        }
        int hi = hex_nibble(p[0]);
        int lo = p[1] ? hex_nibble(p[1]) : -1;
        if (hi < 0 || lo < 0) return false;
        bytes[count++] = (uint8_t)((hi << 4) | lo);
        p += 2;
    }
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    if (count != 6 || *p != '\0') return false;
    /* Store in NimBLE little-endian order */
    for (int i = 0; i < 6; ++i) {
        out_le[i] = bytes[5 - i];
    }
    return true;
}

void byd_format_mac_le(const uint8_t mac_le[6], char out[18]) {
    if (!mac_le || !out) return;
    snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
             mac_le[5], mac_le[4], mac_le[3], mac_le[2], mac_le[1], mac_le[0]);
}

void byd_format_mac_masked(const uint8_t mac_le[6], char out[18]) {
    if (!mac_le || !out) return;
    snprintf(out, 18, "%02X:%02X:**:**:%02X:%02X",
             mac_le[5], mac_le[4], mac_le[1], mac_le[0]);
}

bool byd_parse_hex(const char *str, uint8_t *out, size_t max_len, size_t *out_len) {
    if (!str || !out || max_len == 0) return false;
    size_t n = 0;
    const char *p = str;
    while (*p) {
        if (*p == ' ' || *p == ':' || *p == '-' || *p == '\t' || *p == '\r' || *p == '\n') {
            ++p;
            continue;
        }
        int hi = hex_nibble(p[0]);
        int lo = p[1] ? hex_nibble(p[1]) : -1;
        if (hi < 0 || lo < 0 || n >= max_len) return false;
        out[n++] = (uint8_t)((hi << 4) | lo);
        p += 2;
    }
    if (n == 0) return false;
    if (out_len) *out_len = n;
    return true;
}

bool byd_parse_uid11(const char *str, uint8_t out[11]) {
    if (!str || !out) return false;
    if (strlen(str) != 11) return false;
    for (int i = 0; i < 11; ++i) {
        if (str[i] < '0' || str[i] > '9') return false;
        out[i] = (uint8_t)str[i];
    }
    return true;
}

uint32_t byd_store_crc32(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= p[i];
        for (int b = 0; b < 8; ++b) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

byd_family_t byd_resolve_family(const byd_store_blob_t *store) {
    if (!store) return BYD_FAM_AUTO;
    bool has_leg = store->legacy.configured != 0;
    bool has_dk = store->dk.configured != 0 && store->dk.dk_len >= 1 && store->dk.dk_len <= 32;
    if (store->family == BYD_FAM_DK && has_dk) return BYD_FAM_DK;
    if (store->family == BYD_FAM_LEGACY && has_leg) return BYD_FAM_LEGACY;
    if (has_dk) return BYD_FAM_DK;
    if (has_leg) return BYD_FAM_LEGACY;
    return BYD_FAM_AUTO;
}

#ifdef ESP_PLATFORM
bool byd_store_load(byd_store_blob_t *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    out->magic = BYD_KEY_MAGIC;
    out->version = BYD_KEY_VERSION;
    out->family = BYD_FAM_AUTO;

    nvs_handle_t h = 0;
    if (nvs_open(BYD_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = sizeof(*out);
    byd_store_blob_t tmp;
    esp_err_t err = nvs_get_blob(h, BYD_NVS_KEY, &tmp, &len);
    nvs_close(h);
    if (err != ESP_OK || len != sizeof(tmp)) {
        mbedtls_platform_zeroize(&tmp, sizeof(tmp));
        return false;
    }
    uint32_t want = byd_store_crc32(&tmp, offsetof(byd_store_blob_t, crc32));
    if (tmp.magic != BYD_KEY_MAGIC || tmp.version != BYD_KEY_VERSION || tmp.crc32 != want) {
        ESP_LOGW(TAG, "stored BYD key blob invalid/corrupt, ignoring");
        mbedtls_platform_zeroize(&tmp, sizeof(tmp));
        return false;
    }
    *out = tmp;
    mbedtls_platform_zeroize(&tmp, sizeof(tmp));
    return true;
}

bool byd_store_save(byd_store_blob_t *blob) {
    if (!blob) return false;
    blob->magic = BYD_KEY_MAGIC;
    blob->version = BYD_KEY_VERSION;
    blob->crc32 = byd_store_crc32(blob, offsetof(byd_store_blob_t, crc32));

    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(BYD_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open failed: %s", esp_err_to_name(err));
        return false;
    }
    err = nvs_set_blob(h, BYD_NVS_KEY, blob, sizeof(*blob));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_set_blob/commit failed: %s", esp_err_to_name(err));
        return false;
    }
    return true;
}

bool byd_store_clear_family(byd_family_t fam) {
    byd_store_blob_t blob;
    byd_store_load(&blob);
    if (fam == BYD_FAM_LEGACY) {
        mbedtls_platform_zeroize(&blob.legacy, sizeof(blob.legacy));
    } else if (fam == BYD_FAM_DK) {
        mbedtls_platform_zeroize(&blob.dk, sizeof(blob.dk));
    } else {
        mbedtls_platform_zeroize(&blob, sizeof(blob));
        blob.magic = BYD_KEY_MAGIC;
        blob.version = BYD_KEY_VERSION;
        blob.family = BYD_FAM_AUTO;
    }
    bool ok = byd_store_save(&blob);
    mbedtls_platform_zeroize(&blob, sizeof(blob));
    return ok;
}
#else
bool byd_store_load(byd_store_blob_t *out) {
    if (out) {
        memset(out, 0, sizeof(*out));
        out->magic = BYD_KEY_MAGIC;
        out->version = BYD_KEY_VERSION;
    }
    return false;
}
bool byd_store_save(byd_store_blob_t *blob) { (void)blob; return false; }
bool byd_store_clear_family(byd_family_t fam) { (void)fam; return false; }
#endif
