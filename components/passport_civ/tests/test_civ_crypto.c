#include "civ_crypto.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void make_dummy_keys(civ_keys_t *k) {
    memset(k, 0, sizeof(*k));
    for (int i = 0; i < 16; i++) {
        k->kek_gen[i] = (uint8_t)(0x10 + i);
        k->key_gen[i] = (uint8_t)(0x20 + i);
        k->master_00[i] = (uint8_t)(0x30 + i);
        k->master_12[i] = (uint8_t)(0x40 + i);
    }
}

int main(void) {
    civ_keys_t keys;
    make_dummy_keys(&keys);

    /* SHA-256("") */
    uint8_t digest[32];
    assert(civ_sha256((const uint8_t *)"", 0, digest) == 0);
    assert(digest[0] == 0xe3 && digest[1] == 0xb0 && digest[2] == 0xc4 && digest[3] == 0x42);

    /* AES-ECB enc/dec roundtrip */
    const uint8_t key16[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    const uint8_t pt16[16] = "0123456789abcdef";
    uint8_t ct16[16], rt16[16];
    assert(civ_aes128_ecb_enc(key16, pt16, ct16) == 0);
    assert(memcmp(ct16, pt16, 16) != 0);
    assert(civ_aes128_ecb_dec(key16, ct16, rt16) == 0);
    assert(memcmp(rt16, pt16, 16) == 0);

    /* AES-CTR symmetric roundtrip */
    uint8_t data[37];
    for (size_t i = 0; i < sizeof(data); i++) data[i] = (uint8_t)i;
    const uint8_t nonce[4] = {0xaa, 0xbb, 0xcc, 0xdd};
    assert(civ_aes128_ctr_crypt(key16, nonce, data, sizeof(data)) == 0);
    assert(civ_aes128_ctr_crypt(key16, nonce, data, sizeof(data)) == 0);
    for (size_t i = 0; i < sizeof(data); i++) assert(data[i] == (uint8_t)i);

    /* Synthetic LDN advertisement frame */
    uint8_t frame[76 + 32 + CIV_ADV_PAYLOAD_SIZE];
    memset(frame, 0, sizeof(frame));
    const uint8_t peer_mac[6] = {0xde, 0xad, 0xbe, 0xef, 0x00, 0x01};
    const uint8_t our_mac[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
    memcpy(frame + 10, peer_mac, 6);
    /* network_id (32B) at offset 36 */
    frame[36 + 7] = 0x42;          /* lcid = 0x42 */
    frame[36 + 10] = 0x01; frame[36 + 11] = 0x23; /* scene = 0x0123 */
    for (int i = 0; i < 16; i++) frame[36 + 16 + i] = (uint8_t)(0xa0 + i);
    frame[69] = 2;                 /* format = 2 */
    frame[70] = (uint8_t)(CIV_ADV_PAYLOAD_SIZE >> 8);
    frame[71] = (uint8_t)(CIV_ADV_PAYLOAD_SIZE & 0xff);
    frame[72] = 0x11; frame[73] = 0x22; frame[74] = 0x33; frame[75] = 0x44;

    uint8_t plain[32 + CIV_ADV_PAYLOAD_SIZE];
    memset(plain, 0, sizeof(plain));
    for (int i = 0; i < 16; i++) plain[32 + i] = (uint8_t)(0x50 + i); /* server_random */
    plain[32 + 68] = 0x00; plain[32 + 69] = 0x07; /* app_version = 7 */
    plain[32 + 1272 + 7] = 0x99;                  /* challenge = 0x99 */

    /* participants[0]: host_ip at p+24 */
    uint8_t host_ip[4] = {169, 254, 12, 1};
    uint8_t our_ip[4] = {169, 254, 12, 34};
    memcpy(plain + 32 + 24, host_ip, 4);
    /* participants[1]: our slot at p+24+56 */
    memcpy(plain + 32 + 24 + 56, our_ip, 4);
    memcpy(plain + 32 + 24 + 56 + 4, our_mac, 6);
    plain[32 + 24 + 56 + 10] = 1;

    /* Compute SHA-256(header[40] + zero[32] + payload[0x500]) */
    uint8_t sha_in[40 + 32 + CIV_ADV_PAYLOAD_SIZE];
    memcpy(sha_in, frame + 36, 40);
    memset(sha_in + 40, 0, 32);
    memcpy(sha_in + 72, plain + 32, CIV_ADV_PAYLOAD_SIZE);
    assert(civ_sha256(sha_in, sizeof(sha_in), plain) == 0);

    uint8_t adv_key[16];
    assert(civ_derive_key(&keys, frame + 36, 32, CIV_SRC_ADV, adv_key) == 0);
    assert(civ_aes128_ctr_crypt(adv_key, frame + 72, plain, sizeof(plain)) == 0);
    memcpy(frame + 76, plain, sizeof(plain));

    civ_adv_info_t info;
    assert(civ_parse_advertisement(&keys, frame, sizeof(frame), &info));
    assert(info.sha_ok);
    assert(info.lcid == 0x42);
    assert(info.scene == 0x0123);
    assert(info.app_version == 7);
    assert(info.challenge == 0x99);
    assert(memcmp(info.peer_mac, peer_mac, 6) == 0);

    uint8_t got_host[4], got_local[4], scratch[32 + CIV_ADV_PAYLOAD_SIZE];
    assert(civ_find_participant_ip(&keys, frame, sizeof(frame), our_mac,
                                   got_host, got_local, scratch, sizeof(scratch)));
    assert(memcmp(got_host, host_ip, 4) == 0);
    assert(memcmp(got_local, our_ip, 4) == 0);

    /* Corrupt a byte -> SHA mismatch */
    frame[90] ^= 0xff;
    assert(!civ_parse_advertisement(&keys, frame, sizeof(frame), &info));

    /* Auth request + response check */
    uint8_t crand[16], seed[16], auth[CIV_AUTH_FRAME_MAX];
    for (int i = 0; i < 16; i++) { crand[i] = (uint8_t)i; seed[i] = (uint8_t)(0x80 + i); }
    size_t alen = civ_build_auth_frame(&info, crand, seed, "Civ7-Test", auth, sizeof(auth));
    assert(alen == 6 + 8 + 32 + 16 + 16 + 100 + 0x300);
    assert(auth[0] == 0x00 && auth[1] == 0x22 && auth[2] == 0xaa);

    /* Flip is_response=1 and status=0 on a synthetic response echoing crand */
    auth[6 + 3] = 1;
    uint8_t status = 99;
    assert(civ_parse_auth_response(auth, alen, crand, &status) && status == 0);
    auth[6 + 2] = 5;
    assert(!civ_parse_auth_response(auth, alen, crand, &status) && status == 5);

    printf("test_civ_crypto: PASS\n");
    return 0;
}
