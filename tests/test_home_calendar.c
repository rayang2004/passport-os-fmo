#include "apps/home/home_calendar.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *read_file_all(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz <= 0) {
        fclose(fp);
        return NULL;
    }
    char *buf = (char *)malloc((size_t)sz + 1);
    assert(buf != NULL);
    size_t n = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    buf[n] = '\0';
    *out_len = n;
    return buf;
}

int main(void) {
    home_cal_reset_dynamic_cache();

    // Leap years and month lengths
    assert(home_cal_is_leap_year(2024));
    assert(!home_cal_is_leap_year(2026));
    assert(home_cal_is_leap_year(2028));
    assert(home_cal_days_in_month(2026, 2) == 28);
    assert(home_cal_days_in_month(2028, 2) == 29);
    assert(home_cal_days_in_month(2026, 12) == 31);

    // Weekdays (Mon=0 .. Sun=6)
    assert(home_cal_weekday_mon0(2026, 12, 5) == 5);
    assert(home_cal_weekday_mon0(2027, 1, 1) == 4);

    // Offline built-in fallback
    home_holiday_countdown_t cd;
    assert(home_cal_next_holiday(2026, 12, 5, &cd));
    assert(cd.valid && !cd.active_now);
    assert(cd.holiday.year == 2027 && cd.holiday.month == 1 && cd.holiday.day == 1);
    assert(strcmp(cd.holiday.name, "元旦") == 0);
    assert(cd.days_until == 27);

    // Real NateScarlet/holiday-cn JSON ingestion (2026 & 2027)
    size_t len26 = 0, len27 = 0;
    char *j26 = read_file_all("/tmp/hol_2026.json", &len26);
    char *j27 = read_file_all("/tmp/hol_2027.json", &len27);
    if (j26 && j27) {
        const int64_t now_epoch = 1796400000LL;
        assert(home_cal_needs_sync(2026, now_epoch));
        assert(home_cal_ingest_holiday_cn_json(j26, len26, 2026, now_epoch));
        assert(home_cal_ingest_holiday_cn_json(j27, len27, 2027, now_epoch));
        assert(!home_cal_needs_sync(2026, now_epoch));
        assert(!home_cal_needs_sync(2027, now_epoch));
        assert(home_cal_needs_sync(2026, now_epoch + 8 * 24 * 3600));

        // Official 2026 makeup workdays (班) & holidays (休)
        const char *nm = NULL;
        assert(home_cal_day_kind(2026, 1, 1, &nm) == HOME_CAL_DAY_HOLIDAY && strcmp(nm, "元旦") == 0);
        assert(home_cal_day_kind(2026, 1, 4, &nm) == HOME_CAL_DAY_WORKDAY && strcmp(nm, "元旦") == 0);
        assert(home_cal_day_kind(2026, 2, 14, &nm) == HOME_CAL_DAY_WORKDAY && strcmp(nm, "春节") == 0);
        assert(home_cal_day_kind(2026, 2, 15, &nm) == HOME_CAL_DAY_HOLIDAY && strcmp(nm, "春节") == 0);

        // Official 2027 makeup workdays (班) & contiguous holiday grouping
        assert(home_cal_day_kind(2027, 1, 31, &nm) == HOME_CAL_DAY_WORKDAY && strcmp(nm, "春节") == 0);
        assert(home_cal_day_kind(2027, 2, 14, &nm) == HOME_CAL_DAY_WORKDAY && strcmp(nm, "春节") == 0);
        assert(home_cal_day_kind(2027, 5, 8, &nm) == HOME_CAL_DAY_WORKDAY && strcmp(nm, "劳动节") == 0);

        home_holiday_countdown_t up[3];
        int n = home_cal_upcoming_holidays(2026, 12, 5, up, 3);
        assert(n == 3);
        assert(strcmp(up[0].holiday.name, "元旦") == 0 && up[0].days_until == 27 && up[0].holiday.duration == 3);
        assert(strcmp(up[1].holiday.name, "春节") == 0 && up[1].holiday.month == 2 && up[1].holiday.day == 5);
        printf("  [OK] Real 2026/2027 holiday-cn JSON (休/班 + grouping): PASS\n");
    }
    free(j26);
    free(j27);

    // Post-2030 fallback still works
    assert(home_cal_next_holiday(2031, 6, 1, &cd));
    assert(cd.valid && strcmp(cd.holiday.name, "国庆") == 0);

    printf("Home calendar & dynamic China holiday sync: PASS\n");
    return 0;
}
