#include "perch_chorus.h"

#include "perch_bird_data.h"
#include "perch_synth.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

namespace {

constexpr int kBirdsPerSpecies = 4;
constexpr int kBirdsPerSpeciesAll = 2;
constexpr int kAllBirdsSpecies = 12;
constexpr int kAllBirdsRoster = kAllBirdsSpecies * kBirdsPerSpeciesAll;
constexpr int kRosterMax = kAllBirdsRoster;
constexpr int kSongPlayers = 4;

constexpr float kRosterRollChance = 0.12f;
constexpr float kSongsPerMinute = 14.0f;
constexpr float kSongsPerMinuteAll = 34.0f;
constexpr float kAnswerChance = 0.25f;
constexpr float kTremor = 0.006f;
constexpr float kGolden = 0.6180339887498949f;

struct Individual {
    uint16_t species = 0;
    uint8_t tag = 0;
    uint16_t pitch_mul_q12 = 4096;
    uint16_t dur_scale_q8 = 256;
    uint16_t level_q8 = 256;
    uint16_t am_scale_q8 = 256;
    uint16_t vib_scale_q8 = 256;
    uint16_t harm_scale_q8 = 256;
};

struct SongPlayer {
    bool active = false;
    uint8_t song_idx = 0;
    uint8_t pos = 0;
    uint32_t next_at = 0;
    Individual bird{};
    uint16_t gain_q8 = 256;
};

uint32_t s_rng = 0x12345678u;
int s_slot = 0;
perch_chorus_mode_t s_mode = PERCH_MODE_CHORUS;
bool s_enabled = true;
Individual s_roster[kRosterMax];
int s_roster_n = 0;
SongPlayer s_players[kSongPlayers];
uint32_t s_ambient_until = 0;
uint32_t s_solo_gap_until = 0;
bool s_solo_was_busy = false;
int s_last_species = -1;

uint32_t xorshift32() {
    uint32_t x = s_rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    s_rng = x ? x : 0x9E3779B9u;
    return s_rng;
}

float frand() {
    return static_cast<float>(xorshift32() & 0xFFFFFFu) / 16777216.0f;
}

float spread(int index, float phase) {
    float x = static_cast<float>(index + 1) * kGolden + phase;
    return (x - floorf(x)) * 2.0f - 1.0f;
}

uint32_t fnv1a(int species_idx, int index) {
    uint32_t h = 0x811c9dc5u;
    char buf[16];
    snprintf(buf, sizeof(buf), "%d#%d", species_idx, index);
    for (const char *p = buf; *p; ++p) {
        h ^= static_cast<uint8_t>(*p);
        h *= 0x01000193u;
    }
    return h;
}

float mulberry32(uint32_t &a) {
    a += 0x6d2b79f5u;
    uint32_t t = (a ^ (a >> 15)) * (1u | a);
    t = (t + ((t ^ (t >> 7)) * (61u | t))) ^ t;
    return static_cast<float>(t ^ (t >> 14)) / 4294967296.0f;
}

uint16_t to_q8(float v) {
    int r = static_cast<int>(v * 256.0f + 0.5f);
    if (r < 32) r = 32;
    if (r > 512) r = 512;
    return static_cast<uint16_t>(r);
}

void make_individual(Individual &b, int species_idx, int index, int tag) {
    uint32_t state = fnv1a(species_idx, index);
    b.species = static_cast<uint16_t>(species_idx);
    b.tag = static_cast<uint8_t>(tag);
    float pitch_cents = spread(index, 0.0f) * 90.0f;
    float pitch_mul = powf(2.0f, pitch_cents / 1200.0f);
    b.pitch_mul_q12 = static_cast<uint16_t>(pitch_mul * 4096.0f + 0.5f);
    b.vib_scale_q8 = to_q8(1.0f + spread(index, 0.37f) * 0.18f);
    b.dur_scale_q8 = to_q8(1.0f + (mulberry32(state) * 2.0f - 1.0f) * 0.09f);
    b.level_q8 = to_q8(1.0f + (mulberry32(state) * 2.0f - 1.0f) * 0.12f);
    b.am_scale_q8 = to_q8(1.0f + (mulberry32(state) * 2.0f - 1.0f) * 0.10f);
    b.harm_scale_q8 = to_q8(1.0f + (mulberry32(state) * 2.0f - 1.0f) * 0.22f);
}

void reseed_roster() {
    s_roster_n = 0;
    if (s_slot == 0) {
        int n = PERCH_SPECIES_COUNT < kAllBirdsSpecies ? PERCH_SPECIES_COUNT : kAllBirdsSpecies;
        for (int k = 0; k < n; ++k) {
            int sp = static_cast<int>(xorshift32() % PERCH_SPECIES_COUNT);
            for (int i = 0; i < kBirdsPerSpeciesAll; ++i) {
                make_individual(s_roster[s_roster_n], sp, i, s_roster_n);
                ++s_roster_n;
            }
        }
    } else {
        for (int i = 0; i < kBirdsPerSpecies; ++i) {
            make_individual(s_roster[s_roster_n], s_slot - 1, i, s_roster_n);
            ++s_roster_n;
        }
    }
}

void start_song(uint8_t song_idx, const Individual &bird, uint16_t gain_q8, uint32_t now_ms, uint32_t delay_ms) {
    for (int i = 0; i < kSongPlayers; ++i) {
        if (s_players[i].active) continue;
        s_players[i].active = true;
        s_players[i].song_idx = song_idx;
        s_players[i].pos = 0;
        s_players[i].bird = bird;
        s_players[i].gain_q8 = gain_q8;
        s_players[i].next_at = now_ms + delay_ms;
        return;
    }
}

int conspecific(int roster_idx) {
    uint16_t sp = s_roster[roster_idx].species;
    int candidates[kRosterMax];
    int n = 0;
    for (int i = 0; i < s_roster_n; ++i) {
        if (i != roster_idx && s_roster[i].species == sp) candidates[n++] = i;
    }
    if (n == 0) return -1;
    return candidates[xorshift32() % static_cast<uint32_t>(n)];
}

void roll_roster() {
    if (s_slot != 0 || s_roster_n < kBirdsPerSpeciesAll) return;
    int pairs = s_roster_n / kBirdsPerSpeciesAll;
    int pair = static_cast<int>(xorshift32() % static_cast<uint32_t>(pairs));
    int base = pair * kBirdsPerSpeciesAll;
    for (int i = 0; i < kSongPlayers; ++i) {
        if (s_players[i].active && s_players[i].bird.tag >= base &&
            s_players[i].bird.tag < base + kBirdsPerSpeciesAll) {
            return;
        }
    }
    int sp = static_cast<int>(xorshift32() % PERCH_SPECIES_COUNT);
    for (int i = 0; i < kBirdsPerSpeciesAll; ++i) {
        make_individual(s_roster[base + i], sp, i, base + i);
    }
}

void schedule_song(uint32_t at_ms, uint32_t now_ms) {
    if (s_roster_n <= 0) return;
    if (s_slot == 0 && frand() < kRosterRollChance) roll_roster();

    uint32_t delay = static_cast<int32_t>(at_ms - now_ms) > 0 ? (at_ms - now_ms) : 0u;
    int bird_idx = static_cast<int>(xorshift32() % static_cast<uint32_t>(s_roster_n));
    const perch_species_t *sp = &g_perch_species[s_roster[bird_idx].species];
    if (sp->n_songs == 0) return;

    uint8_t song = static_cast<uint8_t>(xorshift32() % sp->n_songs);
    uint16_t gain = to_q8(0.50f + frand() * 0.45f);
    start_song(song, s_roster[bird_idx], gain, now_ms, delay);

    if (frand() < kAnswerChance) {
        int rival = conspecific(bird_idx);
        if (rival >= 0) {
            const perch_species_t *rsp = &g_perch_species[s_roster[rival].species];
            if (rsp->n_songs > 0) {
                uint8_t answer = static_cast<uint8_t>(xorshift32() % rsp->n_songs);
                uint32_t ans_delay = delay + 400u + static_cast<uint32_t>(frand() * 900.0f);
                start_song(answer, s_roster[rival], to_q8(0.65f), now_ms, ans_delay);
            }
        }
    }
}

void pump_players(uint32_t now_ms) {
    for (int i = 0; i < kSongPlayers; ++i) {
        SongPlayer &p = s_players[i];
        if (!p.active || static_cast<int32_t>(now_ms - p.next_at) < 0) continue;

        const perch_species_t *sp = &g_perch_species[p.bird.species];
        if (p.song_idx >= sp->n_songs) {
            p.active = false;
            continue;
        }
        const perch_song_t *song = &g_perch_songs[sp->song_off + p.song_idx];

        // Drop overdue syllables if scheduler stalled
        while (p.pos < song->n_notes && static_cast<int32_t>(now_ms - p.next_at) > 250) {
            const perch_song_note_t *note = &g_perch_song_notes[song->note_off + p.pos];
            const perch_syllable_t *skipped = &g_perch_syllables[sp->syl_off + note->syl_idx];
            uint32_t dur_ms = (static_cast<uint32_t>(skipped->dur_ms) * p.bird.dur_scale_q8) >> 8;
            uint32_t gap_ms = static_cast<uint32_t>(note->gap_4ms) * 4u;
            p.next_at += dur_ms + gap_ms;
            ++p.pos;
        }
        if (p.pos >= song->n_notes) {
            p.active = false;
            continue;
        }

        const perch_song_note_t *note = &g_perch_song_notes[song->note_off + p.pos];
        const perch_syllable_t *syl = &g_perch_syllables[sp->syl_off + note->syl_idx];

        // Per-note micro-tremor
        int32_t w1 = static_cast<int32_t>((frand() * 2.0f - 1.0f) * kTremor * 4096.0f);
        int32_t w2 = static_cast<int32_t>((frand() * 2.0f - 1.0f) * kTremor * 256.0f);

        perch_voicing_t v{};
        int32_t pm = static_cast<int32_t>(p.bird.pitch_mul_q12) + w1;
        v.pitch_mul_q12 = static_cast<uint16_t>(pm > 1024 ? pm : 1024);
        int32_t ds = static_cast<int32_t>(p.bird.dur_scale_q8) + w2;
        v.dur_scale_q8 = static_cast<uint16_t>(ds > 64 ? ds : 64);
        v.level_q8 = p.bird.level_q8;
        v.am_scale_q8 = p.bird.am_scale_q8;
        v.vib_scale_q8 = p.bird.vib_scale_q8;
        v.harm_scale_q8 = p.bird.harm_scale_q8;
        v.gain_q8 = p.gain_q8;
        v.tag = p.bird.tag;

        if (perch_synth_note(p.bird.species, note->syl_idx, &v)) {
            s_last_species = static_cast<int>(p.bird.species);
        }

        uint32_t dur_ms = (static_cast<uint32_t>(syl->dur_ms) * v.dur_scale_q8) >> 8;
        uint32_t gap_ms = static_cast<uint32_t>(note->gap_4ms) * 4u;
        p.next_at += dur_ms + gap_ms;
        ++p.pos;
        if (p.pos >= song->n_notes) p.active = false;
    }
}

void restart(uint32_t now_ms) {
    perch_synth_panic();
    for (int i = 0; i < kSongPlayers; ++i) s_players[i].active = false;
    s_solo_was_busy = false;
    s_ambient_until = now_ms + 200u;
    s_solo_gap_until = now_ms + 200u;
}

}  // namespace

void perch_chorus_init(uint32_t now_ms, uint32_t seed) {
    s_rng = seed ? seed : 0x5EEDBEEFu;
    s_slot = 0;
    s_mode = PERCH_MODE_CHORUS;
    s_enabled = true;
    s_last_species = -1;
    reseed_roster();
    restart(now_ms);
}

void perch_chorus_tick(uint32_t now_ms) {
    if (!s_enabled) return;
    bool all = (s_slot == 0);
    if (all || s_mode == PERCH_MODE_CHORUS) {
        float rate = all ? kSongsPerMinuteAll : kSongsPerMinute;
        uint32_t horizon = now_ms + 500u;
        int guard = 0;
        while (static_cast<int32_t>(s_ambient_until - horizon) < 0 && guard++ < 8) {
            float draw = 1.0f - frand();
            if (draw < 1e-4f) draw = 1e-4f;
            uint32_t step = static_cast<uint32_t>(-logf(draw) * 60000.0f / rate);
            if (step < 120u) step = 120u;
            s_ambient_until += step;
            schedule_song(s_ambient_until, now_ms);
        }
    } else {
        bool busy = (perch_synth_active_voices() > 0);
        for (int i = 0; i < kSongPlayers; ++i) busy |= s_players[i].active;
        if (busy) {
            s_solo_was_busy = true;
        } else if (s_solo_was_busy) {
            s_solo_was_busy = false;
            s_solo_gap_until = now_ms + 750u;
        } else if (static_cast<int32_t>(now_ms - s_solo_gap_until) >= 0) {
            const perch_species_t *sp = &g_perch_species[s_slot - 1];
            if (sp->n_songs > 0 && s_roster_n > 0) {
                uint8_t song = static_cast<uint8_t>(xorshift32() % sp->n_songs);
                start_song(song, s_roster[0], to_q8(0.85f), now_ms, 0u);
                s_solo_was_busy = true;
            }
        }
    }
    pump_players(now_ms);
}

void perch_chorus_set_slot(int slot, uint32_t now_ms) {
    int n = PERCH_SPECIES_COUNT + 1;
    s_slot = ((slot % n) + n) % n;
    s_last_species = (s_slot == 0) ? -1 : (s_slot - 1);
    restart(now_ms);
    reseed_roster();
}

int perch_chorus_slot(void) { return s_slot; }
int perch_chorus_slot_count(void) { return PERCH_SPECIES_COUNT + 1; }
bool perch_chorus_all_birds(void) { return s_slot == 0; }
int perch_chorus_species(void) { return s_slot == 0 ? -1 : (s_slot - 1); }

const char *perch_chorus_label_zh(void) {
    return s_slot == 0 ? "群鸟合唱" : perch_species_name_zh(static_cast<uint16_t>(s_slot - 1));
}

const char *perch_chorus_label_en(void) {
    return s_slot == 0 ? "ALL BIRDS · 2423" : perch_species_name_en(static_cast<uint16_t>(s_slot - 1));
}

void perch_chorus_set_mode(perch_chorus_mode_t mode, uint32_t now_ms) {
    if (mode == s_mode || s_slot == 0) return;
    s_mode = mode;
    restart(now_ms);
}

perch_chorus_mode_t perch_chorus_mode(void) { return s_mode; }

void perch_chorus_set_enabled(bool on, uint32_t now_ms) {
    s_enabled = on;
    if (!on) {
        perch_synth_panic();
        for (int i = 0; i < kSongPlayers; ++i) s_players[i].active = false;
    } else {
        restart(now_ms);
    }
}

bool perch_chorus_enabled(void) { return s_enabled; }

int perch_chorus_species_for_tag(uint8_t tag) {
    return tag < s_roster_n ? static_cast<int>(s_roster[tag].species) : -1;
}

int perch_chorus_last_species(void) { return s_last_species; }
