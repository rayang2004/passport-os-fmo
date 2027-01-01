#include "perch_res_store.h"

#ifdef ESP_PLATFORM
#include "esp_log.h"
#include "esp_partition.h"
#include <string.h>

static const char *TAG = "perch_res";

#define PRCH_MAGIC_BYTES "PRCH"
#define PRCH_VERSION     1u
#define PRCH_HEADER_SIZE 16u
#define PRCH_ENTRY_SIZE  8u
#define PRCH_TABLE_SIZE  (PRCH_HEADER_SIZE + PERCH_RES_SLOT_COUNT * PRCH_ENTRY_SIZE)

typedef struct {
    uint32_t offset;
    uint32_t size;
} perch_res_entry_t;

static const esp_partition_t *s_part = NULL;
static perch_res_entry_t s_entries[PERCH_RES_SLOT_COUNT];
static uint32_t s_total_size = 0;
static bool s_ready = false;

static inline uint16_t rd16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

bool perch_res_init(void) {
    if (s_ready) return true;
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                      (esp_partition_subtype_t)0x40,
                                      "perch_res");
    if (!s_part) {
        ESP_LOGE(TAG, "perch_res partition not found");
        return false;
    }

    uint8_t tbl[PRCH_TABLE_SIZE];
    if (esp_partition_read(s_part, 0, tbl, sizeof(tbl)) != ESP_OK) {
        ESP_LOGE(TAG, "failed reading PRCH header");
        return false;
    }
    if (memcmp(tbl, PRCH_MAGIC_BYTES, 4) != 0 ||
        rd16(tbl + 4) != PRCH_VERSION ||
        rd16(tbl + 6) != PERCH_RES_SLOT_COUNT) {
        ESP_LOGE(TAG, "invalid PRCH header");
        return false;
    }
    uint32_t total = rd32(tbl + 8);
    if (total < PRCH_TABLE_SIZE || total > s_part->size) {
        ESP_LOGE(TAG, "invalid PRCH total size %u (part %u)",
                 (unsigned)total, (unsigned)s_part->size);
        return false;
    }
    for (uint8_t i = 0; i < PERCH_RES_SLOT_COUNT; ++i) {
        const uint8_t *e = tbl + PRCH_HEADER_SIZE + (size_t)i * PRCH_ENTRY_SIZE;
        uint32_t off = rd32(e);
        uint32_t sz = rd32(e + 4);
        if (off < PRCH_TABLE_SIZE || sz == 0 || off > total || sz > total - off) {
            ESP_LOGE(TAG, "invalid PRCH slot %u off=%u sz=%u", i, (unsigned)off, (unsigned)sz);
            return false;
        }
        s_entries[i].offset = off;
        s_entries[i].size = sz;
    }
    s_total_size = total;
    s_ready = true;
    ESP_LOGI(TAG, "perch_res ready: %u bytes in %u slots",
             (unsigned)s_total_size, (unsigned)PERCH_RES_SLOT_COUNT);
    return true;
}

uint32_t perch_res_size(uint8_t slot) {
    if (!s_ready && !perch_res_init()) return 0;
    if (slot >= PERCH_RES_SLOT_COUNT) return 0;
    return s_entries[slot].size;
}

bool perch_res_read(uint8_t slot, uint32_t offset, void *dst, size_t len) {
    if (!dst || len == 0) return false;
    if (!s_ready && !perch_res_init()) return false;
    if (slot >= PERCH_RES_SLOT_COUNT) return false;
    const perch_res_entry_t *e = &s_entries[slot];
    if (offset > e->size || len > e->size - offset) return false;
    return esp_partition_read(s_part, e->offset + offset, dst, len) == ESP_OK;
}
#else
bool perch_res_init(void) { return false; }
uint32_t perch_res_size(uint8_t slot) { (void)slot; return 0; }
bool perch_res_read(uint8_t slot, uint32_t offset, void *dst, size_t len) {
    (void)slot; (void)offset; (void)dst; (void)len; return false;
}
#endif
