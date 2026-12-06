/* SPDX-License-Identifier: Apache-2.0
 * 中文：轻量底栏边界，绘制和刷新共用，防止局部扫描碰到固定图标。
 * English: Lightweight navigation bounds shared by painting and presentation to protect fixed icons.
 */
#pragma once
#define UI_NAV_TOP 1096
// 只扩大触控热区，不移动图标或改变内容/底栏的刷新边界。
// Expand touch admission only; icons and content/navigation refresh boundaries stay fixed.
#define UI_NAV_TOUCH_TOP (UI_NAV_TOP - 16)
#define UI_NAV_MARKER_TOP (UI_NAV_TOP + 1)
#define UI_NAV_MARKER_BOTTOM (UI_NAV_TOP + 6)
// 内容向内收至32列边界；横条单独短刷或并入快刷，外扩范围均止于图标首笔之前。
// Round content inward to 32 columns; marker-only or fused fast scans end before any icon ink.
#define UI_NAV_REFRESH_END (UI_NAV_TOP & ~31)
#define UI_NAV_MARKER_SCAN_END ((UI_NAV_MARKER_BOTTOM + 31) & ~31)

#define UI_NAV_WIDTH 684
// koko：底栏五格 首页/书架/传书/文件/设置。tab 是页面清单序号，slot 是从左数第几格；传书页清单序号为 4。
// koko: five footer slots Home/Shelf/Transfer/Files/Settings. A tab is the registry index, a slot its column; Transfer is registry 4.
#define UI_NAV_SLOTS 5
#define UI_NAV_TAB_TRANSFER 4
static inline int ui_nav_tab_of_slot(int slot) { static const int t[UI_NAV_SLOTS] = {0, 1, 4, 2, 3}; return slot >= 0 && slot < UI_NAV_SLOTS ? t[slot] : -1; }
static inline int ui_nav_slot_of_tab(int tab) { static const int s[UI_NAV_SLOTS] = {0, 1, 3, 4, 2}; return tab >= 0 && tab < UI_NAV_SLOTS ? s[tab] : -1; }
static inline int ui_nav_slot_center(int slot) { return (slot * 2 + 1) * UI_NAV_WIDTH / (UI_NAV_SLOTS * 2); }
static inline int ui_nav_slot_at(int x) { int slot = x * UI_NAV_SLOTS / UI_NAV_WIDTH; return slot < UI_NAV_SLOTS ? slot : UI_NAV_SLOTS - 1; }
