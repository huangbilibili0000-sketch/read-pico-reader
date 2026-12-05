/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * 中文：koko 电量记录实现；行格式：开机秒数,本地时间,百分比,电压mV,充电(1/0)。超过 512 KB 轮换为 .old。
 * English: koko battery log; row format: uptime_s,local_time,percent,mV,charging(1/0). Rotates to .old past 512 KB.
 */
#include "battery_log.h"
#include <stdbool.h>
#include <stdio.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "read_pico_pmu.h"
#include "read_pico_sd.h"
#include "usb_storage.h"

#define BATTERY_LOG_PATH "/sdcard/battery_log.csv"
#define BATTERY_LOG_OLD "/sdcard/battery_log.old.csv"
#define BATTERY_LOG_MAX (512L * 1024L)
#define BATTERY_LOG_PERIOD_MS (10LL * 60LL * 1000LL)

static int s_last_percent = -2;
static int s_last_charging = -1;
static int64_t s_last_write_ms, s_last_check_ms;

void battery_log_poll(int64_t now_ms) {
    if (now_ms - s_last_check_ms < 5000) return;
    s_last_check_ms = now_ms;
    if (usb_storage_active() || !read_pico_sd_io_ready()) return;
    const pmu_snapshot_t *pmu = read_pico_pmu_get();
    int percent = pmu_battery_percent(pmu);
    if (percent < 0) return;
    int charging = pmu_battery_charging(pmu) ? 1 : 0;
    bool changed = percent != s_last_percent || charging != s_last_charging;
    if (!changed && now_ms - s_last_write_ms < BATTERY_LOG_PERIOD_MS) return;
    struct stat st;
    bool fresh = stat(BATTERY_LOG_PATH, &st) != 0;
    if (!fresh && st.st_size > BATTERY_LOG_MAX) {
        unlink(BATTERY_LOG_OLD);
        rename(BATTERY_LOG_PATH, BATTERY_LOG_OLD);
        fresh = true;
    }
    FILE *file = fopen(BATTERY_LOG_PATH, "a");
    if (!file) return;
    if (fresh) fputs("uptime_s,local_time,percent,mv,charging\n", file);
    char stamp[24] = "";
    time_t now = time(NULL);
    struct tm tm;
    if (now > 1700000000 && localtime_r(&now, &tm)) strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tm);
    fprintf(file, "%lld,%s,%d,%u,%d\n", (long long)(now_ms / 1000), stamp, percent,
            (unsigned)(pmu ? pmu->battery_mv : 0), charging);
    fclose(file);
    s_last_percent = percent;
    s_last_charging = charging;
    s_last_write_ms = now_ms;
}
