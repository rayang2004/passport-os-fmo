// 22.05 kHz fixed-point Mindlin-Laje physical syrinx bird-call synthesizer.
// Ported from emwstudio/esp32-perch (Lyrebird syrinx.cpp) to pure 32/64-bit
// integer fixed-point for ESP32-C3 (single-core RISC-V, no hardware FPU).
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "perch_bird_data.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PERCH_SAMPLE_RATE 24000
#define PERCH_MAX_VOICES 3
#define PERCH_CTRL_SAMPLES 32

// Per-note voicing parameters (all fixed-point):
//   pitch_mul_q12 : 4096 == 1.0x pitch
//   dur_scale_q8  : 256  == 1.0x duration
//   level_q8      : 256  == 1.0x level
//   am_scale_q8   : 256  == 1.0x AM rate
//   vib_scale_q8  : 256  == 1.0x vibrato rate
//   harm_scale_q8 : 256  == 1.0x harmonic gain
//   gain_q8       : 256  == 1.0x note gain (distance loudness)
typedef struct {
    uint16_t pitch_mul_q12;
    uint16_t dur_scale_q8;
    uint16_t level_q8;
    uint16_t am_scale_q8;
    uint16_t vib_scale_q8;
    uint16_t harm_scale_q8;
    uint16_t gain_q8;
    uint8_t tag;
} perch_voicing_t;

// Lock-free snapshot of an active voice for UI visualization.
typedef struct {
    uint16_t f0_hz;
    uint8_t env_q8;  // 0..255
    uint8_t tag;
} perch_voice_info_t;

void perch_synth_init(void);
void perch_synth_panic(void);

// Trigger a syllable on a free voice. Returns false if all voices are busy.
bool perch_synth_note(uint16_t species_idx, uint8_t syllable_idx, const perch_voicing_t *v);

// Render `n` mono 16-bit PCM samples at 22,050 Hz into `out`.
void perch_synth_render(int16_t *out, int n);

int perch_synth_active_voices(void);
uint8_t perch_synth_last_level(void);  // 0..255 decaying peak for UI meter
int perch_synth_snapshot(perch_voice_info_t *out, int max_voices);

#ifdef __cplusplus
}
#endif
