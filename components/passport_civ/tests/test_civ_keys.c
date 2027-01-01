#include "civ_keys.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_valid_parse_and_roundtrip(void) {
    /* Synthetic dummy test vectors (NOT real Switch keys). */
    const char *sample =
        "# comment line\n"
        "aes_kek_generation_source = 00112233445566778899aabbccddeeff\n"
        "unrelated_key = deadbeef\r\n"
        "  aes_key_generation_source = 10 20 30 40 50 60 70 80 90 a0 b0 c0 d0 e0 f0 01\n"
        "master_key_00 = AABBCCDDEEFF00112233445566778899\n"
        "master_key_12 = 0123456789abcdef0123456789abcdef\n";

    civ_keys_t k;
    char err[64] = {0};
    assert(civ_keys_parse_text(sample, strlen(sample), &k, err, sizeof(err)));
    assert(k.kek_gen[0] == 0x00 && k.kek_gen[15] == 0xff);
    assert(k.key_gen[0] == 0x10 && k.key_gen[15] == 0x01);
    assert(k.master_00[0] == 0xaa && k.master_00[15] == 0x99);
    assert(k.master_12[0] == 0x01 && k.master_12[15] == 0xef);

    uint8_t blob[CIV_KEYS_BLOB_SIZE];
    civ_keys_pack(&k, blob);
    assert(memcmp(blob, "CIVK", 4) == 0);

    civ_keys_t out;
    assert(civ_keys_unpack(blob, &out));
    assert(memcmp(out.kek_gen, k.kek_gen, 16) == 0);
    assert(memcmp(out.key_gen, k.key_gen, 16) == 0);
    assert(memcmp(out.master_00, k.master_00, 16) == 0);
    assert(memcmp(out.master_12, k.master_12, 16) == 0);
    assert(out.crc == k.crc);

    /* Corrupt CRC */
    blob[20] ^= 0x01;
    assert(!civ_keys_unpack(blob, &out));
}

static void test_missing_and_bad_hex(void) {
    const char *missing =
        "aes_kek_generation_source = 00112233445566778899aabbccddeeff\n"
        "aes_key_generation_source = 00112233445566778899aabbccddeeff\n"
        "master_key_00 = 00112233445566778899aabbccddeeff\n";
    civ_keys_t k;
    char err[64] = {0};
    assert(!civ_keys_parse_text(missing, strlen(missing), &k, err, sizeof(err)));
    assert(strstr(err, "master_key_12") != NULL);

    const char *bad_len =
        "aes_kek_generation_source = 0011\n"
        "aes_key_generation_source = 00112233445566778899aabbccddeeff\n"
        "master_key_00 = 00112233445566778899aabbccddeeff\n"
        "master_key_12 = 00112233445566778899aabbccddeeff\n";
    assert(!civ_keys_parse_text(bad_len, strlen(bad_len), &k, err, sizeof(err)));
}

int main(void) {
    test_valid_parse_and_roundtrip();
    test_missing_and_bad_hex();
    printf("test_civ_keys: PASS\n");
    return 0;
}
