#include "perch_synth.h"
#include "perch_calibration.h"

#include <math.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
#define SYNTH_LOCK() portENTER_CRITICAL(&s_mux)
#define SYNTH_UNLOCK() portEXIT_CRITICAL(&s_mux)
#else
#define SYNTH_LOCK() ((void)0)
#define SYNTH_UNLOCK() ((void)0)
#endif

namespace {

// Mindlin-Laje constants matching emwstudio/esp32-perch syrinx.cpp
constexpr float kCalGamma = 24000.0f;
constexpr float kPhiAtBetaOne = 0.17061f;
// Timbre classes: gain in Q8 (1.0, 1.25, 1.75) and Q in Q4 (9.0, 5.0, 3.0)
constexpr uint16_t kTimbreGainQ8[3] = {256u, 320u, 448u};
constexpr uint32_t kTimbreQ_Q4[3] = {144u, 80u, 48u};
// 180 Hz one-pole HP @ 24000 Hz: exp(-2*pi*180/24000) = 0.9540 -> 31260 / 32768
constexpr int32_t kDcCoeffQ15 = 31260;
// 11 kHz one-pole LP @ 24000 Hz: 1 - exp(-2*pi*11000/24000) = 0.9438 -> 30928 / 32768
constexpr int32_t kLpCoeffQ15 = 30928;
// SOURCE_GAIN (0.35) * 32768 = 11469
constexpr int32_t kSourceGainQ15 = 11469;

// 256-entry Q15 sine lookup table
constexpr int16_t kSinQ15[256] = {
        0,   804,  1608,  2410,  3212,  4011,  4808,  5602,
     6393,  7179,  7962,  8739,  9512, 10278, 11039, 11793,
    12539, 13279, 14010, 14732, 15446, 16151, 16846, 17530,
    18204, 18868, 19519, 20159, 20787, 21403, 22005, 22594,
    23170, 23731, 24279, 24811, 25329, 25832, 26319, 26790,
    27245, 27683, 28105, 28510, 28898, 29268, 29621, 29956,
    30273, 30571, 30852, 31113, 31356, 31580, 31785, 31971,
    32137, 32285, 32412, 32521, 32609, 32678, 32728, 32757,
    32767, 32757, 32728, 32678, 32609, 32521, 32412, 32285,
    32137, 31971, 31785, 31580, 31356, 31113, 30852, 30571,
    30273, 29956, 29621, 29268, 28898, 28510, 28105, 27683,
    27245, 26790, 26319, 25832, 25329, 24811, 24279, 23731,
    23170, 22594, 22005, 21403, 20787, 20159, 19519, 18868,
    18204, 17530, 16846, 16151, 15446, 14732, 14010, 13279,
    12539, 11793, 11039, 10278,  9512,  8739,  7962,  7179,
     6393,  5602,  4808,  4011,  3212,  2410,  1608,   804,
        0,  -804, -1608, -2410, -3212, -4011, -4808, -5602,
    -6393, -7179, -7962, -8739, -9512,-10278,-11039,-11793,
   -12539,-13279,-14010,-14732,-15446,-16151,-16846,-17530,
   -18204,-18868,-19519,-20159,-20787,-21403,-22005,-22594,
   -23170,-23731,-24279,-24811,-25329,-25832,-26319,-26790,
   -27245,-27683,-28105,-28510,-28898,-29268,-29621,-29956,
   -30273,-30571,-30852,-31113,-31356,-31580,-31785,-31971,
   -32137,-32285,-32412,-32521,-32609,-32678,-32728,-32757,
   -32767,-32757,-32728,-32678,-32609,-32521,-32412,-32285,
   -32137,-31971,-31785,-31580,-31356,-31113,-30852,-30571,
   -30273,-29956,-29621,-29268,-28898,-28510,-28105,-27683,
   -27245,-26790,-26319,-25832,-25329,-24811,-24279,-23731,
   -23170,-22594,-22005,-21403,-20787,-20159,-19519,-18868,
   -18204,-17530,-16846,-16151,-15446,-14732,-14010,-13279,
   -12539,-11793,-11039,-10278, -9512, -8739, -7962, -7179,
    -6393, -5602, -4808, -4011, -3212, -2410, -1608,  -804,
};

inline int16_t sin_q15(uint32_t phase) {
    uint32_t idx = phase >> 24;
    uint32_t frac = (phase >> 16) & 0xFFu;
    int32_t a = kSinQ15[idx];
    int32_t b = kSinQ15[(idx + 1u) & 0xFFu];
    return static_cast<int16_t>(a + (((b - a) * static_cast<int32_t>(frac)) >> 8));
}

inline int16_t cos_q15(uint32_t phase) {
    return sin_q15(phase + 0x40000000u);
}

// 2^32 / 24000 = 178956.9707
inline uint32_t hz_to_phase_inc(uint32_t hz) {
    return hz * 178957u;
}

inline int16_t sat16(int32_t x) {
    if (x > 32767) return 32767;
    if (x < -32768) return -32768;
    return static_cast<int16_t>(x);
}

// Smooth tanh-like soft-clip matching syrinx.cpp MIX_DRIVE=1.28, MIX_TRIM=0.95
inline int16_t soft_clip_q15(int32_t x) {
    // 1.28x drive
    int32_t d = x + ((x * 72) >> 8);
    int32_t ad = d < 0 ? -d : d;
    if (ad <= 12288) return static_cast<int16_t>((d * 243) >> 8);
    // Smooth rational saturation approaching 0.95 * 32767 = 31128
    int64_t num = static_cast<int64_t>(d) * 31128;
    int64_t den = 32768 + ((static_cast<int64_t>(ad) * 24) >> 5);
    return sat16(static_cast<int32_t>(num / den));
}

// High-precision Q20 bandpass biquad (b1 = 0, b2 = -b0) for Q up to 9.0.
struct BiquadQ20 {
    int32_t b0 = 1048576;
    int32_t a1 = 0;
    int32_t a2 = 0;
    int32_t x1 = 0, x2 = 0;
    int32_t y1 = 0, y2 = 0;

    void reset() {
        b0 = 1048576;
        a1 = a2 = 0;
        x1 = x2 = y1 = y2 = 0;
    }

    void set_bandpass(uint32_t freq_hz, uint32_t q_q4) {
        if (freq_hz < 80u) freq_hz = 80u;
        if (freq_hz > 9900u) freq_hz = 9900u;  // 0.45 * 22050
        if (q_q4 < 8u) q_q4 = 8u;
        uint32_t w0 = hz_to_phase_inc(freq_hz);
        int32_t s = sin_q15(w0);
        int32_t c = cos_q15(w0);
        if (s < 32) s = 32;
        // alpha_q15 = s / (2 * Q) = (s * 8) / q_q4
        int64_t alpha = (static_cast<int64_t>(s) * 8) / static_cast<int64_t>(q_q4);
        int64_t a0 = 32768 + alpha;
        b0 = static_cast<int32_t>((alpha * 1048576) / a0);
        a1 = static_cast<int32_t>(((-2 * static_cast<int64_t>(c)) * 1048576) / a0);
        a2 = static_cast<int32_t>(((32768 - alpha) * 1048576) / a0);
    }

    inline int32_t process(int32_t x) {
        int64_t acc = static_cast<int64_t>(b0) * (x - x2)
                    - static_cast<int64_t>(a1) * y1
                    - static_cast<int64_t>(a2) * y2;
        int32_t y = static_cast<int32_t>(acc >> 20);
        if (y > 98304) y = 98304;
        else if (y < -98304) y = -98304;
        x2 = x1;
        x1 = x;
        y2 = y1;
        y1 = y;
        return y;
    }
};

// Pressure row + Q8 fraction on uniform 0.00..1.40 step 0.05 grid (Q12: 0..5734).
inline int pressure_row(int32_t pressure_q12, int32_t &p_frac_q8) {
    // p_scaled = pressure * 20 in Q12
    int32_t ps = pressure_q12 * 20;
    int pi = ps >> 12;
    if (pi < 0) {
        p_frac_q8 = 0;
        return 0;
    }
    if (pi >= PERCH_CAL_PRESSURE_LEN - 1) {
        p_frac_q8 = 256;
        return PERCH_CAL_PRESSURE_LEN - 2;
    }
    p_frac_q8 = (ps & 0xFFF) >> 4;
    return pi;
}

// Integer bilinear lookup for beta (returns Q12, 1.0 == 4096).
inline int32_t beta_for_f0_q12(uint32_t target_f0_hz, int32_t pressure_q12, uint32_t gamma_k_q12) {
    uint32_t f0 = static_cast<uint32_t>((static_cast<uint64_t>(target_f0_hz) * gamma_k_q12) >> 12);
    int32_t p_frac_q8 = 0;
    int pi = pressure_row(pressure_q12, p_frac_q8);

    uint32_t f_min = g_perch_cal_inv_f0_hz[0];
    uint32_t f_max = g_perch_cal_inv_f0_hz[PERCH_CAL_INV_F0_LEN - 1];
    if (f0 < f_min) f0 = f_min;
    if (f0 > f_max) f0 = f_max;

    // 8-step binary search on 192 sorted uint16_t entries
    int lo = 0;
    int hi = PERCH_CAL_INV_F0_LEN - 1;
    while (lo + 1 < hi) {
        int mid = (lo + hi) >> 1;
        if (g_perch_cal_inv_f0_hz[mid] <= f0) lo = mid;
        else hi = mid;
    }

    uint32_t f_lo = g_perch_cal_inv_f0_hz[lo];
    uint32_t f_hi = g_perch_cal_inv_f0_hz[hi];
    uint32_t span = f_hi > f_lo ? (f_hi - f_lo) : 1u;
    int32_t f_frac_q8 = static_cast<int32_t>(((f0 - f_lo) * 256u) / span);

    const uint16_t *rowA = g_perch_cal_inv_beta_q11[pi];
    const uint16_t *rowB = g_perch_cal_inv_beta_q11[pi + 1];
    int32_t a = rowA[lo] + (((static_cast<int32_t>(rowA[hi]) - rowA[lo]) * f_frac_q8) >> 8);
    int32_t b = rowB[lo] + (((static_cast<int32_t>(rowB[hi]) - rowB[lo]) * f_frac_q8) >> 8);
    int32_t beta_q11 = a + (((b - a) * p_frac_q8) >> 8);
    if (beta_q11 < static_cast<int32_t>(PERCH_CAL_BETA_MIN_Q11)) beta_q11 = PERCH_CAL_BETA_MIN_Q11;
    if (beta_q11 > static_cast<int32_t>(PERCH_CAL_BETA_MAX_Q11)) beta_q11 = PERCH_CAL_BETA_MAX_Q11;
    return beta_q11 << 1;  // Q11 -> Q12
}

// Integer O(1) bilinear lookup for peak-to-peak swing ampPP (returns Q12).
inline int32_t amp_pp_q12(int32_t alpha_q12, int32_t beta_q12, int32_t pressure_q12) {
    int32_t p_frac_q8 = 0;
    int pi = pressure_row(pressure_q12, p_frac_q8);

    int32_t beta_q11 = beta_q12 >> 1;
    int bi;
    if (beta_q11 < 2048) {
        bi = ((beta_q11 - 307) * 100) >> 11;
    } else if (beta_q11 < 8192) {
        bi = 85 + (((beta_q11 - 2048) * 20) >> 11);
    } else {
        bi = 145 + (((beta_q11 - 8192) * 5) >> 11);
    }
    if (bi < 0) bi = 0;
    else if (bi > PERCH_CAL_BETA_LEN - 2) bi = PERCH_CAL_BETA_LEN - 2;
    // Nudge 1 step for rounding boundary
    if (bi < PERCH_CAL_BETA_LEN - 2 && g_perch_cal_beta_q11[bi + 1] <= beta_q11) ++bi;
    else if (bi > 0 && g_perch_cal_beta_q11[bi] > beta_q11) --bi;

    int32_t b_lo = g_perch_cal_beta_q11[bi];
    int32_t b_hi = g_perch_cal_beta_q11[bi + 1];
    int32_t b_span = b_hi > b_lo ? (b_hi - b_lo) : 1;
    int32_t b_frac_q8 = ((beta_q11 - b_lo) * 256) / b_span;
    if (b_frac_q8 < 0) b_frac_q8 = 0;
    else if (b_frac_q8 > 256) b_frac_q8 = 256;

    const uint16_t *rowA = g_perch_cal_amp_pp_q12[pi];
    const uint16_t *rowB = g_perch_cal_amp_pp_q12[pi + 1];
    int32_t a = rowA[bi] + (((static_cast<int32_t>(rowA[bi + 1]) - rowA[bi]) * b_frac_q8) >> 8);
    int32_t b = rowB[bi] + (((static_cast<int32_t>(rowB[bi + 1]) - rowB[bi]) * b_frac_q8) >> 8);
    int32_t amp = a + (((b - a) * p_frac_q8) >> 8);
    if (amp > 205) return amp;
    return 2048 + ((alpha_q12 * 17) / 5) + ((beta_q12 * 159) >> 8);
}

// Dimensionless Mindlin-Laje Euler integrator in pure 32-bit Q12 integer math.
// w = y / gamma, h = gamma * dt <= 0.06.
inline int32_t step_osc_q12(int32_t &x, int32_t &w, int32_t alpha_q12, int32_t beta_q12,
                            int32_t h_q12, int oversample, int32_t amp_q12,
                            int32_t &src_hp_x, int32_t &src_hp_y) {
    int32_t lx = x;
    int32_t lw = w;
    for (int s = 0; s < oversample; ++s) {
        int32_t x2 = (lx * lx) >> 12;
        int32_t x3 = (x2 * lx) >> 12;
        int32_t bx = (beta_q12 * lx) >> 12;
        int32_t damp = ((lx + x2) * lw) >> 12;
        int32_t dw = -alpha_q12 - bx + x2 - x3 - damp;
        lx += (lw * h_q12) >> 12;
        lw += (dw * h_q12) >> 12;
    }
    if (lx > 32768 || lx < -32768 || lw > 65536 || lw < -65536) {
        lx = 1;
        lw = 0;
    }
    x = lx;
    w = lw;

    int32_t source = (lw * kSourceGainQ15) / (amp_q12 > 205 ? amp_q12 : 205);
    int32_t hp = source - src_hp_x + ((src_hp_y * kDcCoeffQ15) >> 15);
    src_hp_x = source;
    src_hp_y = hp;
    return hp;
}

struct Voice {
    volatile bool active = false;
    uint16_t contour_off = 0;
    uint8_t n_contour = 0;
    uint8_t timbre = 0;
    uint8_t hold = 0;
    uint8_t two = 0;
    uint8_t tag = 0;

    uint16_t pitch_mul_q12 = 4096;
    uint16_t level_q8 = 256;    // syl.level * voicing.levelScale (clamped <= 256)
    uint16_t gain_q8 = 256;     // voicing.gain (distance loudness)
    uint16_t harm_q8 = 0;

    int32_t pos = 0;
    int32_t dur_samples = 0;    // envN + 20ms tail
    int32_t env_n = 0;
    int32_t atk_samples = 176;
    int32_t hold_samples = 0;
    int32_t rel_start = 0;
    int32_t rel_samples = 132;  // 6 ms @ 22050 Hz

    int32_t env_q15 = 0;
    int32_t atk_inc_q15 = 186;
    int32_t rel_dec_q15 = 248;
    int32_t decay_mul_q15 = 32700;

    // Mindlin-Laje oscillator state (up to 2 syringeal sides)
    uint32_t gamma_k_q12 = 4096;
    int32_t h_q12 = 200;
    int oversample = 16;
    int32_t x[2] = {1, 1};
    int32_t w[2] = {0, 0};
    int32_t src_hp_x[2] = {0, 0};
    int32_t src_hp_y[2] = {0, 0};

    // Pitch ramp across 32-sample control block (Hz in Q8)
    uint32_t f0_q8 = 2000u << 8;
    int32_t f0_step_q8 = 0;
    uint16_t f0_hz = 2000;

    // Vibrato (control rate = 22050 / 32 ≈ 689 Hz)
    uint32_t vib_phase = 0;
    uint32_t vib_inc = 0;
    uint16_t vib_depth_q8 = 0;

    // AM (sample rate = 22050 Hz, modulates syrinx pressure)
    uint32_t am_phase = 0;
    uint32_t am_inc = 0;
    uint16_t am_depth_q8 = 0;

    // Vocal-tract bandpass filters + output DC/LP
    BiquadQ20 tract[2];
    BiquadQ20 tract_harm[2];
    int32_t dc_x = 0;
    int32_t dc_y = 0;
    int32_t lp_y = 0;
};

Voice s_voices[PERCH_MAX_VOICES];
volatile uint8_t s_last_level = 0;

uint32_t contour_hz_at(const Voice &v, uint32_t u_q8) {
    if (v.n_contour == 0) return 2000u;
    const perch_contour_pt_t *pts = g_perch_contours + v.contour_off;
    if (u_q8 <= pts[0].t_q8) return pts[0].hz;
    if (u_q8 >= pts[v.n_contour - 1].t_q8) return pts[v.n_contour - 1].hz;
    for (uint8_t i = 0; i + 1 < v.n_contour; ++i) {
        if (u_q8 <= pts[i + 1].t_q8) {
            uint32_t t0 = pts[i].t_q8;
            uint32_t t1 = pts[i + 1].t_q8;
            uint32_t span = (t1 > t0) ? (t1 - t0) : 1u;
            int32_t hz0 = pts[i].hz;
            int32_t hz1 = pts[i + 1].hz;
            int32_t hz = hz0 + ((hz1 - hz0) * static_cast<int32_t>(u_q8 - t0)) / static_cast<int32_t>(span);
            return hz > 80 ? static_cast<uint32_t>(hz) : 80u;
        }
    }
    return pts[v.n_contour - 1].hz;
}

uint32_t compute_target_hz(const Voice &v, int32_t sample_pos, int32_t vib_sin_q15) {
    uint32_t u_q8 = 0;
    if (v.env_n > 0) {
        int32_t clamped = sample_pos < 0 ? 0 : (sample_pos > v.env_n ? v.env_n : sample_pos);
        u_q8 = static_cast<uint32_t>((static_cast<int64_t>(clamped) * 255) / v.env_n);
    }
    uint32_t base_hz = contour_hz_at(v, u_q8);
    uint32_t hz = static_cast<uint32_t>((static_cast<uint64_t>(base_hz) * v.pitch_mul_q12) >> 12);
    if (v.vib_depth_q8 > 0) {
        int32_t mod_q15 = (static_cast<int32_t>(v.vib_depth_q8) * vib_sin_q15) >> 8;
        int32_t scaled = static_cast<int32_t>(hz) + ((static_cast<int32_t>(hz) * mod_q15) >> 15);
        hz = scaled > 80 ? static_cast<uint32_t>(scaled) : 80u;
    }
    if (hz < 80u) hz = 80u;
    if (hz > 9800u) hz = 9800u;
    return hz;
}

}  // namespace

void perch_synth_init(void) {
    perch_synth_panic();
    s_last_level = 0;
}

void perch_synth_panic(void) {
    SYNTH_LOCK();
    for (int i = 0; i < PERCH_MAX_VOICES; ++i) {
        s_voices[i].active = false;
    }
    SYNTH_UNLOCK();
    s_last_level = 0;
}

bool perch_synth_note(uint16_t species_idx, uint8_t syllable_idx, const perch_voicing_t *voicing) {
    if (!voicing || species_idx >= PERCH_SPECIES_COUNT) return false;
    const perch_species_t *sp = &g_perch_species[species_idx];
    if (syllable_idx >= sp->n_syllables) return false;

    Voice *slot = nullptr;
    SYNTH_LOCK();
    for (int i = 0; i < PERCH_MAX_VOICES; ++i) {
        if (!s_voices[i].active) {
            slot = &s_voices[i];
            break;
        }
    }
    SYNTH_UNLOCK();
    if (!slot) return false;

    const perch_syllable_t *syl = &g_perch_syllables[sp->syl_off + syllable_idx];
    Voice &v = *slot;

    v.contour_off = syl->contour_off;
    v.n_contour = perch_syl_n_contour(syl);
    v.timbre = perch_syl_timbre(syl);
    if (v.timbre > 2) v.timbre = 0;
    v.hold = perch_syl_hold(syl);
    v.two = perch_syl_two(syl);
    v.tag = voicing->tag;
    v.pitch_mul_q12 = voicing->pitch_mul_q12 ? voicing->pitch_mul_q12 : 4096u;

    uint32_t lvl = (static_cast<uint32_t>(syl->level_q7) * voicing->level_q8) >> 7;
    if (lvl > 256u) lvl = 256u;
    v.level_q8 = static_cast<uint16_t>(lvl);
    v.gain_q8 = voicing->gain_q8 ? voicing->gain_q8 : 256u;

    uint32_t harm = (static_cast<uint32_t>(syl->harmonic_q8) * voicing->harm_scale_q8) >> 8;
    v.harm_q8 = static_cast<uint16_t>(harm > 255u ? 255u : harm);

    // Compute Mindlin-Laje time-scale gamma once per note (control-only setup)
    float log_sum = 0.0f;
    const perch_contour_pt_t *pts = g_perch_contours + v.contour_off;
    for (uint8_t i = 0; i < v.n_contour; ++i) {
        float hz = pts[i].hz > 80 ? static_cast<float>(pts[i].hz) : 80.0f;
        log_sum += logf(hz);
    }
    float ref_hz = expf(log_sum / static_cast<float>(v.n_contour > 0 ? v.n_contour : 1));
    float pitch_mul = static_cast<float>(v.pitch_mul_q12) / 4096.0f;
    float gamma = (ref_hz / kPhiAtBetaOne) * pitch_mul;
    if (gamma < 1200.0f) gamma = 1200.0f;
    if (gamma > 150000.0f) gamma = 150000.0f;

    int os = static_cast<int>(ceilf(gamma / (0.06f * static_cast<float>(PERCH_SAMPLE_RATE))));
    if (os < 12) os = 12;
    if (os > 48) os = 48;
    v.oversample = os;

    float h = gamma / (static_cast<float>(PERCH_SAMPLE_RATE) * static_cast<float>(os));
    if (h > 0.062f) h = 0.062f;
    int32_t h_q12 = static_cast<int32_t>(h * 4096.0f + 0.5f);
    v.h_q12 = h_q12 > 8 ? h_q12 : 8;

    float gamma_k = kCalGamma / gamma;
    v.gamma_k_q12 = static_cast<uint32_t>(gamma_k * 4096.0f + 0.5f);

    // Duration in samples @ 22050 Hz
    uint32_t dur_ms = (static_cast<uint32_t>(syl->dur_ms) * voicing->dur_scale_q8) >> 8;
    if (dur_ms < 20u) dur_ms = 20u;
    if (dur_ms > 2000u) dur_ms = 2000u;
    v.env_n = static_cast<int32_t>((static_cast<uint64_t>(dur_ms) * PERCH_SAMPLE_RATE) / 1000u);
    if (v.env_n < 64) v.env_n = 64;
    v.dur_samples = v.env_n + (PERCH_SAMPLE_RATE / 50);  // +20 ms ring-out tail
    v.pos = 0;

    uint32_t atk_ms = syl->attack_ms ? syl->attack_ms : 8u;
    int32_t atk_n = static_cast<int32_t>((static_cast<uint64_t>(atk_ms) * PERCH_SAMPLE_RATE) / 1000u);
    int32_t max_atk = (v.env_n * 9) / 10;
    if (atk_n < 16) atk_n = 16;
    if (atk_n > max_atk) atk_n = max_atk > 16 ? max_atk : 16;
    v.atk_samples = atk_n;
    v.atk_inc_q15 = 32767 / atk_n;

    v.hold_samples = (v.env_n * 3) >> 2;
    v.rel_samples = 132;  // 6 ms @ 22050 Hz
    if (v.rel_samples > v.env_n / 3) v.rel_samples = v.env_n / 3;
    if (v.rel_samples < 16) v.rel_samples = 16;
    v.rel_start = v.env_n - v.rel_samples;
    v.rel_dec_q15 = 32767 / v.rel_samples;

    // Exponential decay per sample: exp(-2.5 / env_n)
    int32_t dec_step = 81920 / (v.env_n > 64 ? v.env_n : 64);
    if (dec_step < 1) dec_step = 1;
    if (dec_step > 2048) dec_step = 2048;
    v.decay_mul_q15 = 32768 - dec_step;
    v.env_q15 = 0;

    // AM oscillator (sample rate = 22050 Hz)
    v.am_phase = 0;
    uint32_t am_hz = (static_cast<uint32_t>(syl->am_hz) * voicing->am_scale_q8) >> 8;
    if (am_hz > 0 && syl->am_depth_q8 > 0) {
        v.am_inc = hz_to_phase_inc(am_hz);
        v.am_depth_q8 = syl->am_depth_q8;
    } else {
        v.am_inc = 0;
        v.am_depth_q8 = 0;
    }

    // Vibrato oscillator (control rate = 24000 / 32 = 750 Hz)
    // (vib_q2 / 4) * 2^32 / 750 = vib_q2 * 1431656
    v.vib_phase = 0;
    uint32_t vib_q2 = (static_cast<uint32_t>(syl->vib_rate_q2) * voicing->vib_scale_q8) >> 8;
    if (vib_q2 > 0 && syl->vib_depth_q8 > 0) {
        v.vib_inc = vib_q2 * 1431656u;
        v.vib_depth_q8 = syl->vib_depth_q8;
    } else {
        v.vib_inc = 0;
        v.vib_depth_q8 = 0;
    }

    v.x[0] = v.x[1] = 1;
    v.w[0] = v.w[1] = 0;
    v.src_hp_x[0] = v.src_hp_x[1] = 0;
    v.src_hp_y[0] = v.src_hp_y[1] = 0;
    v.dc_x = v.dc_y = v.lp_y = 0;
    v.tract[0].reset();
    v.tract[1].reset();
    v.tract_harm[0].reset();
    v.tract_harm[1].reset();

    uint32_t init_hz = compute_target_hz(v, 0, 0);
    v.f0_hz = static_cast<uint16_t>(init_hz);
    v.f0_q8 = init_hz << 8;
    v.f0_step_q8 = 0;

    SYNTH_LOCK();
    v.active = true;
    SYNTH_UNLOCK();
    return true;
}

void perch_synth_render(int16_t *out, int n) {
    if (!out || n <= 0) return;

    int offset = 0;
    int32_t block_peak = 0;

    while (offset < n) {
        int chunk = n - offset;
        if (chunk > 256) chunk = 256;

        int32_t mix[256];
        memset(mix, 0, static_cast<size_t>(chunk) * sizeof(int32_t));

        for (int vi = 0; vi < PERCH_MAX_VOICES; ++vi) {
            Voice &v = s_voices[vi];
            if (!v.active) continue;

            const uint32_t tract_q = kTimbreQ_Q4[v.timbre];
            const uint32_t timbre_gain_q8 = kTimbreGainQ8[v.timbre];
            const bool two_voices = v.two != 0;
            const bool has_harm = v.harm_q8 != 0;
            const bool has_am = v.am_inc != 0;
            const int32_t harm_gain_q8 = static_cast<int32_t>(v.harm_q8) >> 1;  // * 0.5

            for (int i = 0; i < chunk; ++i) {
                int32_t idx = v.pos;
                if (idx >= v.dur_samples) {
                    SYNTH_LOCK();
                    v.active = false;
                    SYNTH_UNLOCK();
                    break;
                }

                // Control-rate update every 32 samples (1.45 ms @ 22.05 kHz)
                if ((idx & (PERCH_CTRL_SAMPLES - 1)) == 0) {
                    int32_t vib_now = 0;
                    int32_t vib_next = 0;
                    if (v.vib_inc) {
                        vib_now = sin_q15(v.vib_phase);
                        v.vib_phase += v.vib_inc;
                        vib_next = sin_q15(v.vib_phase);
                    }
                    uint32_t hz_now = compute_target_hz(v, idx, vib_now);
                    uint32_t hz_next = compute_target_hz(v, idx + PERCH_CTRL_SAMPLES, vib_next);
                    v.f0_hz = static_cast<uint16_t>(hz_now);
                    v.f0_q8 = hz_now << 8;
                    v.f0_step_q8 = (static_cast<int32_t>(hz_next) - static_cast<int32_t>(hz_now)) * (256 / PERCH_CTRL_SAMPLES);

                    v.tract[0].set_bandpass(hz_now, tract_q);
                    if (has_harm) v.tract_harm[0].set_bandpass(hz_now << 1, tract_q);
                    if (two_voices) {
                        uint32_t hz2 = hz_now + (hz_now >> 8);  // +7 cents detune
                        v.tract[1].set_bandpass(hz2, tract_q);
                        if (has_harm) v.tract_harm[1].set_bandpass(hz2 << 1, tract_q);
                    }
                }

                // Envelope
                int32_t env = 0;
                if (idx >= v.env_n) {
                    v.env_q15 = 0;
                    env = 0;
                } else {
                    if (idx < v.atk_samples) {
                        v.env_q15 += v.atk_inc_q15;
                        if (v.env_q15 > 32767) v.env_q15 = 32767;
                    } else if (!v.hold || idx > v.hold_samples) {
                        v.env_q15 = (v.env_q15 * v.decay_mul_q15) >> 15;
                    }
                    env = v.env_q15;
                    if (idx >= v.rel_start) {
                        int32_t rem = v.env_n - idx;
                        env = (env * rem) / v.rel_samples;
                        if (env < 0) env = 0;
                    }
                }

                // AM modulates syrinx pressure (not output gain), bending pitch naturally
                int32_t ps_env = env;
                if (has_am) {
                    v.am_phase += v.am_inc;
                    int32_t lfo_q15 = (32767 - cos_q15(v.am_phase)) >> 1;
                    int32_t am_mul = 32767 - ((lfo_q15 * static_cast<int32_t>(v.am_depth_q8)) >> 8);
                    ps_env = (ps_env * am_mul) >> 15;
                }

                // pressure in Q12 (max 1.40 -> 5734)
                // pressure = (level_q8 / 256) * (ps_env / 32768) * (timbre_gain_q8 / 256) * 4096
                int32_t p_q12 = static_cast<int32_t>(
                    (static_cast<int64_t>(v.level_q8) * timbre_gain_q8 * ps_env) >> 19);
                if (p_q12 > 5734) p_q12 = 5734;
                if (p_q12 < 0) p_q12 = 0;

                // alpha = 0.05 + 0.4 * pressure (Q12: 205 + p * 2 / 5)
                int32_t alpha_q12 = 205 + ((p_q12 * 102) >> 8);

                uint32_t cur_hz = v.f0_q8 >> 8;
                int32_t beta_q12 = beta_for_f0_q12(cur_hz, p_q12, v.gamma_k_q12);
                int32_t amp_q12 = amp_pp_q12(alpha_q12, beta_q12, p_q12);

                int32_t src0 = step_osc_q12(v.x[0], v.w[0], alpha_q12, beta_q12, v.h_q12,
                                            v.oversample, amp_q12, v.src_hp_x[0], v.src_hp_y[0]);
                int32_t sample = v.tract[0].process(src0);
                if (has_harm) {
                    sample += (v.tract_harm[0].process(src0) * harm_gain_q8) >> 8;
                }

                if (two_voices) {
                    uint32_t hz2 = cur_hz + (cur_hz >> 8);
                    int32_t beta2 = beta_for_f0_q12(hz2, p_q12, v.gamma_k_q12);
                    int32_t amp2 = amp_pp_q12(alpha_q12, beta2, p_q12);
                    int32_t src1 = step_osc_q12(v.x[1], v.w[1], alpha_q12, beta2, v.h_q12,
                                                v.oversample, amp2, v.src_hp_x[1], v.src_hp_y[1]);
                    int32_t filt1 = v.tract[1].process(src1);
                    if (has_harm) {
                        filt1 += (v.tract_harm[1].process(src1) * harm_gain_q8) >> 8;
                    }
                    sample = (sample + filt1) >> 1;
                }

                // Advance pitch ramp for next sample
                int32_t next_f0 = static_cast<int32_t>(v.f0_q8) + v.f0_step_q8;
                if (next_f0 < (80 << 8)) next_f0 = 80 << 8;
                if (next_f0 > (9800 << 8)) next_f0 = 9800 << 8;
                v.f0_q8 = static_cast<uint32_t>(next_f0);

                // Output DC block + 12 kHz tracheal roll-off
                int32_t hp = sample - v.dc_x + ((v.dc_y * kDcCoeffQ15) >> 15);
                v.dc_x = sample;
                v.dc_y = hp;
                v.lp_y += ((hp - v.lp_y) * kLpCoeffQ15) >> 15;

                // Output envelope + note gain
                int32_t val = (v.lp_y * env) >> 15;
                val = (val * static_cast<int32_t>(v.gain_q8)) >> 8;
                mix[i] += val;
                v.pos = idx + 1;
            }
        }

        for (int i = 0; i < chunk; ++i) {
            int16_t pcm = soft_clip_q15(mix[i]);
            out[offset + i] = pcm;
            int32_t ap = pcm < 0 ? -pcm : pcm;
            if (ap > block_peak) block_peak = ap;
        }
        offset += chunk;
    }

    uint8_t cur_peak = static_cast<uint8_t>(block_peak >> 7);
    uint8_t prev = s_last_level;
    uint8_t decayed = static_cast<uint8_t>((static_cast<uint16_t>(prev) * 230u) >> 8);
    s_last_level = cur_peak > decayed ? cur_peak : decayed;
}

int perch_synth_active_voices(void) {
    int count = 0;
    for (int i = 0; i < PERCH_MAX_VOICES; ++i) {
        if (s_voices[i].active) ++count;
    }
    return count;
}

uint8_t perch_synth_last_level(void) {
    return s_last_level;
}

int perch_synth_snapshot(perch_voice_info_t *out, int max_voices) {
    if (!out || max_voices <= 0) return 0;
    int k = 0;
    for (int i = 0; i < PERCH_MAX_VOICES && k < max_voices; ++i) {
        if (!s_voices[i].active) continue;
        out[k].f0_hz = s_voices[i].f0_hz;
        out[k].env_q8 = static_cast<uint8_t>(s_voices[i].env_q15 >> 7);
        out[k].tag = s_voices[i].tag;
        ++k;
    }
    return k;
}
