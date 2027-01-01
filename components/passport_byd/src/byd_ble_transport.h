#pragma once

#include "byd_key_store.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BYD_ACT_UNLOCK = 0,
    BYD_ACT_LOCK,
    BYD_ACT_READ_LOCK,
    BYD_ACT_AC_ON,
    BYD_ACT_CLOSE_WIN,
    BYD_ACT_POWER_OFF,
    BYD_ACT_COUNT
} byd_action_t;

typedef struct {
    bool ble_ready;
    bool busy;
    byd_family_t active_family;   /* AUTO if no key configured */
    bool legacy_configured;
    bool dk_configured;
    char masked_mac[18];
    int lock_state;               /* -1 unknown, 0 unlocked, 1 locked */
    int64_t rtt_ms;
    char stage[24];
    char status_text[64];
    bool last_ok;
} byd_snapshot_t;

bool byd_ble_enter(void);
void byd_ble_exit(void);
bool byd_ble_request_action(byd_action_t action);
void byd_ble_cancel(void);
void byd_ble_get_snapshot(byd_snapshot_t *out);
void byd_ble_refresh_store(void);

#ifdef __cplusplus
}
#endif
