#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    HOME_CAL_DAY_NORMAL = 0,
    HOME_CAL_DAY_HOLIDAY = 1,  // 法定放假 (休)
    HOME_CAL_DAY_WORKDAY = 2,  // 调休补班 (班)
} home_cal_day_kind_t;

typedef struct {
    uint16_t year;
    uint8_t month;      // 1..12
    uint8_t day;        // 1..31
    uint8_t duration;   // holiday length in days (e.g. 3, 5, 7, 8, 9)
    const char *name;   // short Chinese name, e.g. "元旦", "春节"
} home_holiday_t;

typedef struct {
    home_holiday_t holiday;
    int32_t days_until; // 0 if currently inside the holiday, >0 otherwise
    bool active_now;    // true if today falls within [start, start + duration - 1]
    bool valid;
} home_holiday_countdown_t;

// Pure Gregorian calendar helpers (proleptic Gregorian, 0=Mon..6=Sun).
bool home_cal_is_leap_year(int year);
int home_cal_days_in_month(int year, int month);
int home_cal_weekday_mon0(int year, int month, int day);  // 0=Mon .. 6=Sun
int32_t home_cal_days_since_epoch(int year, int month, int day);

// Query day type: normal / official holiday (休) / makeup workday (班).
// Uses dynamically synced NateScarlet/holiday-cn data when available for `year`,
// falling back to the built-in 2025-2030 statutory table.
home_cal_day_kind_t home_cal_day_kind(int year, int month, int day, const char **out_name);
bool home_cal_is_holiday(int year, int month, int day, const char **out_name);

// Find the next (or currently active) official China public holiday from (year, month, day).
bool home_cal_next_holiday(int year, int month, int day, home_holiday_countdown_t *out);

// Fill up to `max_out` upcoming China public holidays starting from (year, month, day).
int home_cal_upcoming_holidays(int year, int month, int day,
                               home_holiday_countdown_t *out, int max_out);

// Zero-heap parser for NateScarlet/holiday-cn YYYY.json (also unit-tested on host).
// Stores parsed year into RAM cache (and NVS when on ESP_PLATFORM).
bool home_cal_ingest_holiday_cn_json(const char *json, size_t len, int expected_year, int64_t now_epoch);

// Reset dynamic RAM cache (for host unit tests).
void home_cal_reset_dynamic_cache(void);

// Dynamic NVS + HTTPS sync lifecycle (no-op stubs on host).
void home_cal_sync_init(void);
bool home_cal_needs_sync(int year, int64_t now_epoch);
// Blocking HTTPS fetch with multi-CDN failover (fastly -> cdn -> gcore jsDelivr).
// Call without holding LVGL lock. Returns true if data was fetched and updated.
bool home_cal_sync_year(int year, int64_t now_epoch);

#ifdef __cplusplus
}
#endif
