#include "civ_blob_store.h"
#include "civ_keys.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *read_all(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    assert(f != NULL);
    assert(fseek(f, 0, SEEK_END) == 0);
    long sz = ftell(f);
    assert(sz > 0);
    assert(fseek(f, 0, SEEK_SET) == 0);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    assert(buf != NULL);
    assert(fread(buf, 1, (size_t)sz, f) == (size_t)sz);
    fclose(f);
    *out_len = (size_t)sz;
    return buf;
}

static void write_all(const char *path, const uint8_t *data, size_t len) {
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    assert(fwrite(data, 1, len, f) == len);
    fclose(f);
}

static void verify_civb_asset(const char *path, civ_blob_kind_t kind) {
    size_t sz = 0;
    uint8_t *civb = read_all(path, &sz);

    uint8_t cache[CIV_BLOB_CACHE_BYTES];
    civ_blob_reader_t r;
    assert(civ_blob_open(&r, kind, civb, sz, NULL, cache, sizeof(cache)));
    assert(r.source == CIV_BLOB_SRC_BUILTIN);
    assert(r.chunk_count > 0);

    /* Read first, middle, block-boundary, and last chunks (out of order) */
    uint32_t probe[] = {
        0,
        1,
        23,
        24,
        25,
        r.chunk_count / 2,
        r.chunk_count - 1,
    };
    char out[CIV_BLOB_UDP_CHUNK + 4];
    for (size_t i = 0; i < sizeof(probe) / sizeof(probe[0]); i++) {
        uint32_t idx = probe[i];
        if (idx >= r.chunk_count) continue;
        size_t out_len = 0;
        assert(civ_blob_read_b64_chunk(&r, idx, out, sizeof(out), &out_len));
        if (idx + 1 < r.chunk_count) {
            assert(out_len == CIV_BLOB_UDP_CHUNK);
        } else {
            assert(out_len > 0 && out_len <= CIV_BLOB_UDP_CHUNK);
        }
        for (size_t k = 0; k < out_len; k++) {
            unsigned char c = (unsigned char)out[k];
            int ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                     (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=';
            assert(ok);
        }
    }

    size_t out_len = 0;
    assert(!civ_blob_read_b64_chunk(&r, r.chunk_count, out, sizeof(out), &out_len));

    /* Full SHA-256 + CRC32 + magic/marker verification against manifest */
    civ_digest_t expected;
    civ_blob_default_digest(kind, &expected);
    civ_verify_result_t vres;
    assert(civ_blob_verify_full(kind, civb, sz, NULL, cache, sizeof(cache), &expected, &vres));
    assert(vres.err == CIV_VERIFY_OK);
    assert(vres.raw_size == expected.raw_size);
    assert(vres.crc32 == expected.crc32);
    assert(memcmp(vres.sha256, expected.sha256, 32) == 0);

    /* Corrupt 1 byte inside compressed payload -> MUST fail */
    uint8_t *bad = (uint8_t *)malloc(sz);
    assert(bad != NULL);
    memcpy(bad, civb, sz);
    bad[sz - 32] ^= 0x55;
    assert(!civ_blob_verify_full(kind, bad, sz, NULL, cache, sizeof(cache), &expected, &vres));
    assert(vres.err == CIV_VERIFY_DECOMPRESS_ERR ||
           vres.err == CIV_VERIFY_CRC_MISMATCH ||
           vres.err == CIV_VERIFY_SHA_MISMATCH);
    free(bad);

    /* Wrong expected SHA-256 -> MUST fail */
    expected.sha256[0] ^= 0xff;
    assert(!civ_blob_verify_full(kind, civb, sz, NULL, cache, sizeof(cache), &expected, &vres));
    assert(vres.err == CIV_VERIFY_SHA_MISMATCH);

    free(civb);
}

static void verify_swapped_and_bad_files(void) {
    size_t tpl_sz = 0, app_sz = 0;
    uint8_t *tpl = read_all("components/passport_civ/assets/civ_tpl.civb", &tpl_sz);
    uint8_t *app = read_all("components/passport_civ/assets/civ_apply.civb", &app_sz);
    uint8_t cache[CIV_BLOB_CACHE_BYTES];
    civ_verify_result_t vres;

    /* Passing APPLY file as TPL -> rejected (bad magic) */
    assert(!civ_blob_verify_full(CIV_BLOB_KIND_TPL, app, app_sz, NULL, cache, sizeof(cache), NULL, &vres));
    assert(vres.err == CIV_VERIFY_BAD_MAGIC);

    /* Passing TPL file as APPLY -> rejected (size/ascii/marker) */
    assert(!civ_blob_verify_full(CIV_BLOB_KIND_APPLY, tpl, tpl_sz, NULL, cache, sizeof(cache), NULL, &vres));
    assert(vres.err != CIV_VERIFY_OK);

    /* Passing staged file on disk with NULL builtin (SPIFFS-only mode) -> passes! */
    const char *tmp_tpl = "/tmp/test_civ_staged_tpl.bin";
    write_all(tmp_tpl, tpl, tpl_sz);
    civ_digest_t exp_tpl;
    civ_blob_default_digest(CIV_BLOB_KIND_TPL, &exp_tpl);
    assert(civ_blob_verify_full(CIV_BLOB_KIND_TPL, NULL, 0, tmp_tpl, cache, sizeof(cache), &exp_tpl, &vres));
    assert(vres.source == CIV_BLOB_SRC_CUSTOM_CIVB && vres.err == CIV_VERIFY_OK);
    remove(tmp_tpl);

    /* Missing file with NULL builtin -> CIV_VERIFY_MISSING */
    assert(!civ_blob_verify_full(CIV_BLOB_KIND_TPL, NULL, 0, tmp_tpl, cache, sizeof(cache), &exp_tpl, &vres));
    assert(vres.err == CIV_VERIFY_MISSING);

    /* Truncated file -> fails */
    const char *tmp_trunc = "/tmp/test_civ_trunc.bin";
    write_all(tmp_trunc, app, app_sz / 2);
    assert(!civ_blob_verify_full(CIV_BLOB_KIND_APPLY, NULL, 0, tmp_trunc, cache, sizeof(cache), NULL, &vres));
    assert(vres.err != CIV_VERIFY_OK);
    remove(tmp_trunc);

    /* Raw APPLY without markers -> CIV_VERIFY_MISSING_MARKER */
    const char *tmp_raw = "/tmp/test_civ_raw_bad.js";
    uint8_t fake_js[8192];
    memset(fake_js, 'a', sizeof(fake_js));
    write_all(tmp_raw, fake_js, sizeof(fake_js));
    assert(!civ_blob_verify_full(CIV_BLOB_KIND_APPLY, NULL, 0, tmp_raw, cache, sizeof(cache), NULL, &vres));
    assert(vres.err == CIV_VERIFY_MISSING_MARKER);

    /* Raw APPLY with NUL byte -> CIV_VERIFY_BAD_ASCII */
    fake_js[100] = 0;
    write_all(tmp_raw, fake_js, sizeof(fake_js));
    assert(!civ_blob_verify_full(CIV_BLOB_KIND_APPLY, NULL, 0, tmp_raw, cache, sizeof(cache), NULL, &vres));
    assert(vres.err == CIV_VERIFY_BAD_ASCII);
    remove(tmp_raw);

    free(tpl);
    free(app);
}

static void verify_custom_raw_override(const char *builtin_path) {
    size_t sz = 0;
    uint8_t *civb = read_all(builtin_path, &sz);

    const char *tmp_path = "/tmp/test_civ_custom_raw.bin";
    const char *payload = "Hello Civ7 Custom Override Payload 0123456789!";
    size_t plen = strlen(payload);
    write_all(tmp_path, (const uint8_t *)payload, plen);

    uint8_t cache[CIV_BLOB_CACHE_BYTES];
    civ_blob_reader_t r;
    assert(civ_blob_open(&r, CIV_BLOB_KIND_APPLY, civb, sz, tmp_path, cache, sizeof(cache)));
    assert(r.source == CIV_BLOB_SRC_CUSTOM_RAW);
    assert(r.raw_size == plen);
    assert(r.chunk_count == 1);

    char out[CIV_BLOB_UDP_CHUNK + 4];
    char exp[CIV_BLOB_UDP_CHUNK + 4];
    size_t out_len = 0;
    assert(civ_blob_read_b64_chunk(&r, 0, out, sizeof(out), &out_len));
    size_t exp_len = civ_base64_encode((const uint8_t *)payload, plen, exp, sizeof(exp));
    assert(out_len == exp_len && memcmp(out, exp, out_len) == 0);

    remove(tmp_path);
    assert(civ_blob_open(&r, CIV_BLOB_KIND_APPLY, civb, sz, tmp_path, cache, sizeof(cache)));
    assert(r.source == CIV_BLOB_SRC_BUILTIN);

    free(civb);
}

static void verify_digest_pack_roundtrip(void) {
    civ_digest_t d;
    civ_blob_default_digest(CIV_BLOB_KIND_TPL, &d);
    uint8_t blob[CIV_DIGEST_BLOB_SIZE];
    civ_digest_pack(&d, blob);
    civ_digest_t out;
    assert(civ_digest_unpack(blob, &out));
    assert(out.valid && out.raw_size == d.raw_size && out.crc32 == d.crc32);
    assert(memcmp(out.sha256, d.sha256, 32) == 0);

    blob[20] ^= 0x01;
    assert(!civ_digest_unpack(blob, &out));

    char hex[65];
    uint8_t back[32];
    civ_sha256_to_hex(d.sha256, hex);
    assert(civ_hex_to_sha256(hex, back));
    assert(memcmp(back, d.sha256, 32) == 0);
    assert(!civ_hex_to_sha256("abcd", back));
}

int main(void) {
    char b64[32];
    size_t n = civ_base64_encode((const uint8_t *)"foobar", 6, b64, sizeof(b64));
    assert(n == 8 && memcmp(b64, "Zm9vYmFy", 8) == 0);
    n = civ_base64_encode((const uint8_t *)"fooba", 5, b64, sizeof(b64));
    assert(n == 8 && memcmp(b64, "Zm9vYmE=", 8) == 0);
    n = civ_base64_encode((const uint8_t *)"foob", 4, b64, sizeof(b64));
    assert(n == 8 && memcmp(b64, "Zm9vYg==", 8) == 0);

    verify_civb_asset("components/passport_civ/assets/civ_tpl.civb", CIV_BLOB_KIND_TPL);
    verify_civb_asset("components/passport_civ/assets/civ_apply.civb", CIV_BLOB_KIND_APPLY);
    verify_swapped_and_bad_files();
    verify_custom_raw_override("components/passport_civ/assets/civ_apply.civb");
    verify_digest_pack_roundtrip();

    printf("test_civ_blob_store: PASS\n");
    return 0;
}
