#include "perch_ambient.h"

#include <string.h>

#ifdef ESP_PLATFORM
// Public libopus caller-storage API exported by esp_audio_codec 2.5.0
extern "C" {
struct OpusDecoder;
int opus_decoder_get_size(int channels);
int opus_decoder_init(OpusDecoder *state, int32_t sample_rate, int channels);
int opus_decode(OpusDecoder *state, const unsigned char *data, int32_t len,
                int16_t *pcm, int frame_size, int decode_fec);

#if defined(PERCH_HAS_EXT_ASSETS) && PERCH_HAS_EXT_ASSETS
#include "perch_res_store.h"
#else
extern const uint8_t _binary_forest_rain_pamb_start[];
extern const uint8_t _binary_forest_rain_pamb_end[];
extern const uint8_t _binary_ocean_waves_pamb_start[];
extern const uint8_t _binary_ocean_waves_pamb_end[];
extern const uint8_t _binary_forest_wind_pamb_start[];
extern const uint8_t _binary_forest_wind_pamb_end[];
extern const uint8_t _binary_mountain_stream_pamb_start[];
extern const uint8_t _binary_mountain_stream_pamb_end[];
extern const uint8_t _binary_birdsong_chorus_pamb_start[];
extern const uint8_t _binary_birdsong_chorus_pamb_end[];
extern const uint8_t _binary_fireplace_crackling_pamb_start[];
extern const uint8_t _binary_fireplace_crackling_pamb_end[];
#endif
}
#endif

namespace {

constexpr size_t kPambHeaderBytes = 12;

inline uint16_t rd_u16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t rd_u32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

#ifdef ESP_PLATFORM
OpusDecoder *s_dec = nullptr;
#if defined(PERCH_HAS_EXT_ASSETS) && PERCH_HAS_EXT_ASSETS
uint8_t s_slot = 0xFF;
#else
const uint8_t *s_data = nullptr;
#endif
size_t s_data_len = 0;
size_t s_cursor = kPambHeaderBytes;
perch_ambient_bed_t s_bed = PERCH_BED_NONE;

#if defined(PERCH_HAS_EXT_ASSETS) && PERCH_HAS_EXT_ASSETS
bool bed_to_slot(perch_ambient_bed_t bed, uint8_t &slot) {
    if (bed < 0 || static_cast<int>(bed) >= PERCH_BED_COUNT) return false;
    slot = static_cast<uint8_t>(PERCH_RES_SLOT_BED_BASE + static_cast<int>(bed));
    return true;
}
#else
bool get_bed_blob(perch_ambient_bed_t bed, const uint8_t *&start, size_t &len) {
    switch (bed) {
        case PERCH_BED_RAIN:
            start = _binary_forest_rain_pamb_start;
            len = static_cast<size_t>(_binary_forest_rain_pamb_end - _binary_forest_rain_pamb_start);
            return true;
        case PERCH_BED_OCEAN:
            start = _binary_ocean_waves_pamb_start;
            len = static_cast<size_t>(_binary_ocean_waves_pamb_end - _binary_ocean_waves_pamb_start);
            return true;
        case PERCH_BED_WIND:
            start = _binary_forest_wind_pamb_start;
            len = static_cast<size_t>(_binary_forest_wind_pamb_end - _binary_forest_wind_pamb_start);
            return true;
        case PERCH_BED_STREAM:
            start = _binary_mountain_stream_pamb_start;
            len = static_cast<size_t>(_binary_mountain_stream_pamb_end - _binary_mountain_stream_pamb_start);
            return true;
        case PERCH_BED_BIRDS:
            start = _binary_birdsong_chorus_pamb_start;
            len = static_cast<size_t>(_binary_birdsong_chorus_pamb_end - _binary_birdsong_chorus_pamb_start);
            return true;
        case PERCH_BED_FIRE:
            start = _binary_fireplace_crackling_pamb_start;
            len = static_cast<size_t>(_binary_fireplace_crackling_pamb_end - _binary_fireplace_crackling_pamb_start);
            return true;
        default:
            start = nullptr;
            len = 0;
            return false;
    }
}
#endif
#endif

}  // namespace

bool perch_ambient_validate_pamb(const uint8_t *data, size_t len, uint32_t *out_frames) {
    if (!data || len < kPambHeaderBytes) return false;
    if (data[0] != 'P' || data[1] != 'A' || data[2] != 'M' || data[3] != 'B') return false;
    uint16_t sr = rd_u16(data + 4);
    uint16_t fs = rd_u16(data + 6);
    uint32_t fc = rd_u32(data + 8);
    if (sr != 24000u || fs != PERCH_AMBIENT_FRAME_SAMPLES || fc == 0u) return false;

    size_t pos = kPambHeaderBytes;
    uint32_t count = 0;
    while (pos + 2 <= len && count < fc) {
        uint16_t flen = rd_u16(data + pos);
        pos += 2;
        if (flen == 0 || pos + flen > len) return false;
        pos += flen;
        ++count;
    }
    if (count != fc) return false;
    if (out_frames) *out_frames = fc;
    return true;
}

bool perch_ambient_init(void *storage, size_t storage_bytes) {
#ifdef ESP_PLATFORM
    if (!storage) return false;
    int need = opus_decoder_get_size(1);
    if (need <= 0 || static_cast<size_t>(need) > storage_bytes) return false;
    OpusDecoder *dec = reinterpret_cast<OpusDecoder *>(storage);
    if (opus_decoder_init(dec, 24000, 1) != 0) return false;
    s_dec = dec;
#if defined(PERCH_HAS_EXT_ASSETS) && PERCH_HAS_EXT_ASSETS
    perch_res_init();
    s_slot = 0xFF;
#else
    s_data = nullptr;
#endif
    s_data_len = 0;
    s_cursor = kPambHeaderBytes;
    s_bed = PERCH_BED_NONE;
    return true;
#else
    (void)storage;
    (void)storage_bytes;
    return true;
#endif
}

bool perch_ambient_select(perch_ambient_bed_t bed) {
#ifdef ESP_PLATFORM
    if (bed == PERCH_BED_NONE) {
        s_bed = PERCH_BED_NONE;
#if defined(PERCH_HAS_EXT_ASSETS) && PERCH_HAS_EXT_ASSETS
        s_slot = 0xFF;
#else
        s_data = nullptr;
#endif
        s_data_len = 0;
        s_cursor = kPambHeaderBytes;
        return true;
    }
#if defined(PERCH_HAS_EXT_ASSETS) && PERCH_HAS_EXT_ASSETS
    uint8_t slot = 0xFF;
    if (!bed_to_slot(bed, slot)) return false;
    uint32_t sz = perch_res_size(slot);
    if (sz < kPambHeaderBytes) return false;
    uint8_t hdr[kPambHeaderBytes];
    if (!perch_res_read(slot, 0, hdr, sizeof(hdr))) return false;
    if (hdr[0] != 'P' || hdr[1] != 'A' || hdr[2] != 'M' || hdr[3] != 'B') return false;
    uint16_t sr = rd_u16(hdr + 4);
    uint16_t fs = rd_u16(hdr + 6);
    uint32_t fc = rd_u32(hdr + 8);
    if (sr != 24000u || fs != PERCH_AMBIENT_FRAME_SAMPLES || fc == 0u) return false;
    if (s_dec) opus_decoder_init(s_dec, 24000, 1);
    s_bed = bed;
    s_slot = slot;
    s_data_len = sz;
    s_cursor = kPambHeaderBytes;
    return true;
#else
    const uint8_t *blob = nullptr;
    size_t len = 0;
    if (!get_bed_blob(bed, blob, len)) return false;
    if (!perch_ambient_validate_pamb(blob, len, nullptr)) return false;
    if (s_dec) {
        opus_decoder_init(s_dec, 24000, 1);
    }
    s_bed = bed;
    s_data = blob;
    s_data_len = len;
    s_cursor = kPambHeaderBytes;
    return true;
#endif
#else
    (void)bed;
    return true;
#endif
}

perch_ambient_bed_t perch_ambient_current(void) {
#ifdef ESP_PLATFORM
    return s_bed;
#else
    return PERCH_BED_NONE;
#endif
}

bool perch_ambient_decode_frame(int16_t out[PERCH_AMBIENT_FRAME_SAMPLES]) {
#ifdef ESP_PLATFORM
#if defined(PERCH_HAS_EXT_ASSETS) && PERCH_HAS_EXT_ASSETS
    if (!s_dec || s_slot == 0xFF || s_bed == PERCH_BED_NONE) {
        memset(out, 0, PERCH_AMBIENT_FRAME_SAMPLES * sizeof(int16_t));
        return false;
    }
    uint8_t len_buf[2];
    if (s_cursor + 2 > s_data_len) s_cursor = kPambHeaderBytes;
    if (!perch_res_read(s_slot, static_cast<uint32_t>(s_cursor), len_buf, 2)) {
        memset(out, 0, PERCH_AMBIENT_FRAME_SAMPLES * sizeof(int16_t));
        return false;
    }
    uint16_t flen = rd_u16(len_buf);
    s_cursor += 2;
    uint8_t pkt[256];
    if (flen == 0 || flen > sizeof(pkt) || s_cursor + flen > s_data_len) {
        s_cursor = kPambHeaderBytes;
        if (!perch_res_read(s_slot, static_cast<uint32_t>(s_cursor), len_buf, 2)) {
            memset(out, 0, PERCH_AMBIENT_FRAME_SAMPLES * sizeof(int16_t));
            return false;
        }
        flen = rd_u16(len_buf);
        s_cursor += 2;
        if (flen == 0 || flen > sizeof(pkt) || s_cursor + flen > s_data_len) {
            memset(out, 0, PERCH_AMBIENT_FRAME_SAMPLES * sizeof(int16_t));
            return false;
        }
    }
    if (!perch_res_read(s_slot, static_cast<uint32_t>(s_cursor), pkt, flen)) {
        memset(out, 0, PERCH_AMBIENT_FRAME_SAMPLES * sizeof(int16_t));
        return false;
    }
    s_cursor += flen;
    if (s_cursor >= s_data_len) s_cursor = kPambHeaderBytes;
    int decoded = opus_decode(s_dec, pkt, static_cast<int32_t>(flen), out, PERCH_AMBIENT_FRAME_SAMPLES, 0);
#else
    if (!s_dec || !s_data || s_bed == PERCH_BED_NONE) {
        memset(out, 0, PERCH_AMBIENT_FRAME_SAMPLES * sizeof(int16_t));
        return false;
    }
    if (s_cursor + 2 > s_data_len) {
        s_cursor = kPambHeaderBytes;
    }
    uint16_t flen = rd_u16(s_data + s_cursor);
    s_cursor += 2;
    if (flen == 0 || s_cursor + flen > s_data_len) {
        s_cursor = kPambHeaderBytes;
        flen = rd_u16(s_data + s_cursor);
        s_cursor += 2;
    }
    const unsigned char *pkt = s_data + s_cursor;
    s_cursor += flen;
    if (s_cursor >= s_data_len) {
        s_cursor = kPambHeaderBytes;
    }

    int decoded = opus_decode(s_dec, pkt, static_cast<int32_t>(flen), out, PERCH_AMBIENT_FRAME_SAMPLES, 0);
#endif
    if (decoded != PERCH_AMBIENT_FRAME_SAMPLES) {
        memset(out, 0, PERCH_AMBIENT_FRAME_SAMPLES * sizeof(int16_t));
        return false;
    }
    return true;
#else
    memset(out, 0, PERCH_AMBIENT_FRAME_SAMPLES * sizeof(int16_t));
    return false;
#endif
}

const char *perch_ambient_name_zh(perch_ambient_bed_t bed) {
    switch (bed) {
        case PERCH_BED_RAIN: return "月夜细雨";
        case PERCH_BED_OCEAN: return "月夜海浪";
        case PERCH_BED_WIND: return "松林晚风";
        case PERCH_BED_STREAM: return "山涧溪流";
        case PERCH_BED_BIRDS: return "林间鸟鸣";
        case PERCH_BED_FIRE: return "壁炉暖火";
        default: return "";
    }
}

const char *perch_ambient_name_en(perch_ambient_bed_t bed) {
    switch (bed) {
        case PERCH_BED_RAIN: return "Moonlit Rain · Opus";
        case PERCH_BED_OCEAN: return "Moonlit Ocean · Opus";
        case PERCH_BED_WIND: return "Pine Wind · Opus";
        case PERCH_BED_STREAM: return "Night Stream · Opus";
        case PERCH_BED_BIRDS: return "Forest Birds · Opus";
        case PERCH_BED_FIRE: return "Cozy Hearth · Opus";
        default: return "";
    }
}
