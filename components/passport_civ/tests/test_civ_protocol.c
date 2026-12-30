#include "civ_protocol.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    const uint8_t host_mac[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x01};
    const uint8_t sta_mac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    const uint8_t local_ip[4] = {169, 254, 10, 2};
    const uint8_t host_ip[4] = {169, 254, 10, 1};

    /* ARP */
    uint8_t arp[42];
    assert(civ_build_arp_eth_frame(host_mac, sta_mac, local_ip, host_ip, arp) == 42);
    assert(arp[12] == 0x08 && arp[13] == 0x06);
    assert(memcmp(arp + 28, local_ip, 4) == 0);
    assert(memcmp(arp + 38, host_ip, 4) == 0);

    /* UDP/IP/Eth */
    const char *pl = "Mpersist";
    uint8_t eth[256];
    size_t flen = civ_build_udp_eth_frame(host_mac, sta_mac, local_ip, host_ip,
                                          CIV_INSTALLER_PORT,
                                          (const uint8_t *)pl, strlen(pl),
                                          eth, sizeof(eth));
    assert(flen == 14 + 20 + 8 + strlen(pl));
    assert(eth[12] == 0x08 && eth[13] == 0x00 && eth[14 + 9] == 17);
    assert(memcmp(eth + 14 + 20 + 8, pl, strlen(pl)) == 0);

    /* FireCONN */
    uint8_t fconn[169];
    assert(civ_build_fireconn_body(host_ip, "autoloader-1234", fconn, sizeof(fconn)) == 169);
    assert(memcmp(fconn + 8, "NNOCeriF", 8) == 0);
    assert(fconn[16] == 1 && fconn[17] == 10 && fconn[18] == 254 && fconn[19] == 169);

    /* NetChat */
    uint8_t chat[256];
    size_t clen = civ_build_net_chat_msg(5, 2, "hello", chat, sizeof(chat));
    assert(clen == 28 + 4 + 4 + 5 + 4 + 4);
    assert(chat[0] == 0xf3 && chat[1] == 0x03);
    assert(chat[24] == 5);

    /* Game RX: Ping */
    uint8_t rx_ping[6] = {2, 10, 254, 169, 'S', 'P'};
    civ_game_rx_t gr = civ_parse_game_rx(local_ip, rx_ping, sizeof(rx_ping));
    assert(gr.kind == CIV_RX_PING);

    /* Game RX: FireRPLY with slot 3 */
    uint8_t rx_welcome[64];
    memset(rx_welcome, 0, sizeof(rx_welcome));
    rx_welcome[0] = 2; rx_welcome[1] = 10; rx_welcome[2] = 254; rx_welcome[3] = 169;
    rx_welcome[4] = 'F';
    memcpy(rx_welcome + 13, "YLPReriF", 8);
    rx_welcome[13 + 40] = 3;
    gr = civ_parse_game_rx(local_ip, rx_welcome, sizeof(rx_welcome));
    assert(gr.kind == CIV_RX_WELCOME && gr.slot == 3);

    /* Game RX: Resend */
    uint8_t rx_res[13] = {2, 10, 254, 169, 'R', 7, 0, 0, 0, 0, 0, 0, 0};
    gr = civ_parse_game_rx(local_ip, rx_res, sizeof(rx_res));
    assert(gr.kind == CIV_RX_RESEND && gr.seq == 7);

    /* Installer RX */
    assert(civ_parse_installer_rx((const uint8_t *)"D", 1).kind == CIV_INST_ALL_DONE);
    assert(civ_parse_installer_rx((const uint8_t *)"I:OK", 4).kind == CIV_INST_OK);
    assert(civ_parse_installer_rx((const uint8_t *)"I:ERR", 5).kind == CIV_INST_ERR);

    civ_inst_rx_t ir = civ_parse_installer_rx((const uint8_t *)"t123", 4);
    assert(ir.kind == CIV_INST_NAK_TPL && ir.chunk_idx == 123);
    ir = civ_parse_installer_rx((const uint8_t *)"j42", 3);
    assert(ir.kind == CIV_INST_NAK_JS && ir.chunk_idx == 42);
    assert(civ_parse_installer_rx((const uint8_t *)"t12x", 4).kind == CIV_INST_IGNORE);

    const char *logmsg = "L15:\x10:Installing";
    ir = civ_parse_installer_rx((const uint8_t *)logmsg, strlen(logmsg));
    assert(ir.kind == CIV_INST_LOG && ir.has_seq && ir.log_seq == 15);
    assert(ir.log_level && strcmp(ir.log_level, "stage") == 0);
    assert(ir.log_len == 10 && memcmp(ir.log_text, "Installing", 10) == 0);

    printf("test_civ_protocol: PASS\n");
    return 0;
}
