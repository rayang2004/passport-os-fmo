#include "perch_bird_data.h"
#include "perch_chorus.h"
#include "perch_synth.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static void test_packed_data_integrity() {
    assert(PERCH_SPECIES_COUNT == 2423);
    assert(g_perch_contour_count > 50000u);
    assert(g_perch_syllable_count > 12000u);
    assert(g_perch_song_count >= 2423u);

    for (uint16_t i = 0; i < PERCH_SPECIES_COUNT; ++i) {
        const perch_species_t *sp = &g_perch_species[i];
        assert(sp->n_syllables >= 1);
        assert(sp->n_songs >= 1);
        assert(static_cast<uint32_t>(sp->syl_off) + sp->n_syllables <= g_perch_syllable_count);
        assert(static_cast<uint32_t>(sp->song_off) + sp->n_songs <= g_perch_song_count);
        assert(strlen(perch_species_name_zh(i)) > 0);
        assert(strlen(perch_species_name_en(i)) > 0);

        for (uint8_t s = 0; s < sp->n_syllables; ++s) {
            const perch_syllable_t *syl = &g_perch_syllables[sp->syl_off + s];
            uint8_t nc = perch_syl_n_contour(syl);
            assert(nc >= 2 && nc <= 15);
            assert(static_cast<uint32_t>(syl->contour_off) + nc <= g_perch_contour_count);
            assert(syl->dur_ms >= 20);
        }
        for (uint8_t sg = 0; sg < sp->n_songs; ++sg) {
            const perch_song_t *song = &g_perch_songs[sp->song_off + sg];
            assert(song->n_notes >= 1);
            assert(static_cast<uint32_t>(song->note_off) + song->n_notes <= g_perch_song_note_count);
            for (uint8_t k = 0; k < song->n_notes; ++k) {
                const perch_song_note_t *n = &g_perch_song_notes[song->note_off + k];
                assert(n->syl_idx < sp->n_syllables);
            }
        }
    }
    assert(strcmp(perch_species_name_zh(0), "远东山雀") == 0);
    printf("  [OK] packed data integrity (2423 species, %u syllables, %u contours)\n",
           g_perch_syllable_count, g_perch_contour_count);
}

static void test_synth_timbres_and_output() {
    perch_synth_init();
    perch_voicing_t v = {
        .pitch_mul_q12 = 4096,
        .dur_scale_q8 = 256,
        .level_q8 = 256,
        .am_scale_q8 = 256,
        .vib_scale_q8 = 256,
        .harm_scale_q8 = 256,
        .gain_q8 = 256,
        .tag = 0,
    };

    // Species 0 (Parus minor) has syllables covering pure(0), reed(2), buzz+AM(3), two(5), buzz+two+AM+vib(6)
    const uint8_t test_syls[] = {0, 2, 3, 5, 6};
    int16_t buf[256];
    for (size_t k = 0; k < sizeof(test_syls); ++k) {
        perch_synth_panic();
        assert(perch_synth_note(0, test_syls[k], &v));
        assert(perch_synth_active_voices() == 1);

        int64_t energy = 0;
        int64_t dc_sum = 0;
        int total_samples = 0;
        int16_t peak = 0;
        for (int blk = 0; blk < 60; ++blk) {
            perch_synth_render(buf, 256);
            for (int i = 0; i < 256; ++i) {
                int16_t s = buf[i];
                energy += static_cast<int64_t>(s) * s;
                dc_sum += s;
                int16_t a = s < 0 ? static_cast<int16_t>(-s) : s;
                if (a > peak) peak = a;
            }
            total_samples += 256;
        }
        double rms = sqrt(static_cast<double>(energy) / total_samples);
        double dc = fabs(static_cast<double>(dc_sum) / total_samples);
        assert(rms > 300.0 && rms < 25000.0);
        assert(peak > 1000 && peak <= 32767);
        assert(dc < 150.0);
        assert(perch_synth_active_voices() == 0);
    }

    // 4-voice polyphony saturation check (must stay within int16 cleanly)
    perch_synth_panic();
    for (uint8_t i = 0; i < PERCH_MAX_VOICES; ++i) {
        v.tag = i;
        assert(perch_synth_note(0, i, &v));
    }
    assert(!perch_synth_note(0, 0, &v));  // pool full
    assert(perch_synth_active_voices() == PERCH_MAX_VOICES);
    perch_voice_info_t snap[PERCH_MAX_VOICES];
    assert(perch_synth_snapshot(snap, PERCH_MAX_VOICES) == PERCH_MAX_VOICES);
    perch_synth_render(buf, 256);
    assert(perch_synth_last_level() > 0);
    perch_synth_panic();
    assert(perch_synth_active_voices() == 0);
    printf("  [OK] fixed-point synth (all timbres, AM/vib/two, 4-voice polyphony)\n");
}

static void test_chorus_and_solo() {
    perch_synth_init();
    perch_chorus_init(1000, 0x12345678u);
    assert(perch_chorus_all_birds());
    assert(perch_chorus_slot_count() == PERCH_SPECIES_COUNT + 1);

    int16_t pcm[256];
    int active_ticks = 0;
    for (uint32_t t = 1000; t < 15000; t += 16) {
        perch_chorus_tick(t);
        perch_synth_render(pcm, 256);
        if (perch_synth_active_voices() > 0) ++active_ticks;
    }
    assert(active_ticks > 20);
    assert(perch_chorus_last_species() >= 0);

    // Slot wrapping & solo mode
    perch_chorus_set_slot(-1, 15000);
    assert(perch_chorus_slot() == PERCH_SPECIES_COUNT);
    perch_chorus_set_slot(1, 15000);
    assert(perch_chorus_species() == 0);
    perch_chorus_set_mode(PERCH_MODE_SOLO, 15000);
    assert(perch_chorus_mode() == PERCH_MODE_SOLO);

    active_ticks = 0;
    for (uint32_t t = 15000; t < 20000; t += 16) {
        perch_chorus_tick(t);
        perch_synth_render(pcm, 256);
        if (perch_synth_active_voices() > 0) ++active_ticks;
    }
    assert(active_ticks > 5);

    // Pause silences immediately
    perch_chorus_set_enabled(false, 20000);
    assert(!perch_chorus_enabled());
    assert(perch_synth_active_voices() == 0);
    printf("  [OK] chorus & solo scheduler\n");
}

int main() {
    test_packed_data_integrity();
    test_synth_timbres_and_output();
    test_chorus_and_solo();
    printf("ALL PERCH HOST TESTS PASSED\n");
    return 0;
}
