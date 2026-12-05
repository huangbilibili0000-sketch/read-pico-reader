/* SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0
 * 中文：共享系统文案语言，不读取或改写用户书名、正文、路径及网络名称。
 * English: Shared UI language; never rewrite user titles, text, paths or network names.
 */
#pragma once
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
void ui_locale_set_english(bool english);
bool ui_locale_english(void);
/// koko：繁体中文界面（英文优先）。/ koko: Traditional Chinese UI (English takes priority).
void ui_locale_set_traditional(bool traditional);
bool ui_locale_traditional(void);
/// koko：RAM 文字逐字转繁体（仅繁体模式）。/ koko: in-place per-character Traditional conversion (Traditional mode only).
void ui_locale_hant_inplace(char *text);
/// 仅翻译只读固件字符串；RAM用户数据原样返回。/ Translate only readonly firmware literals; preserve RAM data.
const char *ui_tr(const char *literal);
#ifdef __cplusplus
}
#endif
