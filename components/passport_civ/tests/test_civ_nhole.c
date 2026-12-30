#include "civ_nhole.h"

#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

static int build_query(uint8_t *buf, const char *name, uint16_t qtype) {
    memset(buf, 0, 12);
    buf[0] = 0x12; buf[1] = 0x34;
    buf[2] = 0x01; buf[3] = 0x00;
    buf[4] = 0x00; buf[5] = 0x01;
    int at = 12;
    const char *p = name;
    while (*p) {
        const char *dot = strchr(p, '.');
        int n = dot ? (int)(dot - p) : (int)strlen(p);
        buf[at++] = (uint8_t)n;
        memcpy(buf + at, p, (size_t)n);
        at += n;
        p = dot ? dot + 1 : p + n;
    }
    buf[at++] = 0;
    buf[at++] = (uint8_t)(qtype >> 8); buf[at++] = (uint8_t)(qtype & 0xff);
    buf[at++] = 0x00; buf[at++] = 0x01;
    return at;
}

int main(void) {
    assert(civ_nhole_is_served("ctest.cdn.nintendo.net"));
    assert(civ_nhole_is_served("sub.conntest.nintendowifi.net"));
    assert(!civ_nhole_is_served("accounts.nintendo.com"));
    assert(civ_nhole_is_nintendo("accounts.nintendo.com"));
    assert(civ_nhole_is_nintendo("nintendo.co.jp"));
    assert(!civ_nhole_is_nintendo("example.com"));
    assert(!civ_nhole_is_nintendo("faknintendo.com"));

    uint32_t ap_ip = inet_addr("192.168.4.1");
    uint8_t q[128], r[256];
    civ_dns_mode_t mode = CIV_DNS_NXDOMAIN;

    /* ctest A -> 192.168.4.1 */
    int qlen = build_query(q, "ctest.cdn.nintendo.net", 1);
    int rlen = civ_nhole_handle_dns_packet(q, qlen, ap_ip, r, (int)sizeof(r), &mode);
    assert(rlen > qlen && mode == CIV_DNS_A);
    assert(r[0] == 0x12 && r[1] == 0x34 && r[3] == 0x80 && r[7] == 1);
    assert(memcmp(r + rlen - 4, &ap_ip, 4) == 0);

    /* ctest AAAA -> NODATA */
    qlen = build_query(q, "ctest.cdn.nintendo.net", 28);
    rlen = civ_nhole_handle_dns_packet(q, qlen, ap_ip, r, (int)sizeof(r), &mode);
    assert(rlen > 12 && mode == CIV_DNS_NODATA && r[7] == 0 && r[3] == 0x80);

    /* Nintendo A -> 0.0.0.0 */
    qlen = build_query(q, "e0d67c509fb203858ebcb2fe3f88c2aa.baas.nintendo.com", 1);
    rlen = civ_nhole_handle_dns_packet(q, qlen, ap_ip, r, (int)sizeof(r), &mode);
    assert(rlen > 12 && mode == CIV_DNS_A_ZERO);
    uint32_t zero = 0;
    assert(memcmp(r + rlen - 4, &zero, 4) == 0);

    /* Nintendo AAAA -> :: */
    qlen = build_query(q, "accounts.nintendo.com", 28);
    rlen = civ_nhole_handle_dns_packet(q, qlen, ap_ip, r, (int)sizeof(r), &mode);
    assert(rlen > 12 && mode == CIV_DNS_AAAA);
    for (int i = 0; i < 16; i++) assert(r[rlen - 16 + i] == 0);

    /* Non-Nintendo -> NXDOMAIN */
    qlen = build_query(q, "example.com", 1);
    rlen = civ_nhole_handle_dns_packet(q, qlen, ap_ip, r, (int)sizeof(r), &mode);
    assert(rlen > 12 && mode == CIV_DNS_NXDOMAIN && r[3] == 0x83);

    /* Malformed query */
    assert(civ_nhole_handle_dns_packet(q, 5, ap_ip, r, (int)sizeof(r), &mode) == -1);

    printf("test_civ_nhole: PASS\n");
    return 0;
}
