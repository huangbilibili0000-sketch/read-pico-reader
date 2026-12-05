/*
 * SPDX-FileCopyrightText: 2026 mindreset (layout derived from app_cloud_sync.c)
 * SPDX-License-Identifier: Apache-2.0
 *
 * 中文：Readest 书库页：先复用 WiFi 配网页确认联网；未登录显示登录二维码与核对代码；
 *       登录后列出云端 EPUB（每页5行，云端每次20本），点书名下载到书架；可刷新、翻云端页、登出。
 * English: Readest library page: reuse WiFi provisioning, then show the sign-in QR and code while
 *       unlinked; once linked, list cloud EPUBs (5 rows per screen, 20 per server page) and download
 *       a tapped title to the shelf; refresh, page the server list or sign out.
 *
 * 冻结：只在用户点选后下载；登出只删卡上密钥；render 只绘制。
 * Frozen: download only on an explicit tap; sign-out deletes the card key only; render paints only.
 */
#include <stdio.h>
#if defined(ESP_PLATFORM) && defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize ("Os")
#endif
#include <string.h>

#include "app.h"
#include "app_registry.h"
#include "app_transfer_mode.h"
#include "read_pico_transfer.h"
#include "book_store.h"
#include "book_readest_sync.h"
#include "book_progress.h"
#include <strings.h>
#include <sys/stat.h>
#include "ui_gesture.h"
#include "ui_kit.h"
#include "ui_nav.h"
#include "ui_wifi_qr.h"
#include "ui_keyboard.h"
#include "ui_text_input.h"
#include "book_library.h"
#include "display.h"
#include "e0470_epaper_waveform.h"
// koko：界面消息按当前语言（含繁体）构造。/ koko: build UI messages in the active language, Traditional included.
#ifdef KIIKO_UI_LOCALIZATION
#include "ui_locale_format.h"
#endif

#define RD_ROWS 5
#define RD_ROW_TOP 220
#define RD_ROW_STEP 120
#define RD_ROW_HEIGHT 104
#define RD_QR_AREA ((EpdRect){142, 180, 400, 400})
#define RD_LOGIN_RECT ((EpdRect){180, 976, 324, 84})
#define RD_REFRESH_RECT ((EpdRect){36, 976, 184, 84})
#define RD_MORE_RECT ((EpdRect){250, 976, 184, 84})
#define RD_LOGOUT_RECT ((EpdRect){464, 976, 184, 84})
// koko：书库搜索。/ koko: catalog search.
#define RD_SEARCH_RECT ((EpdRect){530, 79, 118, 56})
#define RD_FIELD_RECT ((EpdRect){36, 242, 612, 82})
#define RD_CLEAR_RECT ((EpdRect){36, 458, 220, 66})

extern const app_desc_t app_transfer;

static int s_page;
static bool s_wifi_stage, s_wifi_live, s_resume_refresh;
static unsigned s_seen_revision, s_seen_imports;
// koko：书库读完后，把最近读的书和 Readest 同步章节进度。/ koko: after listing, sync the last-read book's chapter progress.
static bool s_progress_started;
static char s_progress_note[64];
static char s_qr[256];
static bool s_search;
static char s_query_draft[64];
static ui_text_edit_t s_query_input;
static EpdRect s_input_area;
static bool s_input_layout, s_input_settle;

static EpdRect row_rect(int index) {
    return (EpdRect){36, RD_ROW_TOP + index * RD_ROW_STEP, 612, RD_ROW_HEIGHT};
}

static void fit_utf8(char* out, size_t cap, const char* in, size_t max_bytes) {
    if (!out || !cap) return;
    size_t bytes = 0;
    const unsigned char* p = (const unsigned char*)(in ? in : "");
    while (*p) {
        size_t length = *p < 0x80 ? 1 : (*p < 0xE0 ? 2 : (*p < 0xF0 ? 3 : 4));
        if (bytes + length > max_bytes || bytes + length + 1 >= cap) break;
        memcpy(out + bytes, p, length);
        bytes += length;
        p += length;
    }
    if (*p && bytes + 4 < cap) {
        memcpy(out + bytes, "…", 3);
        bytes += 3;
    }
    out[bytes] = 0;
}

static void sync_qr(const readest_sync_status_t* status) {
    const char* want = status->linked ? "" : status->qr;
    if (!strcmp(s_qr, want)) return;
    snprintf(s_qr, sizeof(s_qr), "%s", want);
    if (s_qr[0]) ui_wifi_qr_prepare_text(s_qr);
    else ui_wifi_qr_clear();
}

// 复用传输页的配网流程，返回时保留来源。/ Embed the transfer page's provisioning flow.
static void rd_wifi_open(app_ctx_t* ctx) {
    s_wifi_stage = s_wifi_live = true;
    app_transfer_request_wifi_setup();
    if (app_transfer.on_enter) app_transfer.on_enter(ctx);
}
static void rd_wifi_close(app_ctx_t* ctx) {
    if (s_wifi_live && app_transfer.on_exit) app_transfer.on_exit(ctx);
    s_wifi_live = false;
}
static bool rd_navigation_visible(app_ctx_t* ctx) {
    (void)ctx;
    return s_wifi_stage;
}
static bool rd_present(app_ctx_t* ctx, app_redraw_t redraw) {
    if (s_wifi_live) return app_transfer.present && app_transfer.present(ctx, redraw);
    if (!s_search || redraw != APP_REDRAW_AREA) return false;
#if KIIKO_BOARD_METALIO47
    display_monochrome_content(ctx->fb);
#endif
    if (s_input_settle) {
        guard_draw_result(ctx->hl, update_display_area_full_with(ctx->hl, &E0470_WAVEFORM, MODE_GL16, s_input_area));
        s_input_settle = false;
        return true;
    }
    guard_draw_result(ctx->hl, update_display_area_diff_with(ctx->hl,
        s_input_layout ? &E0470_WAVEFORM : &E0470_FOLLOW_WAVEFORM, s_input_layout ? MODE_GL16 : MODE_DU, s_input_area));
    return true;
}
static app_redraw_t search_paint(app_ctx_t* ctx, bool field) {
    ui_keyboard_update_t update = ui_keyboard_update(ctx->fb, UI_SYSTEM_KEYBOARD_TOP, RD_FIELD_RECT, 29, false, NULL, field);
    s_input_area = update.area; s_input_layout = update.layout; s_input_settle = update.settle;
    return update.area.width ? APP_REDRAW_AREA : APP_REDRAW_NONE;
}
static void search_open(void) {
    readest_sync_get_query(s_query_draft, sizeof(s_query_draft));
    ui_text_edit_init(&s_query_input, s_query_draft, sizeof(s_query_draft));
    ui_text_edit_place(&s_query_input, strlen(s_query_draft));
    ui_keyboard_begin(&s_query_input, false);
    s_search = true;
}
static app_redraw_t search_apply(void) {
    ui_keyboard_end();
    s_search = false;
    readest_sync_set_query(s_query_draft);
    s_page = 0;
    if (!readest_sync_busy()) readest_sync_start(1);
    return APP_REDRAW_FULL;
}
static bool rd_back_swipe_area(app_ctx_t* ctx, const ui_gesture_event_t* event) {
    return !s_wifi_live || !app_transfer.back_swipe_area || app_transfer.back_swipe_area(ctx, event);
}
static app_redraw_t rd_key(app_ctx_t* ctx, int key) {
    if (s_wifi_live && app_transfer.on_key) return app_transfer.on_key(ctx, key);
    if (s_search) { ui_keyboard_end(); s_search = false; return APP_REDRAW_FULL; }
    ctx->request_return = true;
    return APP_REDRAW_NONE;
}

static void rd_enter(app_ctx_t* ctx) {
    s_seen_revision = 0;
    s_progress_started = false;
    s_progress_note[0] = 0;
    s_page = 0;
    s_resume_refresh = false;
    s_seen_imports = readest_sync_import_count();
    rd_wifi_open(ctx);
}

static void rd_exit(app_ctx_t* ctx) {
    if (s_search) { ui_keyboard_end(); s_search = false; }
    rd_wifi_close(ctx);
    s_wifi_stage = false;
    if (readest_sync_import_count() != s_seen_imports) book_store_notify_changed();
    readest_sync_close();
    ui_wifi_qr_clear();
    s_qr[0] = 0;
}

static void rd_media_lost(app_ctx_t* ctx) {
    if (s_search) { ui_keyboard_end(); s_search = false; }
    rd_wifi_close(ctx);
    s_wifi_stage = false;
    s_resume_refresh = false;
    readest_sync_close();
    ui_wifi_qr_clear();
    s_qr[0] = 0;
}

static void rd_before_lock(app_ctx_t* ctx) {
    rd_wifi_close(ctx);
    s_wifi_stage = true;
    s_resume_refresh = true;
    readest_sync_cancel_join();
}

static void draw_row(uint8_t* fb, int index, const readest_book_t* book) {
    EpdRect r = row_rect(index);
    ui_fill_round_rect(fb, r, 22, UI_GRAY_WHITE);
    ui_draw_control_frame(fb, r, 22, 0x70);
    char title[120];
    fit_utf8(title, sizeof(title), book->title, 66);
    ui_text_box(fb, (EpdRect){r.x + 24, r.y + 12, r.width - 200, 42}, 21, title, EPD_DRAW_ALIGN_LEFT, false);

    char right[32];
    if (book->downloading) {
        if (book->received >= 1024u * 1024u)
            snprintf(right, sizeof(right), "%.1f MB", (double)book->received / (1024.0 * 1024.0));
        else
            snprintf(right, sizeof(right), "%u KB", (unsigned)(book->received / 1024u));
    } else if (book->failed) {
        snprintf(right, sizeof(right), "下载失败");
    } else if (book->imported) {
        snprintf(right, sizeof(right), "已在书架");
    } else {
        snprintf(right, sizeof(right), "点击下载");
    }
    ui_text_box(fb, (EpdRect){r.x + r.width - 172, r.y + 12, 148, 42}, 20, right, EPD_DRAW_ALIGN_RIGHT, false);

    int line_x = r.x + 24, line_y = r.y + 64, line_w = r.width - 48;
    if (book->failed) {
        ui_text_box(fb, (EpdRect){line_x, line_y - 4, line_w, 36}, 18, book->error[0] ? book->error : "下载失败",
                    EPD_DRAW_ALIGN_LEFT, false);
    } else if (book->downloading) {
        ui_text_box(fb, (EpdRect){line_x, line_y - 4, line_w, 36}, 18, "正在下载…", EPD_DRAW_ALIGN_LEFT, false);
    } else {
        char author[96];
        fit_utf8(author, sizeof(author), book->author[0] ? book->author : "未知作者", 60);
        ui_text_box(fb, (EpdRect){line_x, line_y - 4, line_w, 36}, 18, author, EPD_DRAW_ALIGN_LEFT, false);
    }
}

static void render(app_ctx_t* ctx, uint8_t* fb) {
    if (s_wifi_live) {
        app_transfer.render(ctx, fb);
        return;
    }
    if (s_wifi_stage) {
        ui_clear_page(fb);
        ui_nav_status(fb);
        ui_text_vc(fb, 342, 430, 24, "正在准备 WiFi 连接…", EPD_DRAW_ALIGN_CENTER, false);
        return;
    }
    if (s_search) {
        ui_clear_page(fb);
        ui_nav_status(fb);
        ui_nav_back(fb, 36, 79);
        ui_text_box(fb, (EpdRect){120, 79, 380, 66}, 34, "搜索书库", EPD_DRAW_ALIGN_CENTER, false);
        ui_text_box(fb, (EpdRect){530, 79, 118, 66}, 26, "搜索", EPD_DRAW_ALIGN_CENTER, false);
        ui_text_input_draw(fb, &s_query_input, RD_FIELD_RECT, 29, false, NULL);
        ui_text_box(fb, (EpdRect){36, 352, 612, 84}, 22, "输入书名或作者，留空显示全部", EPD_DRAW_ALIGN_LEFT, false);
        ui_draw_button(fb, RD_CLEAR_RECT, "清除搜索", false);
        ui_keyboard_draw(fb, UI_SYSTEM_KEYBOARD_TOP);
        return;
    }
    readest_sync_status_t status;
    readest_sync_get_status(&status);
    char query[64];
    readest_sync_get_query(query, sizeof(query));

    ui_clear_page(fb);
    ui_nav_status(fb);
    ui_nav_back(fb, 36, 79);
    ui_text_vc(fb, 342, 107, 34, "Readest 书库", EPD_DRAW_ALIGN_CENTER, false);
    if (status.linked) ui_draw_button(fb, RD_SEARCH_RECT, "搜索", false);
    if (status.message[0])
        ui_text_box(fb, (EpdRect){36, 138, 612, 40}, 20, status.message, EPD_DRAW_ALIGN_CENTER, false);
    if (s_progress_note[0])
        ui_text_box(fb, (EpdRect){36, 176, 612, 34}, 18, s_progress_note, EPD_DRAW_ALIGN_CENTER, false);
    else if (query[0] && status.linked) {
        char line[96];
        snprintf(line, sizeof(line), "搜索：%s", query);
        ui_text_box(fb, (EpdRect){36, 176, 612, 34}, 18, line, EPD_DRAW_ALIGN_CENTER, false);
    }

    if (!status.linked) {
        if (s_qr[0]) {
            ui_wifi_qr_draw(fb, RD_QR_AREA);
            char code[48];
            snprintf(code, sizeof(code), "代码 %s", status.user_code);
            ui_text_vc(fb, 342, 640, 40, code, EPD_DRAW_ALIGN_CENTER, false);
            ui_text_vc(fb, 342, 720, 20, "手机扫码登录 Readest，核对代码后按 Link Reader", EPD_DRAW_ALIGN_CENTER, false);
            ui_text_vc(fb, 342, 770, 18, "或在浏览器打开 web.readest.com/link 输入代码", EPD_DRAW_ALIGN_CENTER, false);
        } else {
            ui_text_vc(fb, 342, 430, 24, status.busy ? "正在申请登录码…" : "点下方按钮登录 Readest",
                       EPD_DRAW_ALIGN_CENTER, false);
            ui_text_vc(fb, 342, 500, 19, "登录后可下载 Readest 云端书库里的 EPUB", EPD_DRAW_ALIGN_CENTER, false);
        }
        ui_draw_button(fb, RD_LOGIN_RECT, status.busy ? (s_qr[0] ? "等待手机确认…" : "连接中…") : "登录 Readest", false);
        return;
    }

    int count = readest_sync_book_count();
    if (!count) {
        ui_text_vc(fb, 342, 430, 24, status.busy ? "正在读取 Readest 书库…" : query[0] ? "找不到符合的书" : "这一页没有书",
                   EPD_DRAW_ALIGN_CENTER, false);
        ui_text_vc(fb, 342, 500, 19, query[0] ? "可点右上角搜索换个关键词" : "先在 Readest App 把 EPUB 上传到云端",
                   EPD_DRAW_ALIGN_CENTER, false);
    } else {
        if (status.username[0] && !query[0] && !s_progress_note[0]) {
            char who[96];
            snprintf(who, sizeof(who), "账号 %s", status.username);
            ui_text_vc(fb, 342, 192, 17, who, EPD_DRAW_ALIGN_CENTER, false);
        }
        int pages = (count + RD_ROWS - 1) / RD_ROWS;
        if (s_page >= pages) s_page = pages - 1;
        int shown = count - s_page * RD_ROWS;
        if (shown > RD_ROWS) shown = RD_ROWS;
        for (int i = 0; i < shown; ++i) {
            readest_book_t book;
            if (!readest_sync_book_get(s_page * RD_ROWS + i, &book)) break;
            draw_row(fb, i, &book);
        }
        char label[64];
        snprintf(label, sizeof(label), "第 %d 页", (status.page > 1 ? (status.page - 1) * 4 : 0) + s_page + 1);
        ui_pager_draw_at(fb, label, s_page, pages, false, -1, 852);
    }
    ui_draw_button(fb, RD_REFRESH_RECT, status.busy ? "处理中…" : "刷新", false);
    const char* more = status.has_more ? "下一批" : (status.page > 1 ? "回第一批" : "下一批");
    ui_draw_button(fb, RD_MORE_RECT, more, false);
    ui_draw_button(fb, RD_LOGOUT_RECT, "登出", false);
    ui_text_vc(fb, 342, 1122, 18, "下载的书放在 books/Readest 文件夹，并自动加入书架", EPD_DRAW_ALIGN_CENTER, false);
}

static app_redraw_t action_at(app_ctx_t* ctx, uint16_t x, uint16_t y) {
    if (y < 160 && x < 120) {
        ctx->request_return = true;
        return APP_REDRAW_NONE;
    }
    readest_sync_status_t status;
    readest_sync_get_status(&status);
    if (!status.linked) {
        if (!status.busy && ui_rect_hit(RD_LOGIN_RECT, x, y)) {
            readest_sync_start(1);
            return APP_REDRAW_PAGE;
        }
        return APP_REDRAW_NONE;
    }
    if (ui_rect_hit(RD_SEARCH_RECT, x, y)) {
        search_open();
        return APP_REDRAW_FULL;
    }
    int count = readest_sync_book_count(), pages = (count + RD_ROWS - 1) / RD_ROWS;
    int target = ui_pager_target(ui_pager_hit_at(x, y, 852), s_page, pages);
    if (target >= 0 && target != s_page) {
        s_page = target;
        return APP_REDRAW_PAGE;
    }
    if (ui_rect_hit(RD_LOGOUT_RECT, x, y)) {
        readest_sync_logout();
        s_page = 0;
        return APP_REDRAW_PAGE;
    }
    if (readest_sync_busy()) return APP_REDRAW_NONE;
    if (ui_rect_hit(RD_REFRESH_RECT, x, y)) {
        readest_sync_start(status.page > 0 ? status.page : 1);
        return APP_REDRAW_PAGE;
    }
    if (ui_rect_hit(RD_MORE_RECT, x, y)) {
        int next = status.has_more ? status.page + 1 : 1;
        s_page = 0;
        readest_sync_start(next < 1 ? 1 : next);
        return APP_REDRAW_PAGE;
    }
    for (int i = 0; i < RD_ROWS && s_page * RD_ROWS + i < count; ++i) {
        if (!ui_rect_hit(row_rect(i), x, y)) continue;
        readest_sync_download(s_page * RD_ROWS + i);
        return APP_REDRAW_PAGE;
    }
    return APP_REDRAW_NONE;
}

static app_redraw_t rd_tick(app_ctx_t* ctx) {
    if (s_resume_refresh && !readest_sync_busy()) {
        s_resume_refresh = false;
        rd_wifi_open(ctx);
        return APP_REDRAW_PAGE;
    }
    if (s_wifi_live) {
        app_redraw_t redraw = app_transfer.on_tick ? app_transfer.on_tick(ctx) : APP_REDRAW_NONE;
        if (ctx->request_return || ctx->request_app || ctx->request_menu) return redraw;
        read_pico_transfer_status_t network;
        read_pico_transfer_get_status(&network);
        if (!ctx->consumed && network.network_ready && network.mode == READ_PICO_TRANSFER_MODE_STA &&
            network.state == READ_PICO_TRANSFER_READY) {
            rd_wifi_close(ctx);
            s_wifi_stage = false;
            readest_sync_start(1);
            return APP_REDRAW_PAGE;
        }
        return redraw;
    }
    if (s_search) {
        if (ctx->consumed) return APP_REDRAW_NONE;
        bool held = !ctx->released && ctx->touch && ctx->touch->touched && ctx->touch->count == 1;
        if (ui_keyboard_hold_tick(held, ctx->touch ? ctx->touch->x : 0, ctx->touch ? ctx->touch->y : 0, ctx->now_ms) ==
            UI_KEYBOARD_CHANGED)
            return search_paint(ctx, false);
        return ui_keyboard_idle_tick(ctx->touch && ctx->touch->touched, ctx->now_ms) == UI_KEYBOARD_CHANGED
                   ? search_paint(ctx, false) : APP_REDRAW_NONE;
    }
    readest_sync_status_t status;
    readest_sync_get_status(&status);
    sync_qr(&status);
    {
        // 新下载的书在主线程加入书架（只选部分书上架时也会出现）。/ Shelve new downloads on the main thread.
        char path[400];
        while (readest_sync_take_imported(path, sizeof(path))) (void)book_library_include(path);
    }
    unsigned imported = readest_sync_import_count();
    if (imported != s_seen_imports) {
        s_seen_imports = imported;
        book_store_notify_changed();
    }
    if (!s_progress_started && status.linked && !status.busy && status.state == READEST_SYNC_DONE && status.page >= 1) {
        s_progress_started = true;
        char last[400];
        book_progress_t local;
        struct stat st;
        size_t n = book_progress_last_path(last, sizeof(last)) ? strlen(last) : 0;
        if (n > 5 && !strcasecmp(last + n - 5, ".epub") && stat(last, &st) == 0 &&
            book_progress_load_checked(last, (uint32_t)st.st_size, &local) == ESP_OK)
            (void)readest_sync_progress(last, local.chapter, local.pct, false, false);
    }
    readest_progress_t cloud;
    if (readest_sync_progress_take(&cloud)) {
        // 只在主线程改进度记录。/ Progress records change on the main thread only.
        struct stat st;
        book_progress_t local;
        if (stat(cloud.path, &st) == 0 && book_progress_load_checked(cloud.path, (uint32_t)st.st_size, &local) == ESP_OK) {
            local.chapter = (uint16_t)cloud.chapter;
            local.byte_off = 0;
            local.pct = (uint8_t)(cloud.pct > 100 ? 100 : cloud.pct);
            if (book_progress_save(cloud.path, &local) == ESP_OK)
                snprintf(s_progress_note, sizeof(s_progress_note), "已同步 Readest 进度：%d%%", cloud.pct);
            return APP_REDRAW_PAGE;
        }
    }
    if (status.revision == s_seen_revision) return APP_REDRAW_NONE;
    s_seen_revision = status.revision;
    return APP_REDRAW_PAGE;
}

static bool rd_edge_back(app_ctx_t* ctx) {
    if (s_wifi_live && app_transfer.edge_back_enabled) return app_transfer.edge_back_enabled(ctx);
    (void)ctx;
    return true;
}

static app_redraw_t rd_gesture(app_ctx_t* ctx, const ui_gesture_event_t* event) {
    if (s_wifi_live) return app_transfer.on_gesture ? app_transfer.on_gesture(ctx, event) : APP_REDRAW_NONE;
    if (s_search) {
        if (event->type == UI_GESTURE_PRESS)
            return event->y0 >= UI_SYSTEM_KEYBOARD_TOP && ui_keyboard_press(event->x0, event->y0, UI_SYSTEM_KEYBOARD_TOP, ctx->now_ms)
                       ? search_paint(ctx, false) : APP_REDRAW_NONE;
        bool feedback = event->type != UI_GESTURE_LONG_PRESS && ui_keyboard_release();
        if (event->type == UI_GESTURE_SWIPE_L || event->type == UI_GESTURE_SWIPE_R) {
            bool page = ui_keyboard_page(event->type == UI_GESTURE_SWIPE_L ? 1 : -1);
            return page || feedback ? search_paint(ctx, false) : APP_REDRAW_NONE;
        }
        if (event->type != UI_GESTURE_TAP) return feedback ? search_paint(ctx, false) : APP_REDRAW_NONE;
        if (event->y0 < 160) {
            if (event->x0 > 510) return search_apply();
            ui_keyboard_end();
            s_search = false;
            return APP_REDRAW_FULL;
        }
        if (ui_rect_hit(RD_CLEAR_RECT, event->x0, event->y0)) {
            s_query_draft[0] = 0;
            return search_apply();
        }
        if (event->y0 < UI_SYSTEM_KEYBOARD_TOP) {
            if (ui_text_input_tap(&s_query_input, RD_FIELD_RECT, 29, false, NULL, event->x0, event->y0))
                return search_paint(ctx, true);
            return feedback ? search_paint(ctx, false) : APP_REDRAW_NONE;
        }
        ui_keyboard_result_t result = ui_keyboard_tap(event->x0, event->y0, UI_SYSTEM_KEYBOARD_TOP, ctx->now_ms);
        if (result == UI_KEYBOARD_DONE) return search_apply();
        return result == UI_KEYBOARD_CHANGED || feedback ? search_paint(ctx, false) : APP_REDRAW_NONE;
    }
    if (event->type != UI_GESTURE_TAP) return APP_REDRAW_NONE;
    return action_at(ctx, event->x0, event->y0);
}

const app_desc_t app_readest = {
    .title = "Readest 书库",
    .detail = "Readest 云端书库 / Readest cloud library",
    .enter_full = true,
    .binary_ui = false,
    .persistent_navigation = true,
    .navigation_visible = rd_navigation_visible,
    .present = rd_present,
    .back_swipe_area = rd_back_swipe_area,
    .on_key = rd_key,
    .edge_back_enabled = rd_edge_back,
    .on_enter = rd_enter,
    .on_exit = rd_exit,
    .on_media_lost = rd_media_lost,
    .on_before_lock = rd_before_lock,
    .render = render,
    .on_tick = rd_tick,
    .on_gesture = rd_gesture,
};
