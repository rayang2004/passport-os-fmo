// Seamless 24 kHz mono Opus ambient bed player (.pamb) for Passport OS Perch.
// Uses caller-provided storage (e.g. audio_workspace::aux()) for libopus decoder
// state — zero heap allocation during playback.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PERCH_AMBIENT_FRAME_SAMPLES 480  // 20 ms @ 24,000 Hz

typedef enum {
    PERCH_BED_NONE = -1,
    PERCH_BED_RAIN = 0,
    PERCH_BED_OCEAN = 1,
    PERCH_BED_WIND = 2,
    PERCH_BED_STREAM = 3,
    PERCH_BED_BIRDS = 4,
    PERCH_BED_FIRE = 5,
    PERCH_BED_COUNT = 6,
} perch_ambient_bed_t;

// Initialize Opus decoder inside caller-supplied aligned buffer (`storage`, `storage_bytes`).
// Returns false if buffer is too small or Opus init fails.
bool perch_ambient_init(void *storage, size_t storage_bytes);

// Select which embedded .pamb bed to play (PERCH_BED_NONE disables bed).
bool perch_ambient_select(perch_ambient_bed_t bed);
perch_ambient_bed_t perch_ambient_current(void);

// Decode one 20 ms (480-sample) 24 kHz mono PCM frame into `out`.
// Automatically wraps around seamlessly at end of loop.
// Returns true if audio was decoded, false (and zeros `out`) if bed is NONE or error.
bool perch_ambient_decode_frame(int16_t out[PERCH_AMBIENT_FRAME_SAMPLES]);

// Metadata for UI display
const char *perch_ambient_name_zh(perch_ambient_bed_t bed);
const char *perch_ambient_name_en(perch_ambient_bed_t bed);

// Validate a .pamb buffer header and frame table (also used by host unit tests).
bool perch_ambient_validate_pamb(const uint8_t *data, size_t len, uint32_t *out_frames);

#ifdef __cplusplus
}
#endif
