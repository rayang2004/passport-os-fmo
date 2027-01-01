#include "civ_protocol.h"

#include <stdlib.h>
#include <string.h>

static void ip_rev(const uint8_t ip[4], uint8_t out[4]) {
    out[0] = ip[3]; out[1] = ip[2]; out[2] = ip[1]; out[3] = ip[0];
}

static void put_u32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint32_t get_u32le(const uint8_t *p) {
    return ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t sum16(const uint8_t *d, size_t n) {
    uint32_t sum = 0;
    size_t i = 0;
    for (; i + 1 < n; i += 2) sum += ((uint32_t)d[i] << 8) | d[i + 1];
    if (i < n) sum += (uint32_t)d[i] << 8;
    return sum;
}

static uint16_t fold_cksum(uint32_t sum) {
    while (sum >> 16) sum = (sum & 0xffffu) + (sum >> 16);
    return (uint16_t)~sum;
}

size_t civ_build_arp_eth_frame(const uint8_t dst_mac[6], const uint8_t src_mac[6],
                               const uint8_t src_ip[4], const uint8_t target_ip[4],
                               uint8_t out[42]) {
    memcpy(out, dst_mac, 6);
    memcpy(out + 6, src_mac, 6);
    out[12] = 0x08; out[13] = 0x06;
    out[14] = 0x00; out[15] = 0x01;
    out[16] = 0x08; out[17] = 0x00;
    out[18] = 6; out[19] = 4;
    out[20] = 0x00; out[21] = 0x01;
    memcpy(out + 22, src_mac, 6);
    memcpy(out + 28, src_ip, 4);
    memset(out + 32, 0, 6);
    memcpy(out + 38, target_ip, 4);
    return 42;
}

size_t civ_build_udp_eth_frame(const uint8_t dst_mac[6], const uint8_t src_mac[6],
                               const uint8_t src_ip[4], const uint8_t dst_ip[4],
                               uint16_t port,
                               const uint8_t *payload, size_t payload_len,
                               uint8_t *out, size_t out_cap) {
    size_t udp_len = 8 + payload_len;
    size_t ip_len = 20 + udp_len;
    size_t total = 14 + ip_len;
    if (!out || out_cap < total) return 0;

    memcpy(out, dst_mac, 6);
    memcpy(out + 6, src_mac, 6);
    out[12] = 0x08; out[13] = 0x00;

    uint8_t *ip = out + 14;
    memset(ip, 0, 20);
    ip[0] = 0x45;
    ip[2] = (uint8_t)(ip_len >> 8); ip[3] = (uint8_t)(ip_len & 0xffu);
    ip[8] = 64; ip[9] = 17;
    memcpy(ip + 12, src_ip, 4);
    memcpy(ip + 16, dst_ip, 4);
    uint16_t ipck = fold_cksum(sum16(ip, 20));
    ip[10] = (uint8_t)(ipck >> 8); ip[11] = (uint8_t)(ipck & 0xffu);

    uint8_t *udp = ip + 20;
    udp[0] = (uint8_t)(port >> 8); udp[1] = (uint8_t)(port & 0xffu);
    udp[2] = (uint8_t)(port >> 8); udp[3] = (uint8_t)(port & 0xffu);
    udp[4] = (uint8_t)(udp_len >> 8); udp[5] = (uint8_t)(udp_len & 0xffu);
    udp[6] = 0; udp[7] = 0;
    if (payload && payload_len > 0 && udp + 8 != payload) memmove(udp + 8, payload, payload_len);

    uint32_t usum = sum16(src_ip, 4) + sum16(dst_ip, 4) + 17u + (uint32_t)udp_len + sum16(udp, udp_len);
    uint16_t uck = fold_cksum(usum);
    if (uck == 0) uck = 0xffffu;
    udp[6] = (uint8_t)(uck >> 8); udp[7] = (uint8_t)(uck & 0xffu);
    return total;
}

size_t civ_wrap_transport(const uint8_t host_ip[4], char kind,
                          const uint8_t *body, size_t body_len,
                          uint8_t *out, size_t out_cap) {
    if (!out || out_cap < 5 + body_len) return 0;
    ip_rev(host_ip, out);
    out[4] = (uint8_t)kind;
    if (body && body_len > 0) memcpy(out + 5, body, body_len);
    return 5 + body_len;
}

size_t civ_build_fireconn_body(const uint8_t host_ip[4], const char *name,
                               uint8_t *out, size_t out_cap) {
    const size_t total = 8 + 8 + 8 + 4 + 141; /* 169 bytes */
    if (!out || out_cap < total) return 0;
    static const uint8_t kConn[8] = {0x4E, 0x4E, 0x4F, 0x43, 0x65, 0x72, 0x69, 0x46};
    memset(out, 0, total);
    memcpy(out + 8, kConn, 8);
    ip_rev(host_ip, out + 16);

    const char *n = (name && name[0]) ? name : "autoloader";
    size_t nlen = strlen(n);
    if (nlen > 63) nlen = 63;

    uint8_t *intro = out + 28;
    put_u32le(intro, 0);
    memcpy(intro + 4, n, nlen);
    memcpy(intro + 4 + 64, n, nlen);
    put_u32le(intro + 4 + 128, 6);
    intro[4 + 132] = 0;
    put_u32le(intro + 4 + 133, 0);
    return total;
}

static size_t msg_hdr(uint8_t *out, uint32_t kind, uint32_t counter) {
    uint32_t h[7] = {kind, 1, 1, 0xFFFFFFFFu, 0xFFFFFFFFu, 1, counter};
    for (int i = 0; i < 7; i++) put_u32le(out + 4 * i, h[i]);
    return 28;
}

size_t civ_build_net_register_msg(uint32_t counter, uint8_t *out, size_t out_cap) {
    const size_t need = 28 + 4 + 5;
    if (!out || out_cap < need) return 0;
    size_t n = msg_hdr(out, 0x4B8u, counter);
    put_u32le(out + n, 5); n += 4;
    memcpy(out + n, "1.0.0", 5); n += 5;
    return n;
}

size_t civ_build_net_app_register_msg(uint32_t counter, uint32_t slot, uint8_t *out, size_t out_cap) {
    const size_t need = 28 + 4 + 1;
    if (!out || out_cap < need) return 0;
    size_t n = msg_hdr(out, 0x4B9u, counter);
    put_u32le(out + n, slot); n += 4;
    out[n++] = 0;
    return n;
}

size_t civ_build_net_snapshot_msg(uint32_t counter, uint8_t *out, size_t out_cap) {
    const size_t need = 28 + 4 + 1;
    if (!out || out_cap < need) return 0;
    size_t n = msg_hdr(out, 0x4E9u, counter);
    put_u32le(out + n, 0); n += 4;
    out[n++] = 1;
    return n;
}

size_t civ_build_net_chat_msg(uint32_t counter, uint32_t slot, const char *text,
                              uint8_t *out, size_t out_cap) {
    if (!text || !out) return 0;
    size_t tlen = strlen(text);
    size_t need = 28 + 4 + 4 + tlen + 4 + 4;
    if (out_cap < need) return 0;
    size_t n = msg_hdr(out, 0x3F3u, counter);
    put_u32le(out + n, slot); n += 4;
    put_u32le(out + n, (uint32_t)tlen); n += 4;
    memcpy(out + n, text, tlen); n += tlen;
    put_u32le(out + n, 0xFFFFFFFEu); n += 4;
    put_u32le(out + n, 0xFFFFFFFFu); n += 4;
    return n;
}

civ_game_rx_t civ_parse_game_rx(const uint8_t local_ip[4], const uint8_t *data, size_t len) {
    civ_game_rx_t res;
    memset(&res, 0, sizeof(res));
    if (!local_ip || !data || len < 5) return res;

    uint8_t want[4];
    ip_rev(local_ip, want);
    if (memcmp(data, want, 4) != 0) return res;

    char kind = (char)data[4];
    const uint8_t *body = data + 5;
    size_t blen = len - 5;

    if (kind == 'S') {
        if (blen == 1 && body[0] == 'P') res.kind = CIV_RX_PING;
        return res;
    }
    if (kind == 'R' && blen >= 8) {
        uint64_t seq = 0;
        for (int i = 0; i < 8; i++) seq |= (uint64_t)body[i] << (8 * i);
        res.kind = CIV_RX_RESEND;
        res.seq = seq;
        return res;
    }
    if (kind == 'V' && blen >= 8) {
        res.kind = CIV_RX_RESEND_LAST;
        return res;
    }
    if (kind != 'F' || blen < 8) return res;

    const uint8_t *msg = body + 8;
    size_t mlen = blen - 8;
    static const uint8_t kReply[8] = {0x59, 0x4c, 0x50, 0x52, 0x65, 0x72, 0x69, 0x46};
    if (mlen >= 8 && memcmp(msg, kReply, 8) == 0) {
        res.kind = CIV_RX_WELCOME;
        res.slot = (mlen >= 44) ? get_u32le(msg + 40) : 1u;
        return res;
    }
    if (mlen >= 28 && get_u32le(msg) == 0x4B0u) {
        res.kind = CIV_RX_WELCOME;
        res.slot = (mlen >= 44) ? get_u32le(msg + 40) : 1u;
        return res;
    }
    return res;
}

civ_inst_rx_t civ_parse_installer_rx(const uint8_t *data, size_t len) {
    civ_inst_rx_t res;
    memset(&res, 0, sizeof(res));
    if (!data || len == 0) return res;

    if (len >= 4 && memcmp(data, "I:OK", 4) == 0) {
        res.kind = CIV_INST_OK;
        return res;
    }
    if (len >= 5 && memcmp(data, "I:ERR", 5) == 0) {
        res.kind = CIV_INST_ERR;
        return res;
    }
    if (len == 1 && data[0] == 'D') {
        res.kind = CIV_INST_ALL_DONE;
        return res;
    }
    if (len > 1 && data[0] == 'L') {
        res.kind = CIV_INST_LOG;
        const uint8_t *p = data + 1;
        size_t n = len - 1;
        uint32_t seq = 0;
        size_t used = 0;
        while (used < n && used < 5 && p[used] >= '0' && p[used] <= '9') {
            seq = seq * 10u + (uint32_t)(p[used] - '0');
            used++;
        }
        const uint8_t *msg = p;
        size_t mlen = n;
        if (used > 0 && used < n && p[used] == ':') {
            res.has_seq = true;
            res.log_seq = (uint16_t)seq;
            msg = p + used + 1;
            mlen = n - used - 1;
        }
        if (mlen >= 2 && msg[1] == ':') {
            switch (msg[0]) {
                case 0x0e: res.log_level = "debug"; break;
                case 0x0f: res.log_level = "info"; break;
                case 0x10: res.log_level = "stage"; break;
                case 0x11: res.log_level = "ok"; break;
                case 0x12: res.log_level = "err"; break;
                default: break;
            }
            if (res.log_level) {
                msg += 2;
                mlen -= 2;
            }
        }
        res.log_text = msg;
        res.log_len = mlen;
        return res;
    }
    if (len >= 2 && (data[0] == 't' || data[0] == 'j')) {
        int idx = 0;
        for (size_t i = 1; i < len; i++) {
            if (data[i] < '0' || data[i] > '9') return res;
            if (idx > 100000) return res;
            idx = idx * 10 + (data[i] - '0');
        }
        res.kind = (data[0] == 't') ? CIV_INST_NAK_TPL : CIV_INST_NAK_JS;
        res.chunk_idx = idx;
        return res;
    }
    return res;
}
