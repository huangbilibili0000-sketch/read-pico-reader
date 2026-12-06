/*
 * SPDX-License-Identifier: Apache-2.0
 * 中文：koko 底栏「传书」页：把 Wi‑Fi、热点、U 盘、阅星瞳与 Readest 五种传书方式集中在一页。
 *      各方式仍进入原有页面，本页只负责入口。
 * English: koko tab-bar Transfer page gathering Wi-Fi, hotspot, USB, Yuexingtong and Readest entries.
 *      Each entry opens the existing page; this page only routes.
 */
#include <stdio.h>
#include <string.h>
#if defined(ESP_PLATFORM) && defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize ("Os")
#endif

#include "app.h"
#include "app_transfer_mode.h"
#include "ui_gesture.h"
#include "ui_kit.h"
#include "ui_nav.h"
#include "ui_root_style.h"
#include "display.h"

extern const app_desc_t app_transfer;
extern const app_desc_t app_cloud_sync;
extern const app_desc_t app_readest;

#define HUB_ROWS 5
#define HUB_TOP 196
#define HUB_ROW 156

static EpdRect hub_row(int i) { return (EpdRect){36, HUB_TOP + i * HUB_ROW, 612, HUB_ROW - 16}; }

static bool hub_main_visible(app_ctx_t* ctx) { (void)ctx; return true; }
static bool hub_no_menu(app_ctx_t* ctx) { (void)ctx; return false; }

static void hub_render(app_ctx_t* ctx, uint8_t* fb) {
    (void)ctx;
    ui_clear_page(fb);
    ui_root_background(fb);
    ui_nav_status(fb);
    ui_text_vc(fb, 342, 120, 38, "传书与书库", EPD_DRAW_ALIGN_CENTER, false);
    static const char* const names[HUB_ROWS] = {"Wi-Fi 传输", "热点传输", "U 盘模式", "阅星瞳APP导入", "Readest 书库"};
    static const char* const details[HUB_ROWS] = {"同一网络，手机或电脑传入", "连接阅读器热点，无需路由器",
                                                  "用 USB 数据线连接电脑", "扫码绑定，下载书籍、字体与壁纸",
                                                  "登录 Readest，下载云端 EPUB"};
    static const ui_icon_t icons[HUB_ROWS] = {UI_ICON_WIFI, UI_ICON_RADIO_TOWER, UI_ICON_USB, UI_ICON_DOWNLOAD,
                                              UI_ICON_BOOK_OPEN};
    for (int i = 0; i < HUB_ROWS; ++i) {
        EpdRect r = hub_row(i);
        ui_fill_round_rect(fb, r, 24, UI_GRAY_WHITE);
        ui_draw_control_frame(fb, r, 24, 0x50);
        ui_fill_round_rect(fb, (EpdRect){r.x + 22, r.y + 32, 76, 76}, 20, 0xe8);
        ui_draw_icon(fb, r.x + 60, r.y + 70, 44, icons[i], UI_GRAY_BLACK);
        ui_text_box(fb, (EpdRect){r.x + 120, r.y + 22, 430, 50}, 32, names[i], EPD_DRAW_ALIGN_LEFT, false);
        ui_text_box(fb, (EpdRect){r.x + 120, r.y + 78, 430, 40}, 22, details[i], EPD_DRAW_ALIGN_LEFT, false);
        ui_draw_icon(fb, r.x + r.width - 34, r.y + 70, 28, UI_ICON_CHEVRON_RIGHT, 0x30);
    }
    ui_nav_draw(fb, UI_NAV_TAB_TRANSFER);
}

static app_redraw_t hub_gesture(app_ctx_t* ctx, const ui_gesture_event_t* ev) {
    if (ev->type != UI_GESTURE_TAP) return APP_REDRAW_NONE;
    for (int i = 0; i < HUB_ROWS; ++i) {
        if (!ui_rect_hit(hub_row(i), ev->x0, ev->y0)) continue;
        if (i == 3) { ctx->request_app = &app_cloud_sync; return APP_REDRAW_NONE; }
        if (i == 4) { ctx->request_app = &app_readest; return APP_REDRAW_NONE; }
        if (i == 0) app_transfer_request_wifi_upload();
        else if (i == 1) app_transfer_request_hotspot_start();
        else app_transfer_request_usb_start();
        ctx->request_app = &app_transfer;
        return APP_REDRAW_NONE;
    }
    return APP_REDRAW_NONE;
}

static app_redraw_t hub_key(app_ctx_t* ctx, int key) {
    (void)key;
    ui_nav_request(ctx, 0);
    return APP_REDRAW_NONE;
}

const app_desc_t app_transfer_hub = {
#if KIIKO_BOARD_METALIO47
    .binary_ui = true,
#else
    .binary_ui = false,
#endif
    .title = "传书 Transfer",
    .detail = "传书与书库",
    .enter_full = false,
    .owns_keys = true,
    .menu_handle_enabled = hub_no_menu,
    .main_page_visible = hub_main_visible,
    .persistent_navigation = true,
    .render = hub_render,
    .on_gesture = hub_gesture,
    .on_key = hub_key,
};
