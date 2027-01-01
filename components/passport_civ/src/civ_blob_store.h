#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CIV_BLOB_UDP_CHUNK 1400
#define CIV_BLOB_RAW_CHUNK 1050          /* 1050 / 3 * 4 == 1400 exact base64 chars */
#define CIV_BLOB_CACHE_BYTES 25200       /* 24 * 1050 bytes; fits audio_workspace::kAuxBytes */
#define CIV_BLOB_MAX_CUSTOM_BYTES (1800u * 1024u)

#define CIV_BLOB_TPL_PATH "/storage/civ_tpl.bin"
#define CIV_BLOB_APPLY_PATH "/storage/civ_apply.bin"

#define CIV_META_NVS_NS "civ_meta"
#define CIV_DIGEST_BLOB_SIZE 52

/* Semantic size bounds guarding against wrong/truncated uploads */
#define CIV_TPL_MIN_RAW_SIZE (64u * 1024u)
#define CIV_TPL_MAX_RAW_SIZE (1600u * 1024u)
#define CIV_APPLY_MIN_RAW_SIZE (4u * 1024u)
#define CIV_APPLY_MAX_RAW_SIZE (384u * 1024u)

typedef enum {
    CIV_BLOB_KIND_TPL = 0,
    CIV_BLOB_KIND_APPLY = 1,
} civ_blob_kind_t;

typedef enum {
    CIV_BLOB_SRC_MISSING = 0,
    CIV_BLOB_SRC_BUILTIN = 1,
    CIV_BLOB_SRC_CUSTOM_RAW = 2,
    CIV_BLOB_SRC_CUSTOM_CIVB = 3,
} civ_blob_source_t;

typedef enum {
    CIV_VERIFY_OK = 0,
    CIV_VERIFY_MISSING = 1,
    CIV_VERIFY_BAD_HEADER = 2,
    CIV_VERIFY_DECOMPRESS_ERR = 3,
    CIV_VERIFY_CRC_MISMATCH = 4,
    CIV_VERIFY_SIZE_RANGE = 5,
    CIV_VERIFY_BAD_MAGIC = 6,
    CIV_VERIFY_BAD_ASCII = 7,
    CIV_VERIFY_MISSING_MARKER = 8,
    CIV_VERIFY_SHA_MISMATCH = 9,
    CIV_VERIFY_IO_ERR = 10,
} civ_verify_err_t;

typedef struct {
    uint32_t raw_size;
    uint32_t crc32;
    uint8_t sha256[32];
    bool valid;
} civ_digest_t;

typedef struct {
    civ_verify_err_t err;
    civ_blob_source_t source;
    uint32_t raw_size;
    uint32_t crc32;
    uint8_t sha256[32];
    char detail[64];
} civ_verify_result_t;

typedef struct {
    civ_blob_source_t source;
    uint32_t raw_size;
    uint32_t b64_size;
    uint32_t chunk_count;
    uint32_t raw_crc32;
    uint32_t block_raw_size;
    uint32_t block_count;
    bool valid;
} civ_blob_info_t;

typedef struct civ_blob_inflater civ_blob_inflater_t;

typedef struct {
    civ_blob_kind_t kind;
    civ_blob_source_t source;
    uint32_t raw_size;
    uint32_t b64_size;
    uint32_t chunk_count;
    uint32_t raw_crc32;
    uint32_t block_raw_size;
    uint32_t block_count;
    const uint8_t *mem_data;
    size_t mem_size;
    char file_path[64];
    uint8_t *cache;
    size_t cache_cap;
    civ_blob_inflater_t *inflater;
    uint32_t cached_block;   /* UINT32_MAX when empty */
    uint32_t cached_raw_len;
    bool valid;
} civ_blob_reader_t;

civ_blob_inflater_t *civ_blob_inflater_create(void);
void civ_blob_inflater_destroy(civ_blob_inflater_t *inf);
void civ_blob_reader_set_inflater(civ_blob_reader_t *r, civ_blob_inflater_t *inf);

size_t civ_b64_encoded_len(size_t raw_len);
size_t civ_base64_encode(const uint8_t *in, size_t len, char *out, size_t out_cap);

void civ_sha256_to_hex(const uint8_t sha[32], char out[65]);
bool civ_hex_to_sha256(const char *hex, uint8_t out[32]);

const char *civ_verify_err_name(civ_verify_err_t err);
const char *civ_blob_source_name(civ_blob_source_t src);

/* Populate `out` with the compiled-in official manifest digest for `kind`. */
void civ_blob_default_digest(civ_blob_kind_t kind, civ_digest_t *out);

/* Inspect a CIVB container in memory. */
bool civ_blob_inspect_civb(const uint8_t *data, size_t size, civ_blob_info_t *out);

/* Open a reader using custom/staged file (if present & valid) else built-in CIVB.
 * `cache_buf` must be at least CIV_BLOB_CACHE_BYTES (25200 bytes) for CIVB decompression.
 * `builtin_civb` may be NULL when CIV_HAS_EMBEDDED_ASSETS == 0. */
bool civ_blob_open(civ_blob_reader_t *r,
                   civ_blob_kind_t kind,
                   const uint8_t *builtin_civb, size_t builtin_size,
                   const char *file_path,
                   uint8_t *cache_buf, size_t cache_cap);

/* Read a single base64 chunk (1400 bytes except possibly last chunk).
 * Matches full base64.b64encode(raw) sliced at CIV_BLOB_UDP_CHUNK offsets.
 * Self-checks every output byte is valid base64. */
bool civ_blob_read_b64_chunk(civ_blob_reader_t *r,
                             uint32_t chunk_idx,
                             char *out_buf, size_t out_cap,
                             size_t *out_len);

/* Inspect source without retaining a reader cache buffer. */
void civ_blob_inspect(civ_blob_kind_t kind,
                      const uint8_t *builtin_civb, size_t builtin_size,
                      const char *file_path,
                      civ_blob_info_t *out);

/* Validate an uploaded custom blob file header/bounds (fast structural check). */
bool civ_blob_validate_file(const char *path, civ_blob_info_t *out);

/* Full streaming integrity verification:
 *   - Decompresses 100% of blocks (for CIVB) or reads 100% of bytes (for raw)
 *   - Computes streaming IEEE CRC32 and SHA-256 over the full decoded stream
 *   - Checks CIVB raw_crc32 header match
 *   - Checks semantic guards:
 *       TPL:   64 KiB..1600 KiB and leading magic "CIV7\x01\x00\x00\x00"
 *       APPLY: 4 KiB..384 KiB, strict non-NUL ASCII, contains both
 *              "__cfsPersistInstaller" and "__cfsCreateInstaller"
 *   - If `expected && expected->valid`, enforces exact raw_size & SHA-256 match
 */
bool civ_blob_verify_full(civ_blob_kind_t kind,
                          const uint8_t *builtin_civb, size_t builtin_size,
                          const char *file_path,
                          uint8_t *cache_buf, size_t cache_cap,
                          const civ_digest_t *expected,
                          civ_verify_result_t *out);

/* Pack/unpack 52-byte CIVD v1 digest blob with integrity CRC32. */
void civ_digest_pack(const civ_digest_t *d, uint8_t out[CIV_DIGEST_BLOB_SIZE]);
bool civ_digest_unpack(const uint8_t in[CIV_DIGEST_BLOB_SIZE], civ_digest_t *out);

#ifdef ESP_PLATFORM
bool civ_digest_load_nvs(civ_blob_kind_t kind, civ_digest_t *out);
bool civ_digest_save_nvs(civ_blob_kind_t kind, const civ_digest_t *d);
bool civ_digest_clear_nvs(civ_blob_kind_t kind);
#endif

#ifdef __cplusplus
}
#endif
