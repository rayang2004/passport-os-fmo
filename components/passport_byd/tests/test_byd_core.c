#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "ble_vehicle.h"
#include "byd_ble_dk_codec.h"
#include "byd_key_store.h"
#include "byd_legacy_crypto.h"
#include "byd_legacy_frames.h"

int main(void) {
    /* 1. Legacy crypto self-test */
    assert(byd_legacy_selftest());

    /* 2. Key store helpers */
    uint8_t mac[6] = {0};
    assert(byd_parse_mac_le("AA:BB:CC:DD:EE:11", mac));
    assert(mac[5] == 0xAA && mac[0] == 0x11);
    char fmt[18] = {0};
    byd_format_mac_le(mac, fmt);
    assert(strcmp(fmt, "AA:BB:CC:DD:EE:11") == 0);
    byd_format_mac_masked(mac, fmt);
    assert(strcmp(fmt, "AA:BB:**:**:EE:11") == 0);

    uint8_t uid[11] = {0};
    assert(byd_parse_uid11("13800138000", uid));
    assert(!byd_parse_uid11("1380013800A", uid));
    assert(!byd_parse_uid11("12345", uid));

    uint8_t pwd[14] = {0};
    size_t plen = 0;
    assert(byd_parse_hex("00112233445566778899aabbccdd", pwd, 14, &plen));
    assert(plen == 14 && pwd[0] == 0x00 && pwd[13] == 0xDD);

    byd_store_blob_t blob;
    memset(&blob, 0, sizeof(blob));
    assert(byd_resolve_family(&blob) == BYD_FAM_AUTO);
    blob.legacy.configured = 1;
    assert(byd_resolve_family(&blob) == BYD_FAM_LEGACY);
    blob.dk.configured = 1;
    blob.dk.dk_len = 16;
    assert(byd_resolve_family(&blob) == BYD_FAM_DK);
    blob.family = BYD_FAM_LEGACY;
    assert(byd_resolve_family(&blob) == BYD_FAM_LEGACY);

    /* 3. Legacy frame build */
    uint8_t seed[16];
    byd_legacy_derive_seed(0x1234, seed);
    uint8_t frame[20];
    byd_build_uid_frame(uid, seed, frame);
    assert(frame[0] == 0x21 || frame[0] != 0);
    byd_build_ctrl_frame(0x05, 1, uid, pwd, seed, frame);
    assert(frame[0] == 0x5b && frame[1] == 0xb5);

    /* 4. DK session derive + frame build */
    byd_dk_session_t sess;
    memset(&sess, 0, sizeof(sess));
    uint8_t dk_key[16];
    for (int i = 0; i < 16; ++i) dk_key[i] = (uint8_t)(i + 1);
    assert(byd_dk_derive(&sess, dk_key, sizeof(dk_key)));
    assert(byd_dk_auth_frame(&sess, frame));
    assert(byd_dk_control_frame(&sess, 0x07, frame));
    assert(byd_dk_subscribe_status(&sess, CAR_LOCK, frame));

    /* 5. Lock-state verification state machine */
    ble_vehicle_begin(42, false, 1000);
    uint8_t rpt_lock[15] = {CAR_LOCK, 0x00, 0x00, 0x01};
    rpt_lock[14] = 0;
    assert(ble_vehicle_feed(42, rpt_lock, 15, 1100));
    assert(ble_vehicle_feed(42, rpt_lock, 15, 1300));
    car_view_t cv;
    ble_vehicle_view(&cv);
    assert(ble_vehicle_check(&cv, 42, true, 1000, 1400) == CAR_MATCH);
    assert(ble_vehicle_check(&cv, 42, false, 1000, 1400) == CAR_OPPOSITE);

    printf("test_byd_core: PASS\n");
    return 0;
}
