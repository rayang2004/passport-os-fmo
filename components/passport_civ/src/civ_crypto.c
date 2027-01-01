#include "civ_crypto.h"

#include <string.h>

#include "mbedtls/aes.h"
#include "mbedtls/md.h"
#include "mbedtls/sha256.h"

const uint8_t CIV_SRC_ADV[16] = {
    0x19, 0x18, 0x84, 0x74, 0x3e, 0x24, 0xc7, 0x7d,
    0x87, 0xc6, 0x9e, 0x42, 0x07, 0xd0, 0xc4, 0x38,
};

const uint8_t CIV_SRC_DATA[16] = {
    0xf1, 0xe7, 0x01, 0x84, 0x19, 0xa8, 0x4f, 0x71,
    0x1d, 0xa7, 0x14, 0xc2, 0xcf, 0x91, 0x9c, 0x9c,
};

const uint8_t CIV_CHALLENGE_KEY[32] = {
    0xf8, 0x4b, 0x48, 0x7f, 0xb3, 0x72, 0x51, 0xc2,
    0x63, 0xbf, 0x11, 0x60, 0x90, 0x36, 0x58, 0x92,
    0x66, 0xaf, 0x70, 0xca, 0x79, 0xb4, 0x4c, 0x93,
    0xc7, 0x37, 0x0c, 0x57, 0x69, 0xc0, 0xf6, 0x02,
};

const uint8_t CIV_PASS[22] = {
    0xcb, 0x96, 0x44, 0x87, 0xb4, 0x49, 0xf4, 0x20,
    0x8b, 0x1e, 0xab, 0xee, 0x6e, 0x92, 0x7f, 0x89,
    0x47, 0xfa, 0xd3, 0xd8, 0x8c, 0x37,
};

static void put_u64le(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)((v >> (8 * i)) & 0xffu);
}

void civ_hex16(const uint8_t b[16], char out[33]) {
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        out[2 * i] = hex[b[i] >> 4];
        out[2 * i + 1] = hex[b[i] & 0x0fu];
    }
    out[32] = '\0';
}

int civ_sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
    return mbedtls_sha256(data, len, out, 0);
}

int civ_aes128_ecb_dec(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]) {
    mbedtls_aes_context ctx;
    mbedtls_aes_init(&ctx);
    int r = mbedtls_aes_setkey_dec(&ctx, key, 128);
    if (r == 0) r = mbedtls_aes_crypt_ecb(&ctx, MBEDTLS_AES_DECRYPT, in, out);
    mbedtls_aes_free(&ctx);
    return r;
}

int civ_aes128_ecb_enc(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]) {
    mbedtls_aes_context ctx;
    mbedtls_aes_init(&ctx);
    int r = mbedtls_aes_setkey_enc(&ctx, key, 128);
    if (r == 0) r = mbedtls_aes_crypt_ecb(&ctx, MBEDTLS_AES_ENCRYPT, in, out);
    mbedtls_aes_free(&ctx);
    return r;
}

int civ_aes128_ctr_crypt(const uint8_t key[16], const uint8_t nonce4[4],
                         uint8_t *data, size_t len) {
    mbedtls_aes_context ctx;
    mbedtls_aes_init(&ctx);
    int r = mbedtls_aes_setkey_enc(&ctx, key, 128);
    if (r == 0) {
        size_t nc_off = 0;
        uint8_t nonce_counter[16];
        uint8_t stream_block[16];
        memset(nonce_counter, 0, sizeof(nonce_counter));
        memset(stream_block, 0, sizeof(stream_block));
        memcpy(nonce_counter, nonce4, 4); /* nonce(4) + counter(12, from 0) */
        r = mbedtls_aes_crypt_ctr(&ctx, len, &nc_off, nonce_counter, stream_block, data, data);
    }
    mbedtls_aes_free(&ctx);
    return r;
}

int civ_hmac_sha256(const uint8_t key[32], const uint8_t *data, size_t len, uint8_t out[32]) {
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!info) return -1;
    return mbedtls_md_hmac(info, key, 32, data, len, out);
}

int civ_derive_key(const civ_keys_t *keys,
                   const uint8_t *data, size_t data_len,
                   const uint8_t source[16], uint8_t out[16]) {
    if (!keys || !data || !source || !out) return -1;
    uint8_t kek[16];
    uint8_t digest[32];
    int r = civ_aes128_ecb_dec(keys->master_00, keys->kek_gen, kek);
    if (r == 0) r = civ_aes128_ecb_dec(kek, source, kek);
    if (r == 0) r = civ_aes128_ecb_dec(kek, keys->key_gen, kek);
    if (r == 0) r = civ_sha256(data, data_len, digest);
    if (r == 0) r = civ_aes128_ecb_dec(kek, digest, out);
    memset(kek, 0, sizeof(kek));
    return r;
}

bool civ_parse_advertisement(const civ_keys_t *keys,
                             const uint8_t *frame, size_t len,
                             civ_adv_info_t *out) {
    if (!keys || !frame || !out) return false;
    if (len < 76 + 32 + CIV_ADV_PAYLOAD_SIZE) return false;

    uint8_t format = frame[69];
    uint16_t size = (uint16_t)(((uint16_t)frame[70] << 8) | frame[71]);
    if (format != 2 || size != CIV_ADV_PAYLOAD_SIZE) return false;

    memset(out, 0, sizeof(*out));
    memcpy(out->peer_mac, frame + 10, 6);

    const uint8_t *network_id = frame + 36;
    uint8_t adv_key[16];
    if (civ_derive_key(keys, network_id, 32, CIV_SRC_ADV, adv_key) != 0) return false;

    memcpy(out->ssid16, network_id + 16, 16);
    civ_hex16(out->ssid16, out->ssid_hex);

    out->lcid = 0;
    for (int i = 0; i < 8; i++) out->lcid = (out->lcid << 8) | network_id[i];
    out->scene = (uint16_t)(((uint16_t)network_id[10] << 8) | network_id[11]);

    uint8_t plain[32 + CIV_ADV_PAYLOAD_SIZE];
    memcpy(plain, frame + 76, sizeof(plain));
    if (civ_aes128_ctr_crypt(adv_key, frame + 72, plain, sizeof(plain)) != 0) {
        memset(adv_key, 0, sizeof(adv_key));
        return false;
    }
    memset(adv_key, 0, sizeof(adv_key));

    /* Verify SHA-256(header[40] + zero[32] + payload[0x500]) == plain[0..31] */
    uint8_t digest[32];
    mbedtls_sha256_context sctx;
    uint8_t zeros[32] = {0};
    mbedtls_sha256_init(&sctx);
    int sr = mbedtls_sha256_starts(&sctx, 0);
    if (sr == 0) sr = mbedtls_sha256_update(&sctx, frame + 36, 40);
    if (sr == 0) sr = mbedtls_sha256_update(&sctx, zeros, sizeof(zeros));
    if (sr == 0) sr = mbedtls_sha256_update(&sctx, plain + 32, size);
    if (sr == 0) sr = mbedtls_sha256_finish(&sctx, digest);
    mbedtls_sha256_free(&sctx);
    if (sr != 0) return false;

    out->sha_ok = (memcmp(digest, plain, 32) == 0);
    if (!out->sha_ok) return false;

    memcpy(out->server_random, plain + 32, 16);
    const uint8_t *chp = plain + 32 + 1272;
    out->challenge = 0;
    for (int i = 0; i < 8; i++) out->challenge = (out->challenge << 8) | chp[i];
    out->app_version = (uint16_t)(((uint16_t)plain[32 + 68] << 8) | plain[32 + 69]);

    uint8_t data[16 + sizeof(CIV_PASS)];
    memcpy(data, out->server_random, 16);
    memcpy(data + 16, CIV_PASS, sizeof(CIV_PASS));
    if (civ_derive_key(keys, data, sizeof(data), CIV_SRC_DATA, out->ccmp_key) != 0) return false;
    return true;
}

bool civ_find_participant_ip(const civ_keys_t *keys,
                             const uint8_t *frame, size_t len,
                             const uint8_t sta_mac[6],
                             uint8_t host_ip[4], uint8_t local_ip[4],
                             uint8_t *scratch, size_t scratch_cap) {
    if (!keys || !frame || !sta_mac || !host_ip || !local_ip || !scratch) return false;
    const size_t ct_len = 32 + CIV_ADV_PAYLOAD_SIZE;
    if (scratch_cap < ct_len || len < 76 + ct_len) return false;
    if (frame[69] != 2) return false;
    uint16_t size = (uint16_t)(((uint16_t)frame[70] << 8) | frame[71]);
    if (size != CIV_ADV_PAYLOAD_SIZE) return false;

    uint8_t adv_key[16];
    if (civ_derive_key(keys, frame + 36, 32, CIV_SRC_ADV, adv_key) != 0) return false;
    memcpy(scratch, frame + 76, ct_len);
    int r = civ_aes128_ctr_crypt(adv_key, frame + 72, scratch, ct_len);
    memset(adv_key, 0, sizeof(adv_key));
    if (r != 0) return false;

    const uint8_t *p = scratch + 32;
    memcpy(host_ip, p + 24, 4);
    for (int i = 0; i < 8; i++) {
        const uint8_t *pt = p + 24 + (size_t)i * 56;
        if (pt[10] && memcmp(pt + 4, sta_mac, 6) == 0) {
            memcpy(local_ip, pt, 4);
            return true;
        }
    }
    return false;
}

size_t civ_build_auth_frame(const civ_adv_info_t *adv,
                            const uint8_t client_random[16],
                            const uint8_t rand_seed[16],
                            const char *client_name,
                            uint8_t *out, size_t out_cap) {
    const size_t req_len = 100 + 0x300;
    const size_t total = 6 + 8 + 32 + 16 + 16 + req_len;
    if (!adv || !client_random || !rand_seed || !out || out_cap < total) return 0;

    uint8_t body[0x2D0];
    memset(body, 0, sizeof(body));
    put_u64le(body + 8, adv->challenge);
    memcpy(body + 16, rand_seed, 16);

    uint8_t mac[32];
    if (civ_hmac_sha256(CIV_CHALLENGE_KEY, body, sizeof(body), mac) != 0) return 0;

    uint8_t *o = out;
    /* Header: OUI (3) + type (2) + pad (1) + auth hdr (8) */
    *o++ = 0x00; *o++ = 0x22; *o++ = 0xaa;
    *o++ = 0x01; *o++ = 0x02;
    *o++ = 0x00;
    *o++ = 4;                                    /* version */
    *o++ = (uint8_t)(req_len & 0xffu);
    *o++ = 0;                                    /* status */
    *o++ = 0;                                    /* is_response = 0 */
    *o++ = (uint8_t)(req_len >> 8);
    *o++ = 0;                                    /* AUTH_FORMAT_PLAIN */
    *o++ = 0; *o++ = 0;

    /* network_id (32 bytes, little-endian fields) */
    put_u64le(o, adv->lcid); o += 8;
    *o++ = 0; *o++ = 0;
    o[0] = (uint8_t)(adv->scene & 0xffu);
    o[1] = (uint8_t)(adv->scene >> 8);
    o += 2;
    memset(o, 0, 4); o += 4;
    memcpy(o, adv->ssid16, 16); o += 16;

    memcpy(o, adv->server_random, 16); o += 16;
    memcpy(o, client_random, 16); o += 16;

    /* AuthenticationRequest payload (100 + 0x300) */
    memset(o, 0, req_len);
    const char *name = (client_name && client_name[0]) ? client_name : "Civ7-Passport";
    size_t nlen = strlen(name);
    if (nlen > 31) nlen = 31;
    memcpy(o, name, nlen);
    o[32] = (uint8_t)(adv->app_version >> 8);
    o[33] = (uint8_t)(adv->app_version & 0xffu);
    o[34] = 0;                                   /* platform NX */

    /* ChallengeRequest (0x300) at req + 100 */
    memcpy(o + 100 + 4, mac, 32);
    memcpy(o + 100 + 4 + 32 + 12, body, sizeof(body));
    o += req_len;

    return (size_t)(o - out);
}

bool civ_parse_auth_response(const uint8_t *data, size_t len,
                             const uint8_t client_random[16],
                             uint8_t *out_status) {
    if (!data || !client_random || len < 6 + 8 + 32 + 16 + 16) return false;
    if (data[0] != 0x00 || data[1] != 0x22 || data[2] != 0xaa) return false;
    uint16_t type = (uint16_t)(((uint16_t)data[3] << 8) | data[4]);
    if (type != 0x0102) return false;

    const uint8_t *h = data + 6;
    uint8_t status = h[2];
    uint8_t is_response = h[3];
    if (!is_response) return false;
    if (out_status) *out_status = status;

    if (memcmp(h + 8 + 32 + 16, client_random, 16) != 0) return false;
    return status == 0;
}
