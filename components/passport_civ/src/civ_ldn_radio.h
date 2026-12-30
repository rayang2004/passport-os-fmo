#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "civ_blob_store.h"
#include "civ_nhole.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CIV_UI_IDLE = 0,
    CIV_UI_NHOLE = 1,
    CIV_UI_SCANNING = 2,
    CIV_UI_ASSOCIATING = 3,
    CIV_UI_AUTHENTICATING = 4,
    CIV_UI_SENDING_CHAT = 5,
    CIV_UI_STREAMING = 6,
    CIV_UI_REPAIRING = 7,
    CIV_UI_DONE = 8,
    CIV_UI_ERROR = 9,
    CIV_UI_NO_KEYS = 10,
    CIV_UI_VERIFYING = 11,
} civ_ui_state_t;

#define CIV_LOG_RING_LINES 24
#define CIV_LOG_LINE_LEN 64

typedef struct {
    civ_ui_state_t state;
    bool keys_ready;
    uint32_t keys_crc;
    bool assets_verified;
    bool locked;               /* true once lobby joined; abort/exit ignored */
    uint32_t total_chunks;
    uint32_t sent_chunks;
    uint32_t nak_count;
    uint32_t chat_sent;
    uint32_t chat_total;
    uint32_t log_seq_total;
    uint32_t log_write_idx;
    civ_nhole_counters_t nhole;
    civ_blob_info_t tpl_info;
    civ_blob_info_t apply_info;
    char status_line[64];
    char logs[CIV_LOG_RING_LINES][CIV_LOG_LINE_LEN];
} civ_runtime_snapshot_t;

bool civ_ldn_enter(void);
void civ_ldn_exit(void);
bool civ_ldn_trigger_or_cancel(void);
bool civ_ldn_is_locked(void);
void civ_ldn_get_snapshot(civ_runtime_snapshot_t *out);
void civ_ldn_refresh_assets_info(void);

#ifdef __cplusplus
}
#endif
