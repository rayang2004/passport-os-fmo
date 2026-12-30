#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "civ_keys.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CIV_ADV_PAYLOAD_SIZE 0x500
#define CIV_AUTH_FRAME_MAX 1200

extern const uint8_t CIV_SRC_ADV[16];
extern const uint8_t CIV_SRC_DATA[16];
extern const uint8_t CIV_CHALLENGE_KEY[32];
extern const uint8_t CIV_PASS[22];

typedef struct {
    uint8_t peer_mac[6];
    uint8_t ssid16[16];
    char ssid_hex[33];
    uint64_t lcid;
    uint16_t scene;
    uint16_t app_version;
    uint8_t server_random[16];
    uint64_t challenge;
    uint8_t ccmp_key[16];
    bool sha_ok;
} civ_adv_info_t;

int civ_sha256(const uint8_t *data, size_t len, uint8_t out[32]);
int civ_aes128_ecb_dec(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]);
int civ_aes128_ecb_enc(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]);
int civ_aes128_ctr_crypt(const uint8_t key[16], const uint8_t nonce4[4],
                         uint8_t *data, size_t len);
int civ_hmac_sha256(const uint8_t key[32], const uint8_t *data, size_t len, uint8_t out[32]);

int civ_derive_key(const civ_keys_t *keys,
                   const uint8_t *data, size_t data_len,
                   const uint8_t source[16], uint8_t out[16]);

void civ_hex16(const uint8_t b[16], char out[33]);

/* Parse a raw 802.11 LDN vendor action frame, decrypt AES-CTR body, verify SHA-256,
 * and derive CCMP data key. Returns true when valid and SHA-256 matches. */
bool civ_parse_advertisement(const civ_keys_t *keys,
                             const uint8_t *frame, size_t len,
                             civ_adv_info_t *out);

/* Decrypt the latest LDN advertisement frame and extract host IP and our assigned IP.
 * `scratch` must be at least 32 + CIV_ADV_PAYLOAD_SIZE (1312) bytes. */
bool civ_find_participant_ip(const civ_keys_t *keys,
                             const uint8_t *frame, size_t len,
                             const uint8_t sta_mac[6],
                             uint8_t host_ip[4], uint8_t local_ip[4],
                             uint8_t *scratch, size_t scratch_cap);

/* Build Ethernet payload (starting at OUI 00:22:AA) for LDN AuthenticationRequest. */
size_t civ_build_auth_frame(const civ_adv_info_t *adv,
                            const uint8_t client_random[16],
                            const uint8_t rand_seed[16],
                            const char *client_name,
                            uint8_t *out, size_t out_cap);

/* Parse LDN AuthenticationFrame response payload (starting at OUI 00:22:AA).
 * Returns true if response matches `client_random` and status == 0. */
bool civ_parse_auth_response(const uint8_t *data, size_t len,
                             const uint8_t client_random[16],
                             uint8_t *out_status);

#ifdef __cplusplus
}
#endif
