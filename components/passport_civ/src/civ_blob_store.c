#include "civ_blob_store.h"
#include "civ_assets_manifest.h"
#include "civ_keys.h"

#include "mbedtls/sha256.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include <fcntl.h>
#include <unistd.h>
#if __has_include("miniz.h")
#include "miniz.h"
#define CIV_USE_ROM_MINIZ 1
#elif __has_include("rom/miniz.h")
#include "rom/miniz.h"
#define CIV_USE_ROM_MINIZ 1
#elif __has_include("esp32c3/rom/miniz.h")
#include "esp32c3/rom/miniz.h"
#define CIV_USE_ROM_MINIZ 1
#else
#error "ESP_PLATFORM build requires ROM miniz.h for CIVB decompression"
#endif
static const char *TAG = "civ_blob";
#else
#include <zlib.h>
#define CIV_USE_ROM_MINIZ 0
#endif

#define CIVB_HEADER_SIZE 24
#define CIVB_ENTRY_SIZE 12
#define CIVB_VERSION 1
#define CIVB_FLAG_DEFLATE_RAW 1

static const uint8_t kTplMagic[8] = {'C', 'I', 'V', '7', 0x01, 0x00, 0x00, 0x00};
static const char kApplyMarker1[] = "__cfsPersistInstaller";
static const char kApplyMarker2[] = "__cfsCreateInstaller";

static uint16_t get_u16le(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0]) | ((uint16_t)p[1] << 8));
}

static uint32_t get_u32le(const uint8_t *p) {
    return ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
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

static uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint32_t)data[i];
        for (int b = 0; b < 8; b++) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return crc;
}

static const char kB64Table[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static bool is_b64_char(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=';
}

size_t civ_b64_encoded_len(size_t raw_len) {
    return raw_len ? (((raw_len + 2u) / 3u) * 4u) : 0u;
}

size_t civ_base64_encode(const uint8_t *in, size_t len, char *out, size_t out_cap) {
    size_t need = civ_b64_encoded_len(len);
    if (!out || out_cap < need) return 0;
    size_t i = 0, o = 0;
    while (i + 3 <= len) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | in[i + 2];
        out[o++] = kB64Table[(v >> 18) & 0x3fu];
        out[o++] = kB64Table[(v >> 12) & 0x3fu];
        out[o++] = kB64Table[(v >> 6) & 0x3fu];
        out[o++] = kB64Table[v & 0x3fu];
        i += 3;
    }
    if (i < len) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < len) v |= (uint32_t)in[i + 1] << 8;
        out[o++] = kB64Table[(v >> 18) & 0x3fu];
        out[o++] = kB64Table[(v >> 12) & 0x3fu];
        out[o++] = (i + 1 < len) ? kB64Table[(v >> 6) & 0x3fu] : '=';
        out[o++] = '=';
    }
    return o;
}

void civ_sha256_to_hex(const uint8_t sha[32], char out[65]) {
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[2 * i] = hex[sha[i] >> 4];
        out[2 * i + 1] = hex[sha[i] & 0x0fu];
    }
    out[64] = '\0';
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool civ_hex_to_sha256(const char *hex, uint8_t out[32]) {
    if (!hex || !out) return false;
    if (strlen(hex) != 64) return false;
    for (int i = 0; i < 32; i++) {
        int hi = hex_nibble(hex[2 * i]);
        int lo = hex_nibble(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

void civ_blob_default_digest(civ_blob_kind_t kind, civ_digest_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (kind == CIV_BLOB_KIND_TPL) {
        out->raw_size = CIV_DEFAULT_TPL_RAW_SIZE;
        out->crc32 = CIV_DEFAULT_TPL_CRC32;
        memcpy(out->sha256, CIV_DEFAULT_TPL_SHA256, 32);
    } else {
        out->raw_size = CIV_DEFAULT_APPLY_RAW_SIZE;
        out->crc32 = CIV_DEFAULT_APPLY_CRC32;
        memcpy(out->sha256, CIV_DEFAULT_APPLY_SHA256, 32);
    }
    out->valid = true;
}

const char *civ_verify_err_name(civ_verify_err_t err) {
    switch (err) {
        case CIV_VERIFY_OK: return "ok";
        case CIV_VERIFY_MISSING: return "missing";
        case CIV_VERIFY_BAD_HEADER: return "bad_header";
        case CIV_VERIFY_DECOMPRESS_ERR: return "decompress_err";
        case CIV_VERIFY_CRC_MISMATCH: return "crc_mismatch";
        case CIV_VERIFY_SIZE_RANGE: return "size_range";
        case CIV_VERIFY_BAD_MAGIC: return "bad_magic";
        case CIV_VERIFY_BAD_ASCII: return "bad_ascii";
        case CIV_VERIFY_MISSING_MARKER: return "missing_marker";
        case CIV_VERIFY_SHA_MISMATCH: return "sha_mismatch";
        case CIV_VERIFY_IO_ERR: return "io_err";
        default: return "unknown";
    }
}

#if CIV_USE_ROM_MINIZ
struct civ_blob_inflater {
    tinfl_decompressor decomp;
    uint8_t in_buf[2048];
};

civ_blob_inflater_t *civ_blob_inflater_create(void) {
    /* Allocated once per streaming/verify session (~13 KiB) instead of per block. */
    return (civ_blob_inflater_t *)calloc(1, sizeof(civ_blob_inflater_t));
}

void civ_blob_inflater_destroy(civ_blob_inflater_t *inf) {
    free(inf);
}

static bool read_exact_fd(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, p + got, n - got);
        if (r <= 0) return false;
        got += (size_t)r;
    }
    return true;
}

static bool inflate_raw_block_with(const uint8_t *src, size_t src_len,
                                   uint8_t *dst, size_t dst_expected,
                                   civ_blob_inflater_t *inf) {
    bool owned = false;
    if (!inf) {
        inf = civ_blob_inflater_create();
        if (!inf) return false;
        owned = true;
    }
    tinfl_init(&inf->decomp);
    size_t in_len = src_len;
    size_t out_len = dst_expected;
    tinfl_status st = tinfl_decompress(
        &inf->decomp, src, &in_len, dst, dst, &out_len,
        TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    if (owned) civ_blob_inflater_destroy(inf);
    return st == TINFL_STATUS_DONE && out_len == dst_expected;
}

static bool inflate_raw_file_miniz_fd(int fd, size_t src_remaining,
                                      uint8_t *dst, size_t dst_expected,
                                      civ_blob_inflater_t *inf) {
    bool owned = false;
    if (!inf) {
        inf = civ_blob_inflater_create();
        if (!inf) return false;
        owned = true;
    }
    tinfl_init(&inf->decomp);
    size_t in_avail = 0;
    size_t out_pos = 0;
    bool need_more = true;
    bool ok = false;

    for (;;) {
        size_t read_now = 0;
        if ((in_avail == 0 || need_more) && in_avail < sizeof(inf->in_buf) && src_remaining > 0) {
            size_t want = sizeof(inf->in_buf) - in_avail;
            if (want > src_remaining) want = src_remaining;
            if (!read_exact_fd(fd, inf->in_buf + in_avail, want)) break;
            read_now = want;
            in_avail += want;
            src_remaining -= want;
        }

        size_t in_bytes = in_avail;
        size_t out_bytes = dst_expected - out_pos;
        uint32_t flags = TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF |
                         (src_remaining > 0 ? TINFL_FLAG_HAS_MORE_INPUT : 0u);
        tinfl_status st = tinfl_decompress(
            &inf->decomp, inf->in_buf, &in_bytes, dst, dst + out_pos, &out_bytes, flags);

        if (in_bytes > in_avail || out_bytes > dst_expected - out_pos) break;
        in_avail -= in_bytes;
        out_pos += out_bytes;
        if (in_avail > 0 && in_bytes > 0) {
            memmove(inf->in_buf, inf->in_buf + in_bytes, in_avail);
        }

        if (st == TINFL_STATUS_DONE) {
            ok = (out_pos == dst_expected);
            break;
        }
        if (st < TINFL_STATUS_DONE) break;
        need_more = (st == TINFL_STATUS_NEEDS_MORE_INPUT);
        if (need_more && src_remaining == 0) break;
        if (st == TINFL_STATUS_HAS_MORE_OUTPUT && out_pos >= dst_expected) break;
        if (in_bytes == 0 && out_bytes == 0 && read_now == 0) break;
    }

    if (owned) civ_blob_inflater_destroy(inf);
    return ok;
}
#else
struct civ_blob_inflater {
    int unused;
};

civ_blob_inflater_t *civ_blob_inflater_create(void) {
    return NULL;
}

void civ_blob_inflater_destroy(civ_blob_inflater_t *inf) {
    (void)inf;
}

static bool inflate_raw_block_with(const uint8_t *src, size_t src_len,
                                   uint8_t *dst, size_t dst_expected,
                                   civ_blob_inflater_t *inf) {
    (void)inf;
#if !defined(ESP_PLATFORM)
    z_stream strm;
    memset(&strm, 0, sizeof(strm));
    if (inflateInit2(&strm, -15) != Z_OK) return false;
    strm.next_in = (Bytef *)src;
    strm.avail_in = (uInt)src_len;
    strm.next_out = (Bytef *)dst;
    strm.avail_out = (uInt)dst_expected;
    int rc = inflate(&strm, Z_FINISH);
    size_t out_len = strm.total_out;
    inflateEnd(&strm);
    return rc == Z_STREAM_END && out_len == dst_expected;
#else
    (void)src; (void)src_len; (void)dst; (void)dst_expected;
    return false;
#endif
}
#endif

void civ_blob_reader_set_inflater(civ_blob_reader_t *r, civ_blob_inflater_t *inf) {
    if (r) r->inflater = inf;
}

static bool parse_civb_header(const uint8_t hdr[CIVB_HEADER_SIZE],
                              size_t total_size,
                              civ_blob_info_t *out) {
    if (memcmp(hdr, "CIVB", 4) != 0) return false;
    uint16_t ver = get_u16le(hdr + 4);
    uint16_t rsv = get_u16le(hdr + 6);
    if (ver != CIVB_VERSION || rsv != 0) return false;

    uint32_t raw_size = get_u32le(hdr + 8);
    uint32_t block_raw = get_u32le(hdr + 12);
    uint32_t block_cnt = get_u32le(hdr + 16);
    uint32_t raw_crc = get_u32le(hdr + 20);

    if (raw_size == 0 || block_raw == 0 || (block_raw % 3u) != 0u) return false;
    if (block_raw > CIV_BLOB_CACHE_BYTES) return false;
    uint32_t exp_blocks = (raw_size + block_raw - 1u) / block_raw;
    if (block_cnt != exp_blocks) return false;
    size_t index_end = CIVB_HEADER_SIZE + (size_t)block_cnt * CIVB_ENTRY_SIZE;
    if (total_size < index_end) return false;

    memset(out, 0, sizeof(*out));
    out->raw_size = raw_size;
    out->b64_size = (uint32_t)civ_b64_encoded_len(raw_size);
    out->chunk_count = (out->b64_size + CIV_BLOB_UDP_CHUNK - 1u) / CIV_BLOB_UDP_CHUNK;
    out->raw_crc32 = raw_crc;
    out->block_raw_size = block_raw;
    out->block_count = block_cnt;
    out->valid = true;
    return true;
}

bool civ_blob_inspect_civb(const uint8_t *data, size_t size, civ_blob_info_t *out) {
    if (!data || !out || size < CIVB_HEADER_SIZE) return false;
    if (!parse_civb_header(data, size, out)) return false;

    size_t index_end = CIVB_HEADER_SIZE + (size_t)out->block_count * CIVB_ENTRY_SIZE;
    for (uint32_t i = 0; i < out->block_count; i++) {
        const uint8_t *e = data + CIVB_HEADER_SIZE + (size_t)i * CIVB_ENTRY_SIZE;
        uint32_t off = get_u32le(e);
        uint32_t ssz = get_u32le(e + 4);
        uint32_t flg = get_u32le(e + 8);
        if (off < index_end || (size_t)off + (size_t)ssz > size) return false;
        if (flg != 0u && flg != CIVB_FLAG_DEFLATE_RAW) return false;
    }
    out->source = CIV_BLOB_SRC_BUILTIN;
    return true;
}

bool civ_blob_validate_file(const char *path, civ_blob_info_t *out) {
    if (!path || !path[0] || !out) return false;
    memset(out, 0, sizeof(*out));
    FILE *f = fopen(path, "rb");
    if (!f) return false;

    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    long flen = ftell(f);
    if (flen <= 0 || (size_t)flen > CIV_BLOB_MAX_CUSTOM_BYTES) {
        fclose(f);
        return false;
    }
    fseek(f, 0, SEEK_SET);

    uint8_t hdr[CIVB_HEADER_SIZE];
    if ((size_t)flen >= CIVB_HEADER_SIZE && fread(hdr, 1, CIVB_HEADER_SIZE, f) == CIVB_HEADER_SIZE &&
        memcmp(hdr, "CIVB", 4) == 0) {
        if (!parse_civb_header(hdr, (size_t)flen, out)) {
            fclose(f);
            return false;
        }
        size_t index_end = CIVB_HEADER_SIZE + (size_t)out->block_count * CIVB_ENTRY_SIZE;
        for (uint32_t i = 0; i < out->block_count; i++) {
            uint8_t e[CIVB_ENTRY_SIZE];
            if (fread(e, 1, sizeof(e), f) != sizeof(e)) { fclose(f); return false; }
            uint32_t off = get_u32le(e);
            uint32_t ssz = get_u32le(e + 4);
            uint32_t flg = get_u32le(e + 8);
            if (off < index_end || (size_t)off + (size_t)ssz > (size_t)flen ||
                (flg != 0u && flg != CIVB_FLAG_DEFLATE_RAW)) {
                fclose(f);
                return false;
            }
        }
        fclose(f);
        out->source = CIV_BLOB_SRC_CUSTOM_CIVB;
        return true;
    }

    fclose(f);
    out->source = CIV_BLOB_SRC_CUSTOM_RAW;
    out->raw_size = (uint32_t)flen;
    out->b64_size = (uint32_t)civ_b64_encoded_len(out->raw_size);
    out->chunk_count = (out->b64_size + CIV_BLOB_UDP_CHUNK - 1u) / CIV_BLOB_UDP_CHUNK;
    out->raw_crc32 = 0;
    out->block_raw_size = 0;
    out->block_count = 0;
    out->valid = true;
    return true;
}

bool civ_blob_open(civ_blob_reader_t *r,
                   civ_blob_kind_t kind,
                   const uint8_t *builtin_civb, size_t builtin_size,
                   const char *file_path,
                   uint8_t *cache_buf, size_t cache_cap) {
    if (!r) return false;
    memset(r, 0, sizeof(*r));
    r->kind = kind;
    r->cached_block = UINT32_MAX;
    r->cache = cache_buf;
    r->cache_cap = cache_cap;

    civ_blob_info_t info;
    if (file_path && file_path[0] && civ_blob_validate_file(file_path, &info)) {
        if (info.source == CIV_BLOB_SRC_CUSTOM_CIVB &&
            (!cache_buf || cache_cap < info.block_raw_size)) {
            return false;
        }
        r->source = info.source;
        r->raw_size = info.raw_size;
        r->b64_size = info.b64_size;
        r->chunk_count = info.chunk_count;
        r->raw_crc32 = info.raw_crc32;
        r->block_raw_size = info.block_raw_size;
        r->block_count = info.block_count;
        snprintf(r->file_path, sizeof(r->file_path), "%s", file_path);
        r->valid = true;
        return true;
    }

    if (builtin_civb && builtin_size > 0 && civ_blob_inspect_civb(builtin_civb, builtin_size, &info)) {
        if (!cache_buf || cache_cap < info.block_raw_size) return false;
        r->source = CIV_BLOB_SRC_BUILTIN;
        r->raw_size = info.raw_size;
        r->b64_size = info.b64_size;
        r->chunk_count = info.chunk_count;
        r->raw_crc32 = info.raw_crc32;
        r->block_raw_size = info.block_raw_size;
        r->block_count = info.block_count;
        r->mem_data = builtin_civb;
        r->mem_size = builtin_size;
        r->valid = true;
        return true;
    }

    return false;
}

static bool load_civb_block_mem(civ_blob_reader_t *r, uint32_t block_idx) {
    if (r->cached_block == block_idx) return true;
    if (block_idx >= r->block_count || !r->mem_data || !r->cache) return false;

    const uint8_t *e = r->mem_data + CIVB_HEADER_SIZE + (size_t)block_idx * CIVB_ENTRY_SIZE;
    uint32_t off = get_u32le(e);
    uint32_t ssz = get_u32le(e + 4);
    uint32_t flg = get_u32le(e + 8);
    if ((size_t)off + (size_t)ssz > r->mem_size) return false;

    uint32_t raw_start = block_idx * r->block_raw_size;
    uint32_t expected = r->raw_size - raw_start;
    if (expected > r->block_raw_size) expected = r->block_raw_size;
    if (expected > r->cache_cap) return false;

    if (flg == 0u) {
        if (ssz != expected) return false;
        memcpy(r->cache, r->mem_data + off, expected);
    } else if (flg == CIVB_FLAG_DEFLATE_RAW) {
        if (!inflate_raw_block_with(r->mem_data + off, ssz, r->cache, expected, r->inflater)) {
            return false;
        }
    } else {
        return false;
    }
    r->cached_block = block_idx;
    r->cached_raw_len = expected;
    return true;
}

static bool load_civb_block_file(civ_blob_reader_t *r, uint32_t block_idx) {
    if (r->cached_block == block_idx) return true;
    if (block_idx >= r->block_count || !r->file_path[0] || !r->cache) return false;

#if CIV_USE_ROM_MINIZ
    /* Use POSIX fd directly: avoids newlib's 1 KiB stdio buffer and _IONBF 1-byte refill loop. */
    int fd = open(r->file_path, O_RDONLY);
    if (fd < 0) return false;
    off_t idx_off = (off_t)(CIVB_HEADER_SIZE + (size_t)block_idx * CIVB_ENTRY_SIZE);
    if (lseek(fd, idx_off, SEEK_SET) != idx_off) {
        close(fd); return false;
    }
    uint8_t e[CIVB_ENTRY_SIZE];
    if (!read_exact_fd(fd, e, sizeof(e))) { close(fd); return false; }
    uint32_t off = get_u32le(e);
    uint32_t ssz = get_u32le(e + 4);
    uint32_t flg = get_u32le(e + 8);

    uint32_t raw_start = block_idx * r->block_raw_size;
    uint32_t expected = r->raw_size - raw_start;
    if (expected > r->block_raw_size) expected = r->block_raw_size;
    if (expected > r->cache_cap) { close(fd); return false; }

    if (lseek(fd, (off_t)off, SEEK_SET) != (off_t)off) { close(fd); return false; }
    bool ok = false;
    if (flg == 0u) {
        ok = (ssz == expected) && read_exact_fd(fd, r->cache, expected);
    } else if (flg == CIVB_FLAG_DEFLATE_RAW) {
        ok = (ssz > 0) && inflate_raw_file_miniz_fd(fd, ssz, r->cache, expected, r->inflater);
    }
    close(fd);
    if (!ok) return false;
    r->cached_block = block_idx;
    r->cached_raw_len = expected;
    return true;
#else
    FILE *f = fopen(r->file_path, "rb");
    if (!f) return false;
    if (fseek(f, (long)(CIVB_HEADER_SIZE + (size_t)block_idx * CIVB_ENTRY_SIZE), SEEK_SET) != 0) {
        fclose(f); return false;
    }
    uint8_t e[CIVB_ENTRY_SIZE];
    if (fread(e, 1, sizeof(e), f) != sizeof(e)) { fclose(f); return false; }
    uint32_t off = get_u32le(e);
    uint32_t ssz = get_u32le(e + 4);
    uint32_t flg = get_u32le(e + 8);

    uint32_t raw_start = block_idx * r->block_raw_size;
    uint32_t expected = r->raw_size - raw_start;
    if (expected > r->block_raw_size) expected = r->block_raw_size;
    if (expected > r->cache_cap) { fclose(f); return false; }

    if (fseek(f, (long)off, SEEK_SET) != 0) { fclose(f); return false; }
    if (flg == 0u) {
        if (ssz != expected || fread(r->cache, 1, expected, f) != expected) {
            fclose(f); return false;
        }
    } else if (flg == CIVB_FLAG_DEFLATE_RAW) {
        if (ssz > r->cache_cap) { fclose(f); return false; }
        uint8_t *comp = (uint8_t *)malloc(ssz);
        if (!comp) { fclose(f); return false; }
        bool ok = (fread(comp, 1, ssz, f) == ssz) &&
                  inflate_raw_block_with(comp, ssz, r->cache, expected, r->inflater);
        free(comp);
        fclose(f);
        if (!ok) return false;
        r->cached_block = block_idx;
        r->cached_raw_len = expected;
        return true;
    } else {
        fclose(f);
        return false;
    }
    fclose(f);
    r->cached_block = block_idx;
    r->cached_raw_len = expected;
    return true;
#endif
}

static bool read_raw_slice(civ_blob_reader_t *r, uint32_t raw_off,
                           uint8_t *out, size_t len) {
    if (raw_off + len > r->raw_size) return false;

    if (r->source == CIV_BLOB_SRC_CUSTOM_RAW) {
        FILE *f = fopen(r->file_path, "rb");
        if (!f) return false;
        bool ok = (fseek(f, (long)raw_off, SEEK_SET) == 0) &&
                  (fread(out, 1, len, f) == len);
        fclose(f);
        return ok;
    }

    size_t done = 0;
    while (done < len) {
        uint32_t pos = raw_off + (uint32_t)done;
        uint32_t bidx = pos / r->block_raw_size;
        uint32_t boff = pos % r->block_raw_size;
        bool ok = (r->source == CIV_BLOB_SRC_BUILTIN)
                      ? load_civb_block_mem(r, bidx)
                      : load_civb_block_file(r, bidx);
        if (!ok) return false;
        size_t avail = r->cached_raw_len - boff;
        size_t take = len - done;
        if (take > avail) take = avail;
        memcpy(out + done, r->cache + boff, take);
        done += take;
    }
    return true;
}

bool civ_blob_read_b64_chunk(civ_blob_reader_t *r,
                             uint32_t chunk_idx,
                             char *out_buf, size_t out_cap,
                             size_t *out_len) {
    if (!r || !r->valid || !out_buf || !out_len || chunk_idx >= r->chunk_count) return false;
    uint32_t raw_off = chunk_idx * CIV_BLOB_RAW_CHUNK;
    if (raw_off >= r->raw_size) return false;
    size_t raw_take = r->raw_size - raw_off;
    if (raw_take > CIV_BLOB_RAW_CHUNK) raw_take = CIV_BLOB_RAW_CHUNK;

    size_t need_b64 = civ_b64_encoded_len(raw_take);
    if (out_cap < need_b64) return false;

    uint8_t raw_tmp[CIV_BLOB_RAW_CHUNK];
    if (!read_raw_slice(r, raw_off, raw_tmp, raw_take)) return false;

    size_t encoded = civ_base64_encode(raw_tmp, raw_take, out_buf, out_cap);
    if (encoded != need_b64) return false;
    for (size_t i = 0; i < encoded; i++) {
        if (!is_b64_char((unsigned char)out_buf[i])) return false;
    }
    *out_len = encoded;
    return true;
}

void civ_blob_inspect(civ_blob_kind_t kind,
                      const uint8_t *builtin_civb, size_t builtin_size,
                      const char *file_path,
                      civ_blob_info_t *out) {
    (void)kind;
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (file_path && file_path[0] && civ_blob_validate_file(file_path, out)) {
        return;
    }
    if (builtin_civb && builtin_size > 0 && civ_blob_inspect_civb(builtin_civb, builtin_size, out)) {
        out->source = CIV_BLOB_SRC_BUILTIN;
        return;
    }
    memset(out, 0, sizeof(*out));
    out->source = CIV_BLOB_SRC_MISSING;
}

const char *civ_blob_source_name(civ_blob_source_t src) {
    switch (src) {
        case CIV_BLOB_SRC_BUILTIN: return "builtin";
        case CIV_BLOB_SRC_CUSTOM_RAW: return "custom_raw";
        case CIV_BLOB_SRC_CUSTOM_CIVB: return "custom_civb";
        default: return "missing";
    }
}

static bool contains_bytes(const uint8_t *hay, size_t hlen, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0 || hlen < nlen) return false;
    for (size_t i = 0; i + nlen <= hlen; i++) {
        if (hay[i] == (uint8_t)needle[0] && memcmp(hay + i, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

static void fail_verify(civ_verify_result_t *out, civ_verify_err_t err, const char *detail) {
    out->err = err;
    snprintf(out->detail, sizeof(out->detail), "%s", detail ? detail : civ_verify_err_name(err));
}

bool civ_blob_verify_full(civ_blob_kind_t kind,
                          const uint8_t *builtin_civb, size_t builtin_size,
                          const char *file_path,
                          uint8_t *cache_buf, size_t cache_cap,
                          const civ_digest_t *expected,
                          civ_verify_result_t *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));

    civ_blob_reader_t r;
    if (!civ_blob_open(&r, kind, builtin_civb, builtin_size, file_path, cache_buf, cache_cap)) {
        /* Distinguish missing file vs malformed CIVB header if path exists */
        if (file_path && file_path[0]) {
            FILE *probe = fopen(file_path, "rb");
            if (probe) {
                fclose(probe);
                fail_verify(out, CIV_VERIFY_BAD_HEADER, "invalid file or CIVB header");
                return false;
            }
        }
        fail_verify(out, CIV_VERIFY_MISSING, "asset file missing");
        return false;
    }
    out->source = r.source;
    out->raw_size = r.raw_size;

    if (kind == CIV_BLOB_KIND_TPL) {
        if (r.raw_size < CIV_TPL_MIN_RAW_SIZE || r.raw_size > CIV_TPL_MAX_RAW_SIZE) {
            fail_verify(out, CIV_VERIFY_SIZE_RANGE, "template size out of range");
            return false;
        }
    } else {
        if (r.raw_size < CIV_APPLY_MIN_RAW_SIZE || r.raw_size > CIV_APPLY_MAX_RAW_SIZE) {
            fail_verify(out, CIV_VERIFY_SIZE_RANGE, "bootstrap size out of range");
            return false;
        }
    }

    mbedtls_sha256_context sctx;
    mbedtls_sha256_init(&sctx);
    if (mbedtls_sha256_starts(&sctx, 0) != 0) {
        mbedtls_sha256_free(&sctx);
        fail_verify(out, CIV_VERIFY_IO_ERR, "sha256 init failed");
        return false;
    }

    uint32_t crc = 0xFFFFFFFFu;
    uint8_t head[8] = {0};
    size_t head_got = 0;
    uint8_t tail[32] = {0};
    size_t tail_len = 0;
    bool found_m1 = false;
    bool found_m2 = false;
    bool ascii_ok = true;
    uint32_t total_seen = 0;

    if (r.source == CIV_BLOB_SRC_CUSTOM_RAW) {
        FILE *f = fopen(r.file_path, "rb");
        if (!f) {
            mbedtls_sha256_free(&sctx);
            fail_verify(out, CIV_VERIFY_IO_ERR, "open raw file failed");
            return false;
        }
        uint8_t buf[512];
        while (total_seen < r.raw_size) {
            size_t want = r.raw_size - total_seen;
            if (want > sizeof(buf)) want = sizeof(buf);
            size_t n = fread(buf, 1, want, f);
            if (n != want) {
                fclose(f);
                mbedtls_sha256_free(&sctx);
                fail_verify(out, CIV_VERIFY_IO_ERR, "short read on raw file");
                return false;
            }
            crc = crc32_update(crc, buf, n);
            mbedtls_sha256_update(&sctx, buf, n);
            if (head_got < sizeof(head)) {
                size_t copy = sizeof(head) - head_got;
                if (copy > n) copy = n;
                memcpy(head + head_got, buf, copy);
                head_got += copy;
            }
            if (kind == CIV_BLOB_KIND_APPLY) {
                for (size_t i = 0; i < n; i++) {
                    if (buf[i] == 0 || buf[i] > 0x7fu) {
                        ascii_ok = false;
                        break;
                    }
                }
                if (!ascii_ok) {
                    fclose(f);
                    mbedtls_sha256_free(&sctx);
                    fail_verify(out, CIV_VERIFY_BAD_ASCII, "bootstrap contains non-ASCII or NUL");
                    return false;
                }
                uint8_t win[32 + sizeof(buf)];
                if (tail_len > 0) memcpy(win, tail, tail_len);
                memcpy(win + tail_len, buf, n);
                size_t wlen = tail_len + n;
                if (!found_m1 && contains_bytes(win, wlen, kApplyMarker1)) found_m1 = true;
                if (!found_m2 && contains_bytes(win, wlen, kApplyMarker2)) found_m2 = true;
                tail_len = wlen < sizeof(tail) ? wlen : sizeof(tail);
                memcpy(tail, win + wlen - tail_len, tail_len);
            }
            total_seen += (uint32_t)n;
#ifdef ESP_PLATFORM
            if ((total_seen & 0x3fffu) == 0u) vTaskDelay(1);
#endif
        }
        fclose(f);
    } else {
        civ_blob_inflater_t *inf = civ_blob_inflater_create();
#if CIV_USE_ROM_MINIZ
        if (!inf) {
            mbedtls_sha256_free(&sctx);
            fail_verify(out, CIV_VERIFY_IO_ERR, "inflater alloc failed");
            return false;
        }
#endif
        civ_blob_reader_set_inflater(&r, inf);
        for (uint32_t b = 0; b < r.block_count; b++) {
            bool ok = (r.source == CIV_BLOB_SRC_BUILTIN)
                          ? load_civb_block_mem(&r, b)
                          : load_civb_block_file(&r, b);
            if (!ok) {
                civ_blob_inflater_destroy(inf);
                mbedtls_sha256_free(&sctx);
                fail_verify(out, CIV_VERIFY_DECOMPRESS_ERR, "block decompress failed");
                return false;
            }
            const uint8_t *buf = r.cache;
            size_t n = r.cached_raw_len;
            crc = crc32_update(crc, buf, n);
            mbedtls_sha256_update(&sctx, buf, n);
            if (head_got < sizeof(head)) {
                size_t copy = sizeof(head) - head_got;
                if (copy > n) copy = n;
                memcpy(head + head_got, buf, copy);
                head_got += copy;
            }
            if (kind == CIV_BLOB_KIND_APPLY) {
                for (size_t i = 0; i < n; i++) {
                    if (buf[i] == 0 || buf[i] > 0x7fu) {
                        ascii_ok = false;
                        break;
                    }
                }
                if (!ascii_ok) {
                    civ_blob_inflater_destroy(inf);
                    mbedtls_sha256_free(&sctx);
                    fail_verify(out, CIV_VERIFY_BAD_ASCII, "bootstrap contains non-ASCII or NUL");
                    return false;
                }
                if (!found_m1 && contains_bytes(buf, n, kApplyMarker1)) found_m1 = true;
                if (!found_m2 && contains_bytes(buf, n, kApplyMarker2)) found_m2 = true;
                if (tail_len > 0 && (!found_m1 || !found_m2)) {
                    uint8_t bridge[64];
                    size_t take = n < 32 ? n : 32;
                    memcpy(bridge, tail, tail_len);
                    memcpy(bridge + tail_len, buf, take);
                    if (!found_m1 && contains_bytes(bridge, tail_len + take, kApplyMarker1)) found_m1 = true;
                    if (!found_m2 && contains_bytes(bridge, tail_len + take, kApplyMarker2)) found_m2 = true;
                }
                tail_len = n < sizeof(tail) ? n : sizeof(tail);
                memcpy(tail, buf + n - tail_len, tail_len);
            }
            total_seen += (uint32_t)n;
#ifdef ESP_PLATFORM
            if ((b & 3u) == 3u) vTaskDelay(1);
#endif
        }
        civ_blob_inflater_destroy(inf);
    }

    uint32_t final_crc = ~crc;
    uint8_t sha[32];
    int fin_rc = mbedtls_sha256_finish(&sctx, sha);
    mbedtls_sha256_free(&sctx);
    if (fin_rc != 0) {
        fail_verify(out, CIV_VERIFY_IO_ERR, "sha256 finish failed");
        return false;
    }

    out->crc32 = final_crc;
    memcpy(out->sha256, sha, 32);

    if (total_seen != r.raw_size) {
        fail_verify(out, CIV_VERIFY_SIZE_RANGE, "decoded byte count mismatch");
        return false;
    }
    if ((r.source == CIV_BLOB_SRC_BUILTIN || r.source == CIV_BLOB_SRC_CUSTOM_CIVB) &&
        final_crc != r.raw_crc32) {
        fail_verify(out, CIV_VERIFY_CRC_MISMATCH, "CIVB CRC32 mismatch");
        return false;
    }
    if (kind == CIV_BLOB_KIND_TPL) {
        if (head_got < sizeof(kTplMagic) || memcmp(head, kTplMagic, sizeof(kTplMagic)) != 0) {
            fail_verify(out, CIV_VERIFY_BAD_MAGIC, "missing CIV7 save magic");
            return false;
        }
    } else {
        if (!found_m1 || !found_m2) {
            fail_verify(out, CIV_VERIFY_MISSING_MARKER, "missing persist installer marker");
            return false;
        }
    }
    if (expected && expected->valid) {
        if (r.raw_size != expected->raw_size || memcmp(sha, expected->sha256, 32) != 0) {
            fail_verify(out, CIV_VERIFY_SHA_MISMATCH, "SHA-256 mismatch vs expected digest");
            return false;
        }
    }

    out->err = CIV_VERIFY_OK;
    snprintf(out->detail, sizeof(out->detail), "ok");
    return true;
}

void civ_digest_pack(const civ_digest_t *d, uint8_t out[CIV_DIGEST_BLOB_SIZE]) {
    memset(out, 0, CIV_DIGEST_BLOB_SIZE);
    memcpy(out, "CIVD", 4);
    put_u16le(out + 4, 1);
    put_u16le(out + 6, 0);
    put_u32le(out + 8, d->raw_size);
    put_u32le(out + 12, d->crc32);
    memcpy(out + 16, d->sha256, 32);
    uint32_t mcrc = civ_crc32_ieee(out, 48);
    put_u32le(out + 48, mcrc);
}

bool civ_digest_unpack(const uint8_t in[CIV_DIGEST_BLOB_SIZE], civ_digest_t *out) {
    if (!in || !out) return false;
    if (memcmp(in, "CIVD", 4) != 0 || get_u16le(in + 4) != 1 || get_u16le(in + 6) != 0) {
        return false;
    }
    uint32_t stored = get_u32le(in + 48);
    if (stored != civ_crc32_ieee(in, 48)) return false;
    memset(out, 0, sizeof(*out));
    out->raw_size = get_u32le(in + 8);
    out->crc32 = get_u32le(in + 12);
    memcpy(out->sha256, in + 16, 32);
    out->valid = (out->raw_size > 0);
    return out->valid;
}

#ifdef ESP_PLATFORM
static const char *digest_nvs_key(civ_blob_kind_t kind) {
    return (kind == CIV_BLOB_KIND_TPL) ? "tpl_dig" : "app_dig";
}

bool civ_digest_load_nvs(civ_blob_kind_t kind, civ_digest_t *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    nvs_handle_t h = 0;
    if (nvs_open(CIV_META_NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    uint8_t blob[CIV_DIGEST_BLOB_SIZE];
    size_t sz = sizeof(blob);
    esp_err_t err = nvs_get_blob(h, digest_nvs_key(kind), blob, &sz);
    nvs_close(h);
    if (err != ESP_OK || sz != sizeof(blob)) return false;
    bool ok = civ_digest_unpack(blob, out);
    if (!ok) ESP_LOGW(TAG, "stored %s digest failed CRC", digest_nvs_key(kind));
    return ok;
}

bool civ_digest_save_nvs(civ_blob_kind_t kind, const civ_digest_t *d) {
    if (!d || !d->valid) return false;
    uint8_t blob[CIV_DIGEST_BLOB_SIZE];
    civ_digest_pack(d, blob);
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(CIV_META_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return false;
    err = nvs_set_blob(h, digest_nvs_key(kind), blob, sizeof(blob));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK;
}

bool civ_digest_clear_nvs(civ_blob_kind_t kind) {
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(CIV_META_NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) return true;
    if (err != ESP_OK) return false;
    err = nvs_erase_key(h, digest_nvs_key(kind));
    if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK;
}
#endif
