/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * 中文：koko 电量记录：百分比或充电状态变化时，以及每10分钟，在 TF 根目录 battery_log.csv 追加一行，
 *      供用户回报放电曲线。不写电池/充电芯片。
 * English: koko battery log: append one line to TF-root battery_log.csv whenever the percentage or
 *      charging state changes, and every 10 minutes, so the user can report the discharge curve.
 *      Never writes the gauge or charger.
 */
#pragma once
#include <stdint.h>

/// 主循环每轮调用；内部限速，USB 独占或卡未就绪时不碰卡。
/// Call every loop iteration; internally rate-limited and skips the card during USB ownership or when not ready.
void battery_log_poll(int64_t now_ms);
