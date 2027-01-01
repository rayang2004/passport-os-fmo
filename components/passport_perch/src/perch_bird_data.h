// Compact packed bird-song corpus for Passport OS Perch plugin (ESP32-C3).
// Derived from emwstudio/esp32-perch (Lyrebird inventory, CC BY-NC-SA 4.0;
// IOC World Bird List multilingual names, CC BY 3.0 / CC BY 4.0).
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PERCH_SPECIES_COUNT 2423

// Packed contour breakpoint (3 bytes):
//   hz   : frequency in Hz (0..10454)
//   t_q8 : normalized syllable time in [0..255] representing [0.0..1.0]
typedef struct __attribute__((packed)) {
    uint16_t hz;
    uint8_t t_q8;
} perch_contour_pt_t;

// Packed syllable descriptor (12 bytes, naturally 2-byte aligned):
//   flags bits:
//     [1:0] timbre    (0=pure, 1=reed, 2=buzz)
//     [2]   hold      (1=sustain instead of exponential decay)
//     [3]   two       (1=detuned second syringeal side +7 cents)
//     [7:4] n_contour (number of contour points, 2..9)
typedef struct {
    uint16_t contour_off;
    uint16_t dur_ms;
    uint8_t level_q7;      // 128 == 1.0
    uint8_t flags;
    uint8_t attack_ms;     // 0 == synth default (8 ms)
    uint8_t harmonic_q8;   // 0..255 == 0.0..1.0
    uint8_t am_hz;         // 0..180 Hz
    uint8_t am_depth_q8;   // 0..255 == 0.0..1.0
    uint8_t vib_rate_q2;   // 0.25 Hz step (0..150 -> 0..37.5 Hz)
    uint8_t vib_depth_q8;  // 0..255 == 0.0..1.0
} perch_syllable_t;

static inline uint8_t perch_syl_timbre(const perch_syllable_t *s) { return s->flags & 0x03u; }
static inline uint8_t perch_syl_hold(const perch_syllable_t *s) { return (s->flags >> 2) & 0x01u; }
static inline uint8_t perch_syl_two(const perch_syllable_t *s) { return (s->flags >> 3) & 0x01u; }
static inline uint8_t perch_syl_n_contour(const perch_syllable_t *s) { return (s->flags >> 4) & 0x0Fu; }

// One note in a song sequence (2 bytes):
//   syl_idx : index into species' syllables
//   gap_4ms : inter-syllable gap after this note in 4 ms units (0 for last note)
typedef struct {
    uint8_t syl_idx;
    uint8_t gap_4ms;
} perch_song_note_t;

// Song descriptor (4 bytes):
typedef struct {
    uint16_t note_off;
    uint8_t n_notes;
    uint8_t reserved;
} perch_song_t;

// Species descriptor (12 bytes):
typedef struct {
    uint16_t syl_off;
    uint16_t song_off;
    uint16_t zh_off;
    uint16_t en_off;
    uint8_t n_syllables;
    uint8_t n_songs;
    uint16_t reserved;
} perch_species_t;

extern const perch_contour_pt_t g_perch_contours[];
extern const uint32_t g_perch_contour_count;

extern const perch_syllable_t g_perch_syllables[];
extern const uint32_t g_perch_syllable_count;

extern const perch_song_note_t g_perch_song_notes[];
extern const uint32_t g_perch_song_note_count;

extern const perch_song_t g_perch_songs[];
extern const uint32_t g_perch_song_count;

extern const perch_species_t g_perch_species[PERCH_SPECIES_COUNT];
extern const char g_perch_names_zh[];
extern const char g_perch_names_en[];

static inline const char *perch_species_name_zh(uint16_t idx) {
    if (idx >= PERCH_SPECIES_COUNT) return "";
    return g_perch_names_zh + g_perch_species[idx].zh_off;
}

static inline const char *perch_species_name_en(uint16_t idx) {
    if (idx >= PERCH_SPECIES_COUNT) return "";
    return g_perch_names_en + g_perch_species[idx].en_off;
}

#ifdef __cplusplus
}
#endif
