/*
 * SPDX-FileCopyrightText: 2026 mindreset (structure derived from book_xteink_sync)
 * SPDX-License-Identifier: Apache-2.0
 *
 * 中文：Readest 云端书库的设备端协议与后台任务：装置码登录、列出云端 EPUB、下载到书架。
 *      只负责协议与存储，不画界面；界面在 main/apps/app_readest.c。
 *      协议来自 Readest 开源服务端（readest/readest 的 api/auth/device 与 api/crosspoint 路由），
 *      是官方开放给 CrossPoint 等 ESP32 阅读器的接口。
 * English: Device-side Readest cloud library: device-code sign-in, EPUB catalog and download to
 *      the shelf. Protocol and storage only; the UI lives in main/apps/app_readest.c. The protocol
 *      follows Readest's open-source server routes for CrossPoint-class readers.
 *
 * 冻结：只连官方 HTTPS；密钥只落 TF 卡；校验失败的 EPUB 不上架。
 * Frozen: official HTTPS only; the device key stays on the card; failed EPUBs never reach the shelf.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define READEST_SYNC_BOOK_MAX 50
#define READEST_SYNC_URL_MAX 512

typedef enum {
    READEST_SYNC_IDLE = 0,    ///< 未启动 / Not started
    READEST_SYNC_LINKING,     ///< 申请登录码 / Requesting a sign-in code
    READEST_SYNC_WAITING,     ///< 等待手机确认 / Waiting for the phone
    READEST_SYNC_LISTING,     ///< 读取书库 / Reading the catalog
    READEST_SYNC_DOWNLOADING, ///< 下载 / Downloading
    READEST_SYNC_DONE,        ///< 本轮完成 / Finished
    READEST_SYNC_FAILED,      ///< 失败 / Failed
    READEST_SYNC_CANCELLED,   ///< 已取消 / Cancelled
} readest_sync_state_t;

typedef struct {
    char id[40];                     ///< book_hash（32位小写hex）/ book hash
    char title[160];                 ///< 书名 / Title
    char author[96];                 ///< 作者 / Author
    char url[READEST_SYNC_URL_MAX];  ///< 下载跳转接口 / Download-link endpoint
    uint32_t received;               ///< 已下载字节 / Bytes received
    uint32_t size;                   ///< 声明大小（可能为0）/ Declared size, may be 0
    bool downloading;
    bool imported;                   ///< 本轮已下载或书架已有 / Downloaded or already on the shelf
    bool failed;
    char error[96];
} readest_book_t;

typedef struct {
    readest_sync_state_t state;
    char message[96];       ///< 给界面的一行说明 / One-line UI message
    char qr[256];           ///< 登录网址（二维码原文）/ Sign-in URL for the QR
    char user_code[16];     ///< 手机上核对的代码 / Code to confirm on the phone
    char username[64];      ///< 已登录账号 / Signed-in account label
    int page;               ///< 当前云端页（从1起）/ Current server page, 1-based
    bool has_more;          ///< 云端还有下一页 / Another server page exists
    unsigned revision;      ///< 每次变化自增 / Incremented on every change
    bool busy;
    bool linked;            ///< 已有密钥 / Device key present
} readest_sync_status_t;

/// 未登录则申请装置码并等待手机确认，然后读取第 page 页书库。
/// Sign in when needed (device code + phone approval), then list catalog page `page`.
esp_err_t readest_sync_start(int page);
/// 下载列表中指定的一本。/ Download one listed book.
esp_err_t readest_sync_download(int index);
/// 登出：只删卡上的密钥。/ Sign out: delete the key on the card only.
esp_err_t readest_sync_logout(void);

int readest_sync_book_count(void);
bool readest_sync_book_get(int index, readest_book_t* out);
bool readest_sync_busy(void);
void readest_sync_get_status(readest_sync_status_t* status);
/// 取消并等待任务退出；离页、锁屏前调用。/ Cancel and join; call before leaving or locking.
void readest_sync_cancel_join(void);
/// 离页/卸卡后释放内存，卡上密钥保留。/ Release memory after exit/media loss; the card key stays.
void readest_sync_close(void);
/// 本轮下载完成的次数；界面据此通知书架重扫。/ Import counter for shelf rescans.
unsigned readest_sync_import_count(void);

/// koko：书库搜索词，空字符串为全部；下次 readest_sync_start 生效。/ koko: catalog search text (empty = all), used by the next start.
void readest_sync_set_query(const char* query);
void readest_sync_get_query(char* out, size_t cap);
/// koko：取出一本刚下载完成的书的路径（主线程据此加入书架）。/ koko: take one freshly downloaded path for shelving on the main thread.
bool readest_sync_take_imported(char* out, size_t cap);

/// koko：云端更靠后的阅读进度，交给主线程应用。/ koko: a further-ahead cloud position for the main thread to apply.
typedef struct {
    bool ready;
    char path[400];
    int chapter;  ///< 章节（0 起）/ Chapter, 0-based
    int pct;      ///< 全书百分比 / Whole-book percent
} readest_progress_t;
/// koko：章节级进度同步。先拉云端，云端更靠后时放进结果；否则上传本机位置。push_only 只上传。
/// network_ready_only 为真时，WiFi 没连上就直接跳过（阅读中不主动开 WiFi）。
/// koko: chapter-level progress sync. Pull first and queue a further-ahead cloud position; otherwise push the
/// local one. push_only only uploads. With network_ready_only, skip unless WiFi is already up.
esp_err_t readest_sync_progress(const char* path, int chapter, int pct, bool push_only, bool network_ready_only);
/// 取走待应用的云端进度（只返回一次）。/ Take a pending cloud position (returned once).
bool readest_sync_progress_take(readest_progress_t* out);

// ---- 纯函数（宿主测试可单独编译）/ Pure helpers (host-testable) -----------------
/// 由书名生成安全文件名（去掉 / \ : * ? " < > | 与 ..），附加 .epub。
/// Build a safe file name from a title, appending .epub.
size_t readest_safe_file_name(const char* title, char* out, size_t cap);
/// 查询串百分号编码。/ Percent-encode a query value.
size_t readest_url_encode_query(const char* in, char* out, size_t cap);
