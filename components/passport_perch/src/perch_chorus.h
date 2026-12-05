// Ambient bird chorus & solo scheduler for Passport OS Perch plugin.
// Ported from emwstudio/esp32-perch (Lyrebird chorus.cpp):
//   slot 0                : ALL BIRDS (rolling 12-species sample, 2 birds each)
//   slot 1..SPECIES_COUNT : single species (4-bird chorus or solo mode)
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PERCH_MODE_CHORUS = 0,
    PERCH_MODE_SOLO = 1,
} perch_chorus_mode_t;

void perch_chorus_init(uint32_t now_ms, uint32_t seed);
void perch_chorus_tick(uint32_t now_ms);

void perch_chorus_set_slot(int slot, uint32_t now_ms);
int perch_chorus_slot(void);
int perch_chorus_slot_count(void);
bool perch_chorus_all_birds(void);
int perch_chorus_species(void);  // -1 on slot 0, else 0..PERCH_SPECIES_COUNT-1

const char *perch_chorus_label_zh(void);
const char *perch_chorus_label_en(void);

void perch_chorus_set_mode(perch_chorus_mode_t mode, uint32_t now_ms);
perch_chorus_mode_t perch_chorus_mode(void);

void perch_chorus_set_enabled(bool on, uint32_t now_ms);
bool perch_chorus_enabled(void);

// Returns the species index for a voice tag, or -1 if unknown.
int perch_chorus_species_for_tag(uint8_t tag);

// Returns the most recently triggered species index (useful for ALL BIRDS display), or -1.
int perch_chorus_last_species(void);

#ifdef __cplusplus
}
#endif
