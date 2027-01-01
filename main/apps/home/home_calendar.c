#include "apps/home/home_calendar.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "nvs.h"
static const char *kCalTag = "home_cal";
#endif

// Compact holiday name dictionary (shared by built-in and dynamically synced tables)
static const char *const kHolidayNames[] = {
    "假期",   // 0 (fallback)
    "元旦",   // 1
    "春节",   // 2
    "清明",   // 3
    "劳动节", // 4
    "端午",   // 5
    "中秋",   // 6
    "国庆",   // 7
    "国庆中秋", // 8
};

static uint8_t match_holiday_name_id(const char *name, size_t len) {
    if (!name || len == 0) return 0;
    // Match combined first
    if (strstr(name, "国庆") && strstr(name, "中秋")) return 8;
    if (strstr(name, "元旦")) return 1;
    if (strstr(name, "春节")) return 2;
    if (strstr(name, "清明")) return 3;
    if (strstr(name, "劳动")) return 4;
    if (strstr(name, "端午")) return 5;
    if (strstr(name, "中秋")) return 6;
    if (strstr(name, "国庆")) return 7;
    return 0;
}

// Built-in offline fallback table (2025-2030 statutory holidays)
static const home_holiday_t kBuiltinHolidays[] = {
    // 2025
    {2025, 1,  1, 1, "元旦"},
    {2025, 1, 28, 8, "春节"},
    {2025, 4,  4, 3, "清明"},
    {2025, 5,  1, 5, "劳动节"},
    {2025, 5, 31, 3, "端午"},
    {2025, 10, 1, 8, "国庆中秋"},
    // 2026
    {2026, 1,  1, 3, "元旦"},
    {2026, 2, 15, 9, "春节"},
    {2026, 4,  4, 3, "清明"},
    {2026, 5,  1, 5, "劳动节"},
    {2026, 6, 19, 3, "端午"},
    {2026, 9, 25, 3, "中秋"},
    {2026, 10, 1, 7, "国庆"},
    // 2027
    {2027, 1,  1, 3, "元旦"},
    {2027, 2,  5, 8, "春节"},
    {2027, 4,  5, 3, "清明"},
    {2027, 5,  1, 5, "劳动节"},
    {2027, 6,  9, 3, "端午"},
    {2027, 9, 15, 3, "中秋"},
    {2027, 10, 1, 7, "国庆"},
    // 2028
    {2028, 1,  1, 3, "元旦"},
    {2028, 1, 25, 8, "春节"},
    {2028, 4,  4, 3, "清明"},
    {2028, 5,  1, 5, "劳动节"},
    {2028, 5, 28, 3, "端午"},
    {2028, 10, 1, 8, "国庆中秋"},
    // 2029
    {2029, 1,  1, 3, "元旦"},
    {2029, 2, 12, 8, "春节"},
    {2029, 4,  4, 3, "清明"},
    {2029, 5,  1, 5, "劳动节"},
    {2029, 6, 16, 3, "端午"},
    {2029, 9, 22, 3, "中秋"},
    {2029, 10, 1, 7, "国庆"},
    // 2030
    {2030, 1,  1, 3, "元旦"},
    {2030, 2,  2, 8, "春节"},
    {2030, 4,  5, 3, "清明"},
    {2030, 5,  1, 5, "劳动节"},
    {2030, 6,  5, 3, "端午"},
    {2030, 9, 12, 3, "中秋"},
    {2030, 10, 1, 7, "国庆"},
};
static const size_t kBuiltinCount = sizeof(kBuiltinHolidays) / sizeof(kBuiltinHolidays[0]);

// Dynamic synced cache for up to 2 years (e.g. current year + next year).
// Each day record is 3 bytes -> 48 entries = 144 bytes + 16B header = 160 bytes/year.
#define HOME_CAL_DYN_SLOTS 2
#define HOME_CAL_MAX_DAYS  48
#define HOME_CAL_SYNC_PERIOD_SEC (7 * 24 * 3600)
#define HOME_CAL_NVS_MAGIC 0x48434E31u  // "HCN1"

typedef struct __attribute__((packed)) {
    uint8_t month;
    uint8_t day;
    uint8_t flags;  // bit 0: is_off_day (1=休, 0=班), bits 1..7: holiday_name_id
} cal_dyn_day_t;

typedef struct {
    uint32_t magic;
    uint16_t year;
    uint8_t count;
    uint8_t reserved;
    int64_t updated_at;
    cal_dyn_day_t days[HOME_CAL_MAX_DAYS];
} cal_dyn_year_t;

static cal_dyn_year_t s_dyn[HOME_CAL_DYN_SLOTS];

static const cal_dyn_year_t *find_dyn_year(int year) {
    for (int i = 0; i < HOME_CAL_DYN_SLOTS; ++i) {
        if (s_dyn[i].magic == HOME_CAL_NVS_MAGIC && s_dyn[i].year == (uint16_t)year && s_dyn[i].count > 0) {
            return &s_dyn[i];
        }
    }
    return NULL;
}

static int alloc_dyn_slot(int year) {
    for (int i = 0; i < HOME_CAL_DYN_SLOTS; ++i) {
        if (s_dyn[i].magic == HOME_CAL_NVS_MAGIC && s_dyn[i].year == (uint16_t)year) return i;
    }
    for (int i = 0; i < HOME_CAL_DYN_SLOTS; ++i) {
        if (s_dyn[i].magic != HOME_CAL_NVS_MAGIC || s_dyn[i].count == 0) return i;
    }
    // Evict older year
    return (s_dyn[0].year <= s_dyn[1].year) ? 0 : 1;
}

bool home_cal_is_leap_year(int year) {
    return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

int home_cal_days_in_month(int year, int month) {
    static const uint8_t kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12) return 30;
    if (month == 2 && home_cal_is_leap_year(year)) return 29;
    return kDays[month - 1];
}

int32_t home_cal_days_since_epoch(int year, int month, int day) {
    int y = year - (month <= 2 ? 1 : 0);
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned m = (unsigned)month;
    unsigned doy = (153u * (m + (m > 2u ? (unsigned)-3 : 9u)) + 2u) / 5u + (unsigned)day - 1u;
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return (int32_t)(era * 146097 + (int)doe - 719468);
}

int home_cal_weekday_mon0(int year, int month, int day) {
    int32_t d = home_cal_days_since_epoch(year, month, day);
    int w = (int)((d + 3) % 7);
    if (w < 0) w += 7;
    return w;
}

home_cal_day_kind_t home_cal_day_kind(int year, int month, int day, const char **out_name) {
    const cal_dyn_year_t *dy = find_dyn_year(year);
    if (dy) {
        for (uint8_t i = 0; i < dy->count; ++i) {
            if (dy->days[i].month == (uint8_t)month && dy->days[i].day == (uint8_t)day) {
                uint8_t nid = dy->days[i].flags >> 1;
                if (nid >= sizeof(kHolidayNames) / sizeof(kHolidayNames[0])) nid = 0;
                if (out_name) *out_name = kHolidayNames[nid];
                return (dy->days[i].flags & 1u) ? HOME_CAL_DAY_HOLIDAY : HOME_CAL_DAY_WORKDAY;
            }
        }
        return HOME_CAL_DAY_NORMAL;
    }

    const int32_t target = home_cal_days_since_epoch(year, month, day);
    for (size_t i = 0; i < kBuiltinCount; ++i) {
        const home_holiday_t *h = &kBuiltinHolidays[i];
        const int32_t start = home_cal_days_since_epoch(h->year, h->month, h->day);
        if (target >= start && target <= start + (int32_t)h->duration - 1) {
            if (out_name) *out_name = h->name;
            return HOME_CAL_DAY_HOLIDAY;
        }
    }
    return HOME_CAL_DAY_NORMAL;
}

bool home_cal_is_holiday(int year, int month, int day, const char **out_name) {
    return home_cal_day_kind(year, month, day, out_name) == HOME_CAL_DAY_HOLIDAY;
}

// Collect holiday blocks for one year (preferring dynamic synced data if present).
static int collect_year_holidays(int year, home_holiday_t *out, int max_out) {
    int n = 0;
    const cal_dyn_year_t *dy = find_dyn_year(year);
    if (dy) {
        // Group contiguous isOffDay==1 entries into multi-day holiday blocks
        int i = 0;
        while (i < dy->count && n < max_out) {
            if ((dy->days[i].flags & 1u) == 0) {
                ++i;
                continue;
            }
            const uint8_t m0 = dy->days[i].month;
            const uint8_t d0 = dy->days[i].day;
            uint8_t nid = dy->days[i].flags >> 1;
            int32_t prev = home_cal_days_since_epoch(year, m0, d0);
            uint8_t dur = 1;
            int j = i + 1;
            while (j < dy->count) {
                if ((dy->days[j].flags & 1u) == 0) {
                    ++j;
                    continue;
                }
                int32_t cur = home_cal_days_since_epoch(year, dy->days[j].month, dy->days[j].day);
                if (cur == prev + 1) {
                    prev = cur;
                    ++dur;
                    // If National Day + Mid-Autumn are merged into one break
                    uint8_t nid2 = dy->days[j].flags >> 1;
                    if ((nid == 7 && nid2 == 6) || (nid == 6 && nid2 == 7)) nid = 8;
                    ++j;
                } else {
                    break;
                }
            }
            if (nid >= sizeof(kHolidayNames) / sizeof(kHolidayNames[0])) nid = 0;
            out[n].year = (uint16_t)year;
            out[n].month = m0;
            out[n].day = d0;
            out[n].duration = dur;
            out[n].name = kHolidayNames[nid];
            ++n;
            i = j;
        }
        return n;
    }

    // Fallback to built-in table for `year`
    for (size_t i = 0; i < kBuiltinCount && n < max_out; ++i) {
        if (kBuiltinHolidays[i].year == (uint16_t)year) {
            out[n++] = kBuiltinHolidays[i];
        }
    }
    if (n > 0) return n;

    // Fallback beyond 2030: fixed Gregorian statutory holidays
    static const struct { uint8_t m; uint8_t d; uint8_t dur; const char *name; } kFixed[] = {
        {1, 1, 3, "元旦"}, {4, 5, 3, "清明"}, {5, 1, 5, "劳动节"}, {10, 1, 7, "国庆"},
    };
    for (size_t i = 0; i < 4 && n < max_out; ++i) {
        out[n].year = (uint16_t)year;
        out[n].month = kFixed[i].m;
        out[n].day = kFixed[i].d;
        out[n].duration = kFixed[i].dur;
        out[n].name = kFixed[i].name;
        ++n;
    }
    return n;
}

int home_cal_upcoming_holidays(int year, int month, int day,
                               home_holiday_countdown_t *out, int max_out) {
    if (!out || max_out <= 0 || year < 2000 || month < 1 || month > 12 || day < 1 || day > 31) {
        return 0;
    }
    const int32_t today = home_cal_days_since_epoch(year, month, day);
    int count = 0;

    for (int y = year; y <= year + 1 && count < max_out; ++y) {
        home_holiday_t blocks[12];
        int nb = collect_year_holidays(y, blocks, 12);
        for (int i = 0; i < nb && count < max_out; ++i) {
            const int32_t start = home_cal_days_since_epoch(blocks[i].year, blocks[i].month, blocks[i].day);
            const int32_t end = start + (int32_t)blocks[i].duration - 1;
            if (today > end) continue;
            out[count].holiday = blocks[i];
            if (today >= start) {
                out[count].days_until = 0;
                out[count].active_now = true;
            } else {
                out[count].days_until = start - today;
                out[count].active_now = false;
            }
            out[count].valid = true;
            ++count;
        }
    }
    return count;
}

bool home_cal_next_holiday(int year, int month, int day, home_holiday_countdown_t *out) {
    if (!out) return false;
    out->valid = false;
    return home_cal_upcoming_holidays(year, month, day, out, 1) == 1;
}

// Zero-heap parser for NateScarlet/holiday-cn YYYY.json:
//   "days": [ { "name": "元旦", "date": "2026-01-01", "isOffDay": true }, ... ]
static const char *find_str_n(const char *hay, const char *end, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0) return hay;
    for (const char *p = hay; p + nlen <= end; ++p) {
        if (memcmp(p, needle, nlen) == 0) return p;
    }
    return NULL;
}

static bool parse_2digits(const char *p, int *out) {
    if (p[0] < '0' || p[0] > '9' || p[1] < '0' || p[1] > '9') return false;
    *out = (p[0] - '0') * 10 + (p[1] - '0');
    return true;
}

static void save_dyn_slot_nvs(int slot) {
#ifdef ESP_PLATFORM
    nvs_handle_t h = 0;
    if (nvs_open("holiday", NVS_READWRITE, &h) != ESP_OK) return;
    char key[8];
    snprintf(key, sizeof(key), "y%d", slot);
    nvs_set_blob(h, key, &s_dyn[slot], sizeof(cal_dyn_year_t));
    nvs_commit(h);
    nvs_close(h);
#else
    (void)slot;
#endif
}

bool home_cal_ingest_holiday_cn_json(const char *json, size_t len, int expected_year, int64_t now_epoch) {
    if (!json || len < 32 || expected_year < 2020 || expected_year > 2099) return false;
    const char *end = json + len;
    const char *days_pos = find_str_n(json, end, "\"days\"");
    if (!days_pos) return false;
    const char *arr = find_str_n(days_pos, end, "[");
    if (!arr) return false;

    cal_dyn_year_t parsed;
    memset(&parsed, 0, sizeof(parsed));
    parsed.magic = HOME_CAL_NVS_MAGIC;
    parsed.year = (uint16_t)expected_year;
    parsed.updated_at = now_epoch;

    const char *p = arr + 1;
    while (p < end && parsed.count < HOME_CAL_MAX_DAYS) {
        const char *obj_start = find_str_n(p, end, "{");
        if (!obj_start) break;
        const char *obj_end = find_str_n(obj_start + 1, end, "}");
        if (!obj_end) break;

        // Parse "name": "..."
        char name_buf[32] = {0};
        const char *np = find_str_n(obj_start, obj_end, "\"name\"");
        if (np) {
            const char *q1 = find_str_n(np + 6, obj_end, "\"");
            if (q1) {
                const char *q2 = find_str_n(q1 + 1, obj_end, "\"");
                if (q2 && q2 > q1 + 1) {
                    size_t n = (size_t)(q2 - (q1 + 1));
                    if (n >= sizeof(name_buf)) n = sizeof(name_buf) - 1;
                    memcpy(name_buf, q1 + 1, n);
                    name_buf[n] = '\0';
                }
            }
        }

        // Parse "date": "YYYY-MM-DD"
        int yy = 0, mm = 0, dd = 0;
        bool date_ok = false;
        const char *dp = find_str_n(obj_start, obj_end, "\"date\"");
        if (dp) {
            const char *q1 = find_str_n(dp + 6, obj_end, "\"");
            if (q1 && q1 + 11 <= obj_end && q1[5] == '-' && q1[8] == '-') {
                int y1 = 0, y2 = 0;
                if (parse_2digits(q1 + 1, &y1) && parse_2digits(q1 + 3, &y2) &&
                    parse_2digits(q1 + 6, &mm) && parse_2digits(q1 + 9, &dd)) {
                    yy = y1 * 100 + y2;
                    date_ok = (yy == expected_year && mm >= 1 && mm <= 12 && dd >= 1 && dd <= 31);
                }
            }
        }

        // Parse "isOffDay": true/false
        bool off_ok = false;
        bool is_off = false;
        const char *op = find_str_n(obj_start, obj_end, "\"isOffDay\"");
        if (op) {
            const char *colon = find_str_n(op + 10, obj_end, ":");
            if (colon) {
                if (find_str_n(colon + 1, obj_end, "true")) {
                    is_off = true;
                    off_ok = true;
                } else if (find_str_n(colon + 1, obj_end, "false")) {
                    is_off = false;
                    off_ok = true;
                }
            }
        }

        if (date_ok && off_ok) {
            uint8_t nid = match_holiday_name_id(name_buf, strlen(name_buf));
            parsed.days[parsed.count].month = (uint8_t)mm;
            parsed.days[parsed.count].day = (uint8_t)dd;
            parsed.days[parsed.count].flags = (uint8_t)((nid << 1) | (is_off ? 1u : 0u));
            ++parsed.count;
        }
        p = obj_end + 1;
    }

    if (parsed.count < 10) return false;  // Sanity check: valid China year has ~30-45 entries

    int slot = alloc_dyn_slot(expected_year);
    s_dyn[slot] = parsed;
    save_dyn_slot_nvs(slot);
    return true;
}

void home_cal_reset_dynamic_cache(void) {
    memset(s_dyn, 0, sizeof(s_dyn));
}

void home_cal_sync_init(void) {
#ifdef ESP_PLATFORM
    nvs_handle_t h = 0;
    if (nvs_open("holiday", NVS_READONLY, &h) != ESP_OK) return;
    for (int i = 0; i < HOME_CAL_DYN_SLOTS; ++i) {
        char key[8];
        snprintf(key, sizeof(key), "y%d", i);
        cal_dyn_year_t tmp;
        size_t sz = sizeof(tmp);
        if (nvs_get_blob(h, key, &tmp, &sz) == ESP_OK &&
            sz == sizeof(tmp) && tmp.magic == HOME_CAL_NVS_MAGIC &&
            tmp.count > 0 && tmp.count <= HOME_CAL_MAX_DAYS) {
            s_dyn[i] = tmp;
            ESP_LOGI(kCalTag, "Loaded NVS holiday cache: year=%u count=%u",
                     (unsigned)tmp.year, (unsigned)tmp.count);
        }
    }
    nvs_close(h);
#endif
}

bool home_cal_needs_sync(int year, int64_t now_epoch) {
    if (year < 2025 || year > 2099 || now_epoch < 1700000000LL) return false;
    const cal_dyn_year_t *dy = find_dyn_year(year);
    if (!dy) return true;
    return (now_epoch - dy->updated_at) >= HOME_CAL_SYNC_PERIOD_SEC;
}

bool home_cal_sync_year(int year, int64_t now_epoch) {
#ifdef ESP_PLATFORM
    static const char *const kHosts[] = {
        "fastly.jsdelivr.net",
        "cdn.jsdelivr.net",
        "gcore.jsdelivr.net",
    };
    enum { kMaxJsonBytes = 8192 };
    char *buf = (char *)malloc(kMaxJsonBytes);
    if (!buf) return false;

    bool ok = false;
    for (size_t hi = 0; hi < sizeof(kHosts) / sizeof(kHosts[0]) && !ok; ++hi) {
        char url[128];
        snprintf(url, sizeof(url),
                 "https://%s/gh/NateScarlet/holiday-cn@master/%d.json",
                 kHosts[hi], year);

        esp_http_client_config_t cfg = {0};
        cfg.url = url;
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
        cfg.timeout_ms = 10000;
        cfg.buffer_size = 1024;
        cfg.disable_auto_redirect = false;

        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (!client) continue;

        if (esp_http_client_open(client, 0) == ESP_OK) {
            (void)esp_http_client_fetch_headers(client);
            int status = esp_http_client_get_status_code(client);
            if (status == 200) {
                size_t total = 0;
                while (total + 1 < kMaxJsonBytes) {
                    int r = esp_http_client_read(client, buf + total, (int)(kMaxJsonBytes - 1 - total));
                    if (r <= 0) break;
                    total += (size_t)r;
                }
                buf[total] = '\0';
                if (home_cal_ingest_holiday_cn_json(buf, total, year, now_epoch)) {
                    ESP_LOGI(kCalTag, "Synced %d China holidays from %s (%u B)",
                             year, kHosts[hi], (unsigned)total);
                    ok = true;
                }
            } else {
                ESP_LOGW(kCalTag, "Holiday sync %d HTTP %d from %s", year, status, kHosts[hi]);
            }
            esp_http_client_close(client);
        }
        esp_http_client_cleanup(client);
    }

    free(buf);
    return ok;
#else
    (void)year;
    (void)now_epoch;
    return false;
#endif
}
