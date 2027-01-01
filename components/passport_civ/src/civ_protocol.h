#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CIV_GAME_PORT 62056
#define CIV_INSTALLER_PORT 9027
#define CIV_ETH_TYPE_LDN 0x88B7
#define CIV_ETH_TYPE_IP 0x0800
#define CIV_ETH_TYPE_ARP 0x0806

/* Build a raw Ethernet ARP request frame (42 bytes). */
size_t civ_build_arp_eth_frame(const uint8_t dst_mac[6], const uint8_t src_mac[6],
                               const uint8_t src_ip[4], const uint8_t target_ip[4],
                               uint8_t out[42]);

/* Build a raw Ethernet/IPv4/UDP frame (sport == dport == port). */
size_t civ_build_udp_eth_frame(const uint8_t dst_mac[6], const uint8_t src_mac[6],
                               const uint8_t src_ip[4], const uint8_t dst_ip[4],
                               uint16_t port,
                               const uint8_t *payload, size_t payload_len,
                               uint8_t *out, size_t out_cap);

/* Build a Civ7 LDN transport packet (`reversed(host_ip) + kind + body`). */
size_t civ_wrap_transport(const uint8_t host_ip[4], char kind,
                          const uint8_t *body, size_t body_len,
                          uint8_t *out, size_t out_cap);

/* Build FireCONN body (169 bytes) starting with u64 sequence 0. */
size_t civ_build_fireconn_body(const uint8_t host_ip[4], const char *name,
                               uint8_t *out, size_t out_cap);

size_t civ_build_net_register_msg(uint32_t counter, uint8_t *out, size_t out_cap);
size_t civ_build_net_app_register_msg(uint32_t counter, uint32_t slot, uint8_t *out, size_t out_cap);
size_t civ_build_net_snapshot_msg(uint32_t counter, uint8_t *out, size_t out_cap);
size_t civ_build_net_chat_msg(uint32_t counter, uint32_t slot, const char *text,
                              uint8_t *out, size_t out_cap);

typedef enum {
    CIV_RX_IGNORE = 0,
    CIV_RX_PING = 1,
    CIV_RX_RESEND = 2,
    CIV_RX_RESEND_LAST = 3,
    CIV_RX_WELCOME = 4,
} civ_game_rx_kind_t;

typedef struct {
    civ_game_rx_kind_t kind;
    uint64_t seq;
    uint32_t slot;
} civ_game_rx_t;

civ_game_rx_t civ_parse_game_rx(const uint8_t local_ip[4], const uint8_t *data, size_t len);

/* Installer UDP :9027 RX parser */
typedef enum {
    CIV_INST_IGNORE = 0,
    CIV_INST_ALL_DONE = 1,      /* "D" */
    CIV_INST_OK = 2,            /* "I:OK" */
    CIV_INST_ERR = 3,           /* "I:ERR" */
    CIV_INST_NAK_TPL = 4,       /* "t<i>" */
    CIV_INST_NAK_JS = 5,        /* "j<i>" */
    CIV_INST_LOG = 6,           /* "L<seq>:<msg>" */
} civ_inst_rx_kind_t;

typedef struct {
    civ_inst_rx_kind_t kind;
    int chunk_idx;
    bool has_seq;
    uint16_t log_seq;
    const char *log_level;      /* "debug" / "info" / "stage" / "ok" / "err" / NULL */
    const uint8_t *log_text;
    size_t log_len;
} civ_inst_rx_t;

civ_inst_rx_t civ_parse_installer_rx(const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif
