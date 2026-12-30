#include "civ_keys.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_log.h"
#include "nvs.h"
static const char *TAG = "civ_keys";
#endif

uint32_t civ_crc32_ieee(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint32_t)data[i];
        for (int b = 0; b < 8; b++) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

static void put_u16le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)(v >> 8);
}

static void put_u32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint16_t get_u16le(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0]) | ((uint16_t)p[1] << 8));
}

static uint32_t get_u32le(const uint8_t *p) {
    return ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool parse_hex16(const char *val, size_t len, uint8_t out[16]) {
    uint8_t nibbles[32];
    size_t count = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)val[i];
        if (c == ' ' || c == '\t') continue;
        int n = hex_nibble((char)c);
        if (n < 0) return false;
        if (count >= 32) return false;
        nibbles[count++] = (uint8_t)n;
    }
    if (count != 32) return false;
    for (size_t i = 0; i < 16; i++) {
        out[i] = (uint8_t)((nibbles[2 * i] << 4) | nibbles[2 * i + 1]);
    }
    return true;
}

static void trim_slice(const char **p, size_t *len) {
    while (*len > 0 && (**p == ' ' || **p == '\t' || **p == '\r')) {
        (*p)++;
        (*len)--;
    }
    while (*len > 0 && ((*p)[*len - 1] == ' ' || (*p)[*len - 1] == '\t' || (*p)[*len - 1] == '\r')) {
        (*len)--;
    }
}

static void set_err(char *err, size_t err_cap, const char *msg) {
    if (err && err_cap > 0) snprintf(err, err_cap, "%s", msg);
}

bool civ_keys_parse_text(const char *text, size_t len,
                         civ_keys_t *out, char *err, size_t err_cap) {
    if (!text || !out) {
        set_err(err, err_cap, "invalid input");
        return false;
    }
    memset(out, 0, sizeof(*out));
    unsigned got = 0;

    size_t pos = 0;
    while (pos < len) {
        size_t nl = pos;
        while (nl < len && text[nl] != '\n') nl++;
        const char *line = text + pos;
        size_t llen = nl - pos;
        pos = (nl < len) ? (nl + 1) : len;

        trim_slice(&line, &llen);
        if (llen == 0 || line[0] == '#') continue;

        const char *eq = (const char *)memchr(line, '=', llen);
        if (!eq) continue;

        const char *key = line;
        size_t klen = (size_t)(eq - line);
        const char *val = eq + 1;
        size_t vlen = llen - klen - 1;
        trim_slice(&key, &klen);
        trim_slice(&val, &vlen);

        uint8_t *dst = NULL;
        unsigned bit = 0;
        if (klen == 25 && memcmp(key, "aes_kek_generation_source", 25) == 0) {
            dst = out->kek_gen; bit = 1u << 0;
        } else if (klen == 25 && memcmp(key, "aes_key_generation_source", 25) == 0) {
            dst = out->key_gen; bit = 1u << 1;
        } else if (klen == 13 && memcmp(key, "master_key_00", 13) == 0) {
            dst = out->master_00; bit = 1u << 2;
        } else if (klen == 13 && memcmp(key, "master_key_12", 13) == 0) {
            dst = out->master_12; bit = 1u << 3;
        }
        if (dst) {
            if (!parse_hex16(val, vlen, dst)) {
                memset(out, 0, sizeof(*out));
                set_err(err, err_cap, "key value must be 32 hex characters (16 bytes)");
                return false;
            }
            got |= bit;
        }
    }

    if (got != 0x0Fu) {
        memset(out, 0, sizeof(*out));
        if (!(got & (1u << 0))) set_err(err, err_cap, "missing aes_kek_generation_source");
        else if (!(got & (1u << 1))) set_err(err, err_cap, "missing aes_key_generation_source");
        else if (!(got & (1u << 2))) set_err(err, err_cap, "missing master_key_00");
        else set_err(err, err_cap, "missing master_key_12");
        return false;
    }

    uint8_t blob[CIV_KEYS_BLOB_SIZE];
    civ_keys_pack(out, blob);
    out->crc = get_u32le(blob + 72);
    return true;
}

void civ_keys_pack(const civ_keys_t *keys, uint8_t out[CIV_KEYS_BLOB_SIZE]) {
    memset(out, 0, CIV_KEYS_BLOB_SIZE);
    memcpy(out, "CIVK", 4);
    put_u16le(out + 4, CIV_KEYS_VERSION);
    put_u16le(out + 6, 0);
    memcpy(out + 8, keys->kek_gen, 16);
    memcpy(out + 24, keys->key_gen, 16);
    memcpy(out + 40, keys->master_00, 16);
    memcpy(out + 56, keys->master_12, 16);
    uint32_t crc = civ_crc32_ieee(out, 72);
    put_u32le(out + 72, crc);
}

bool civ_keys_unpack(const uint8_t in[CIV_KEYS_BLOB_SIZE], civ_keys_t *out) {
    if (!in || !out) return false;
    if (memcmp(in, "CIVK", 4) != 0) return false;
    if (get_u16le(in + 4) != CIV_KEYS_VERSION) return false;
    uint32_t stored_crc = get_u32le(in + 72);
    uint32_t actual_crc = civ_crc32_ieee(in, 72);
    if (stored_crc != actual_crc) return false;

    memcpy(out->kek_gen, in + 8, 16);
    memcpy(out->key_gen, in + 24, 16);
    memcpy(out->master_00, in + 40, 16);
    memcpy(out->master_12, in + 56, 16);
    out->crc = stored_crc;
    return true;
}

#ifdef ESP_PLATFORM
bool civ_keys_load_nvs(civ_keys_t *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    nvs_handle_t h = 0;
    if (nvs_open(CIV_KEYS_NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    uint8_t blob[CIV_KEYS_BLOB_SIZE];
    size_t sz = sizeof(blob);
    esp_err_t err = nvs_get_blob(h, CIV_KEYS_NVS_KEY, blob, &sz);
    nvs_close(h);
    if (err != ESP_OK || sz != sizeof(blob)) return false;
    bool ok = civ_keys_unpack(blob, out);
    memset(blob, 0, sizeof(blob));
    if (!ok) ESP_LOGW(TAG, "stored key blob failed CRC check");
    return ok;
}

bool civ_keys_save_nvs(const civ_keys_t *keys) {
    if (!keys) return false;
    uint8_t blob[CIV_KEYS_BLOB_SIZE];
    civ_keys_pack(keys, blob);
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(CIV_KEYS_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        memset(blob, 0, sizeof(blob));
        return false;
    }
    err = nvs_set_blob(h, CIV_KEYS_NVS_KEY, blob, sizeof(blob));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    memset(blob, 0, sizeof(blob));
    return err == ESP_OK;
}

bool civ_keys_clear_nvs(void) {
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(CIV_KEYS_NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) return true;
    if (err != ESP_OK) return false;
    err = nvs_erase_key(h, CIV_KEYS_NVS_KEY);
    if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK;
}
#endif
