#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PERCH_RES_SLOT_ART_BASE 0
#define PERCH_RES_SLOT_BED_BASE 6
#define PERCH_RES_SLOT_COUNT    12

bool perch_res_init(void);
uint32_t perch_res_size(uint8_t slot);
bool perch_res_read(uint8_t slot, uint32_t offset, void *dst, size_t len);

#ifdef __cplusplus
}
#endif
