// Packed Mindlin-Laje offline calibration tables for fixed-point syrinx synth.
// Derived from emwstudio/esp32-perch/include/calibration.h (Lyrebird, CC BY-NC-SA 4.0).
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PERCH_CAL_PRESSURE_LEN 29   // 0.00 .. 1.40, step 0.05 (Q12 step = 205)
#define PERCH_CAL_INV_F0_LEN   192  // geometric grid 906.48 .. 15754.58 Hz
#define PERCH_CAL_BETA_LEN     206  // 0.15..1.00 (0.01), 1.00..4.00 (0.05), 4.00..16.0 (0.20)

// Q11 beta bounds (1.0 == 2048): 0.15 -> 307, 16.0 -> 32768
#define PERCH_CAL_BETA_MIN_Q11 307u
#define PERCH_CAL_BETA_MAX_Q11 32768u

extern const uint16_t g_perch_cal_inv_f0_hz[PERCH_CAL_INV_F0_LEN];
extern const uint16_t g_perch_cal_beta_q11[PERCH_CAL_BETA_LEN];
extern const uint16_t g_perch_cal_inv_beta_q11[PERCH_CAL_PRESSURE_LEN][PERCH_CAL_INV_F0_LEN];
extern const uint16_t g_perch_cal_amp_pp_q12[PERCH_CAL_PRESSURE_LEN][PERCH_CAL_BETA_LEN];

#ifdef __cplusplus
}
#endif
