/*
 * SPDX-FileCopyrightText: 2026 mindreset (structure and helpers derived from book_xteink_sync.c)
 * SPDX-License-Identifier: Apache-2.0
 *
 * 中文：Readest 云端书库设备端实现：装置码登录（RFC 8628 风格）、分页读取云端 EPUB、
 *      取得签名下载地址并下载、校验后放入书架目录。
 *      协议对应 Readest 开源服务端：
 *        POST /api/auth/device/code           -> device_code,user_code,verification_uri_complete,interval
 *        POST /api/auth/device/token          {device_code} -> 400 authorization_pending | 200 access_token
 *        GET  /api/crosspoint/books?page&per_page  (Bearer key) -> items[{id,title,author,url}]
 *        GET  /api/crosspoint/books/:hash     (Bearer key) -> {downloadUrl}
 * English: Readest cloud library: device-code sign-in, paged EPUB catalog, signed download link,
 *      verified download into the shelf directory, following Readest's open-source server routes.
 *
 * 冻结：只连官方 HTTPS；密钥只落 TF 卡；校验失败不上架；不静默关闭 TLS 校验。
 * Frozen: official HTTPS only; key stays on the card; failed checks never reach the shelf;
 *      TLS verification is never disabled.
 */

#include "book_readest_sync.h"
#if defined(ESP_PLATFORM) && defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize ("Os")
#endif

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_tls_errors.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "read_pico_transfer.h"
#include "zip_reader.h"

#include "book_store.h"
// koko：界面消息按当前语言（含繁体）构造。/ koko: build UI messages in the active language, Traditional included.
#ifdef KIIKO_UI_LOCALIZATION
#include "ui_locale_format.h"
#endif

#define READEST_BASE_URL "https://web.readest.com"
#define READEST_CODE_PATH "/api/auth/device/code"
#define READEST_TOKEN_PATH "/api/auth/device/token"
#define READEST_BOOKS_PATH "/api/crosspoint/books"
#define READEST_PROGRESS_PATH "/api/crosspoint/syncs/progress"
#define READEST_PER_PAGE 20
#define READEST_HTTP_TIMEOUT_MS 10000
#define READEST_DOWNLOAD_TIMEOUT_MS 30000
#define READEST_RESPONSE_MAX (8U * 1024U)
#define READEST_LIST_RESPONSE_MAX (48U * 1024U)
#define READEST_DOWNLOAD_URL_MAX 2048
#define READEST_STATE_DIR "/.readpico"
#define READEST_STATE_FILE "/.readpico/readest.json"

static const char* TAG = "readest";

typedef struct {
    char key[160];        // 设备密钥（Bearer）/ Device key (Bearer)
    char username[64];
    char device_id[64];
    char root[BOOK_STORE_PATH_MAX];
} readest_state_t;

typedef struct {
    char* buf;
    size_t cap;
    size_t length;
    bool overflow;
} http_sink_t;

typedef struct {
    FILE* file;
    size_t written;
    bool failed;
    int64_t last_activity_us;
} download_sink_t;

static SemaphoreHandle_t s_lock, s_done;
static TaskHandle_t s_task;
static atomic_bool s_cancel, s_running, s_linked;
static bool s_owns_network;
static atomic_uint s_import_count;
static readest_sync_status_t s_status;
static readest_state_t s_state;
static bool s_state_loaded;
static readest_book_t* s_books;
static atomic_int s_book_count;
static int s_work_mode, s_work_arg;
static int s_active_index = -1;
static char s_http_error[96];
static bool s_http_put;  // koko：进度上传用 PUT / koko: progress upload uses PUT
static char s_download_error[96];
// koko：书库搜索词（空为全部）；下载完成的路径交给主线程加入书架。
// koko: catalog search text (empty lists everything); finished downloads go to the main thread for shelving.
static char s_query[64];
#define READEST_IMPORTED_MAX 4
static char s_imported[READEST_IMPORTED_MAX][BOOK_STORE_PATH_MAX + 200];
static unsigned s_imported_head, s_imported_tail;
#define READEST_SUBDIR "/Readest"

/* ---- 状态发布 / status publishing ---- */
static void publish(readest_sync_state_t state, const char* message) {
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.state = state;
    if (message) snprintf(s_status.message, sizeof(s_status.message), "%s", message);
    ++s_status.revision;
    if (s_lock) xSemaphoreGive(s_lock);
}

static void set_code(const char* qr, const char* user_code) {
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(s_status.qr, sizeof(s_status.qr), "%s", qr ? qr : "");
    snprintf(s_status.user_code, sizeof(s_status.user_code), "%s", user_code ? user_code : "");
    ++s_status.revision;
    if (s_lock) xSemaphoreGive(s_lock);
}

/* ---- 纯函数 / pure helpers ---- */
size_t readest_safe_file_name(const char* title, char* out, size_t cap) {
    if (!out || cap < 8) return 0;
    const char* src = title && title[0] ? title : "book";
    size_t n = 0, limit = cap - 6;  // 留 ".epub\0" / leave room for ".epub\0"
    if (limit > 120) limit = 120;    // FAT 长文件名余量 / FAT long-name headroom
    for (const unsigned char* p = (const unsigned char*)src; *p && n < limit;) {
        size_t length = *p < 0x80 ? 1 : (*p < 0xE0 ? 2 : (*p < 0xF0 ? 3 : 4));
        if (n + length > limit) break;
        unsigned char c = *p;
        if (length == 1 && (c < 0x20 || strchr("/\\:*?\"<>|", c))) {
            out[n++] = '_';
        } else {
            memcpy(out + n, p, length);
            n += length;
        }
        p += length;
    }
    while (n && (out[n - 1] == ' ' || out[n - 1] == '.')) --n;
    if (!n) {
        memcpy(out, "book", 4);
        n = 4;
    }
    out[n] = 0;
    for (char* dots = strstr(out, ".."); dots; dots = strstr(out, "..")) dots[0] = '_';
    memcpy(out + n, ".epub", 6);
    return n + 5;
}

size_t readest_url_encode_query(const char* in, char* out, size_t cap) {
    static const char hex[] = "0123456789ABCDEF";
    size_t n = 0;
    if (!out || !cap) return 0;
    for (const unsigned char* p = (const unsigned char*)(in ? in : ""); *p; ++p) {
        bool plain = (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
                     (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' || *p == '.' || *p == '~';
        if (plain) {
            if (n + 2 > cap) break;
            out[n++] = (char)*p;
        } else {
            if (n + 4 > cap) break;
            out[n++] = '%';
            out[n++] = hex[*p >> 4];
            out[n++] = hex[*p & 15];
        }
    }
    out[n] = 0;
    return n;
}

/* ---- 状态文件 / state file ---- */
static bool state_path(char* out, size_t cap, const char* suffix) {
    if (!s_state.root[0]) return false;
    int n = snprintf(out, cap, "%s" READEST_STATE_FILE "%s", s_state.root, suffix ? suffix : "");
    return n > 0 && (size_t)n < cap;
}

static bool state_load(void) {
    if (s_state_loaded) return s_state.key[0] != 0;
    s_state_loaded = true;
    char path[BOOK_STORE_PATH_MAX + 64];
    if (!state_path(path, sizeof(path), "")) return false;
    FILE* file = fopen(path, "rb");
    if (!file) return false;
    char* text = heap_caps_malloc(2048, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!text) {
        fclose(file);
        return false;
    }
    size_t length = fread(text, 1, 2047, file);
    fclose(file);
    text[length] = 0;
    cJSON* root = cJSON_Parse(text);
    heap_caps_free(text);
    if (!root) return false;
    cJSON* key = cJSON_GetObjectItem(root, "access_token");
    cJSON* user = cJSON_GetObjectItem(root, "username");
    cJSON* id = cJSON_GetObjectItem(root, "id");
    if (cJSON_IsString(key) && strlen(key->valuestring) < sizeof(s_state.key))
        snprintf(s_state.key, sizeof(s_state.key), "%s", key->valuestring);
    if (cJSON_IsString(user))
        snprintf(s_state.username, sizeof(s_state.username), "%s", user->valuestring);
    if (cJSON_IsString(id))
        snprintf(s_state.device_id, sizeof(s_state.device_id), "%s", id->valuestring);
    cJSON_Delete(root);
    return s_state.key[0] != 0;
}

static bool state_save(void) {
    char dir[BOOK_STORE_PATH_MAX + 32], path[BOOK_STORE_PATH_MAX + 64], tmp[BOOK_STORE_PATH_MAX + 64];
    if (!s_state.root[0]) return false;
    snprintf(dir, sizeof(dir), "%s" READEST_STATE_DIR, s_state.root);
    mkdir(dir, 0777);
    if (!state_path(path, sizeof(path), "") || !state_path(tmp, sizeof(tmp), ".tmp")) return false;
    cJSON* root = cJSON_CreateObject();
    if (!root) return false;
    cJSON_AddStringToObject(root, "access_token", s_state.key);
    cJSON_AddStringToObject(root, "username", s_state.username);
    cJSON_AddStringToObject(root, "id", s_state.device_id);
    char* text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!text) return false;
    FILE* file = fopen(tmp, "wb");
    bool ok = false;
    if (file) {
        size_t length = strlen(text);
        ok = fwrite(text, 1, length, file) == length;
        ok = fclose(file) == 0 && ok;
    }
    cJSON_free(text);
    if (!ok) {
        unlink(tmp);
        return false;
    }
    unlink(path);
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}

/* ---- HTTP ---- */
static esp_err_t http_collect(esp_http_client_event_t* event) {
    http_sink_t* sink = (http_sink_t*)event->user_data;
    if (s_cancel) return ESP_FAIL;
    if (event->event_id == HTTP_EVENT_ON_DATA && sink && sink->buf) {
        if (sink->length + (size_t)event->data_len >= sink->cap) {
            sink->overflow = true;
            return ESP_FAIL;
        }
        memcpy(sink->buf + sink->length, event->data, (size_t)event->data_len);
        sink->length += (size_t)event->data_len;
        sink->buf[sink->length] = 0;
    }
    return ESP_OK;
}

// 只接受官方 HTTPS；body 非空时发 POST。/ Official HTTPS only; POST when body is non-null.
static bool http_request(const char* url, const char* body, bool bearer, char* response,
                         size_t response_cap, int* status) {
    s_http_error[0] = 0;
    *status = 0;
    if (s_cancel || !url || strncmp(url, READEST_BASE_URL "/", sizeof(READEST_BASE_URL))) return false;
    esp_http_client_config_t config = {
        .url = url,
        .timeout_ms = READEST_HTTP_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 4096,
        .buffer_size_tx = 2048,
        .event_handler = http_collect,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        snprintf(s_http_error, sizeof(s_http_error), "网络内存不足");
        return false;
    }
    http_sink_t sink = {.buf = response, .cap = response_cap};
    if (response && response_cap) response[0] = 0;
    esp_http_client_set_header(client, "User-Agent", "kiikoread/kiikoread-readest");
    esp_http_client_set_header(client, "Accept", "application/json");
    if (bearer && s_state.key[0]) {
        char header[200];
        snprintf(header, sizeof(header), "Bearer %s", s_state.key);
        esp_http_client_set_header(client, "Authorization", header);
    }
    if (body) {
        esp_http_client_set_header(client, "Content-Type", "application/json");
        esp_http_client_set_method(client, s_http_put ? HTTP_METHOD_PUT : HTTP_METHOD_POST);
        esp_http_client_set_post_field(client, body, (int)strlen(body));
    } else {
        esp_http_client_set_method(client, HTTP_METHOD_GET);
    }
    esp_http_client_set_user_data(client, &sink);
    esp_err_t err = esp_http_client_perform(client);
    *status = esp_http_client_get_status_code(client);
    if (err != ESP_OK && !s_cancel) {
        int tls_code = 0, verify_flags = 0;
        esp_err_t tls_error = esp_http_client_get_and_clear_last_tls_error(client, &tls_code, &verify_flags);
        if (verify_flags)
            snprintf(s_http_error, sizeof(s_http_error), "HTTPS证书校验失败 (0x%x)", verify_flags);
        else if (tls_error != ESP_OK || tls_code)
            snprintf(s_http_error, sizeof(s_http_error), "HTTPS连接失败 (0x%x)",
                     (unsigned)(tls_code ? -tls_code : tls_error));
        else
            snprintf(s_http_error, sizeof(s_http_error), "连不上 Readest (0x%x)", (unsigned)err);
        ESP_LOGE(TAG, "request failed %s err=0x%x", url, (unsigned)err);
    } else if (sink.overflow) {
        snprintf(s_http_error, sizeof(s_http_error), "云端响应过长");
    }
    esp_http_client_cleanup(client);
    return err == ESP_OK && !sink.overflow;
}

static const char* json_string(cJSON* object, const char* key) {
    cJSON* item = cJSON_GetObjectItem(object, key);
    return cJSON_IsString(item) && item->valuestring ? item->valuestring : NULL;
}

/* ---- WiFi ---- */
static bool ensure_network(void) {
    read_pico_transfer_status_t status;
    read_pico_transfer_get_status(&status);
    if (status.network_ready) return true;
    char ssid[33];
    bool configured = false;
    read_pico_transfer_get_saved_wifi(ssid, &configured);
    if (!configured) {
        publish(READEST_SYNC_FAILED, "请先连接 WiFi（设置→网络）");
        return false;
    }
    if (status.state != READ_PICO_TRANSFER_STOPPED) read_pico_transfer_stop();
    read_pico_transfer_cfg_t cfg = {.mode = READ_PICO_TRANSFER_MODE_STA, .network_only = true};
    if (read_pico_transfer_start(&cfg) != ESP_OK) {
        publish(READEST_SYNC_FAILED, "WiFi 连接启动失败");
        return false;
    }
    s_owns_network = true;
    for (int i = 0; i < 300 && !s_cancel; ++i) {
        read_pico_transfer_service_poll();
        read_pico_transfer_get_status(&status);
        if (status.network_ready) return true;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    publish(s_cancel ? READEST_SYNC_CANCELLED : READEST_SYNC_FAILED, s_cancel ? "已取消" : "WiFi 连接超时");
    return false;
}

/* ---- 装置码登录 / device-code sign-in ---- */
static bool sleep_cancellable(int seconds) {
    for (int i = 0; i < seconds * 10; ++i) {
        if (s_cancel) return false;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return !s_cancel;
}

static bool link_device(void) {
    char* response = heap_caps_calloc(1, READEST_RESPONSE_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!response) {
        publish(READEST_SYNC_FAILED, "内存不足");
        return false;
    }
    bool linked = false;
    char device_code[128] = {0};
    int interval = 5, expires = 600, status = 0;
    publish(READEST_SYNC_LINKING, "正在向 Readest 申请登录码…");
    if (!http_request(READEST_BASE_URL READEST_CODE_PATH, "{}", false, response, READEST_RESPONSE_MAX, &status) ||
        status != 200) {
        char message[96];
        if (s_http_error[0]) snprintf(message, sizeof(message), "%s", s_http_error);
        else snprintf(message, sizeof(message), "Readest 拒绝登录请求 (HTTP %d)", status);
        publish(READEST_SYNC_FAILED, message);
        goto done;
    }
    {
        cJSON* root = cJSON_Parse(response);
        const char* code = root ? json_string(root, "device_code") : NULL;
        const char* user_code = root ? json_string(root, "user_code") : NULL;
        const char* complete = root ? json_string(root, "verification_uri_complete") : NULL;
        if (!complete && root) complete = json_string(root, "verification_uri");
        cJSON* every = root ? cJSON_GetObjectItem(root, "interval") : NULL;
        cJSON* life = root ? cJSON_GetObjectItem(root, "expires_in") : NULL;
        if (cJSON_IsNumber(every) && every->valuedouble >= 1) interval = (int)every->valuedouble;
        if (cJSON_IsNumber(life) && life->valuedouble >= 30) expires = (int)life->valuedouble;
        bool valid = code && user_code && complete && strlen(code) < sizeof(device_code);
        if (valid) {
            snprintf(device_code, sizeof(device_code), "%s", code);
            set_code(complete, user_code);
        }
        if (root) cJSON_Delete(root);
        if (!valid) {
            publish(READEST_SYNC_FAILED, "登录码格式不对，请重试");
            goto done;
        }
    }
    publish(READEST_SYNC_WAITING, "用手机扫码或打开网址，核对代码后按 Link Reader");
    {
        char body[192];
        snprintf(body, sizeof(body), "{\"device_code\":\"%s\"}", device_code);
        int64_t deadline = esp_timer_get_time() + (int64_t)expires * 1000000;
        while (!s_cancel && esp_timer_get_time() < deadline) {
            if (!sleep_cancellable(interval)) break;
            if (!http_request(READEST_BASE_URL READEST_TOKEN_PATH, body, false, response, READEST_RESPONSE_MAX,
                              &status))
                continue;  // 网络抖动：下一轮再试 / Transient network error: retry next round
            cJSON* root = cJSON_Parse(response);
            if (!root) continue;
            if (status == 200) {
                const char* key = json_string(root, "access_token");
                const char* user = json_string(root, "username");
                cJSON* id = cJSON_GetObjectItem(root, "id");
                if (key && strlen(key) < sizeof(s_state.key)) {
                    snprintf(s_state.key, sizeof(s_state.key), "%s", key);
                    snprintf(s_state.username, sizeof(s_state.username), "%s", user ? user : "");
                    if (cJSON_IsString(id)) snprintf(s_state.device_id, sizeof(s_state.device_id), "%s", id->valuestring);
                    else if (cJSON_IsNumber(id)) snprintf(s_state.device_id, sizeof(s_state.device_id), "%.0f", id->valuedouble);
                    linked = true;
                }
                cJSON_Delete(root);
                break;
            }
            const char* error = json_string(root, "error");
            bool stop = false;
            if (error && !strcmp(error, "slow_down")) interval += 5;
            else if (error && !strcmp(error, "expired_token")) {
                publish(READEST_SYNC_FAILED, "登录码已过期，请重试");
                stop = true;
            } else if (error && !strcmp(error, "access_denied")) {
                publish(READEST_SYNC_FAILED, "已在手机上拒绝登录");
                stop = true;
            }
            cJSON_Delete(root);
            if (stop) goto done;
        }
    }
    if (linked) {
        s_linked = true;
        set_code(NULL, NULL);
        if (!state_save()) publish(READEST_SYNC_LISTING, "已登录，但密钥无法写入 TF 卡");
        else publish(READEST_SYNC_LISTING, "已登录 Readest");
    } else if (s_cancel) {
        publish(READEST_SYNC_CANCELLED, "已取消");
    } else if (s_status.state == READEST_SYNC_WAITING) {
        publish(READEST_SYNC_FAILED, "登录码已过期，请重试");
    }
done:
    heap_caps_free(response);
    return linked;
}

/* ---- 书库 / catalog ---- */
static bool books_alloc(void) {
    if (!s_books)
        s_books = heap_caps_calloc(READEST_SYNC_BOOK_MAX, sizeof(readest_book_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return s_books != NULL;
}

// koko：Readest 的书放在书籍目录下的 Readest 子文件夹；旧版直接放在根目录。
// koko: Readest books live in a Readest subfolder of the book root; older builds used the root itself.
static bool target_path_in(const char* title, bool legacy, char* out, size_t cap) {
    char name[160];
    readest_safe_file_name(title, name, sizeof(name));
    int n = snprintf(out, cap, "%s%s/%s", s_state.root, legacy ? "" : READEST_SUBDIR, name);
    return n > 0 && (size_t)n < cap;
}
static bool target_path(const char* title, char* out, size_t cap) { return target_path_in(title, false, out, cap); }

static bool file_exists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}

static void forget_key(void) {
    s_state.key[0] = 0;
    s_linked = false;
    char path[BOOK_STORE_PATH_MAX + 64];
    if (state_path(path, sizeof(path), "")) unlink(path);
}

static void list_books(int page) {
    if (page < 1) page = 1;
    publish(READEST_SYNC_LISTING, "正在读取 Readest 书库…");
    char* response = heap_caps_calloc(1, READEST_LIST_RESPONSE_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!response || !books_alloc()) {
        if (response) heap_caps_free(response);
        publish(READEST_SYNC_FAILED, "内存不足");
        return;
    }
    char url[400], query[200] = "";
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_query[0]) {
        char encoded[192];
        readest_url_encode_query(s_query, encoded, sizeof(encoded));
        snprintf(query, sizeof(query), "&q=%s", encoded);
    }
    xSemaphoreGive(s_lock);
    snprintf(url, sizeof(url), READEST_BASE_URL READEST_BOOKS_PATH "?page=%d&per_page=%d%s", page, READEST_PER_PAGE, query);
    int status = 0;
    bool ok = http_request(url, NULL, true, response, READEST_LIST_RESPONSE_MAX, &status);
    if (ok && status == 401) {
        heap_caps_free(response);
        forget_key();
        publish(READEST_SYNC_FAILED, "Readest 登录已失效，请重新登录");
        return;
    }
    if (!ok || status != 200) {
        heap_caps_free(response);
        char message[96];
        if (s_http_error[0]) snprintf(message, sizeof(message), "%s", s_http_error);
        else snprintf(message, sizeof(message), "读取书库失败 (HTTP %d)", status);
        publish(READEST_SYNC_FAILED, message);
        return;
    }
    cJSON* root = cJSON_Parse(response);
    heap_caps_free(response);
    cJSON* items = root ? cJSON_GetObjectItem(root, "items") : NULL;
    if (!cJSON_IsArray(items)) {
        if (root) cJSON_Delete(root);
        publish(READEST_SYNC_FAILED, "书库解析失败");
        return;
    }
    int count = 0, total = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    cJSON* item = NULL;
    cJSON_ArrayForEach(item, items) {
        const char* id = json_string(item, "id");
        const char* title = json_string(item, "title");
        const char* link = json_string(item, "url");
        if (!id || !title || !link) continue;
        ++total;
        // 服务端多回一行表示还有下一页；只显示 per_page 本。
        // The server returns one extra row to signal another page; show per_page books only.
        if (count >= READEST_PER_PAGE || count >= READEST_SYNC_BOOK_MAX) continue;
        if (strlen(link) >= READEST_SYNC_URL_MAX) continue;
        readest_book_t* book = &s_books[count];
        memset(book, 0, sizeof(*book));
        snprintf(book->id, sizeof(book->id), "%s", id);
        snprintf(book->title, sizeof(book->title), "%s", title);
        const char* author = json_string(item, "author");
        snprintf(book->author, sizeof(book->author), "%s", author ? author : "");
        snprintf(book->url, sizeof(book->url), "%s", link);
        ++count;
    }
    s_book_count = count;
    s_status.page = page;
    s_status.has_more = total > READEST_PER_PAGE;
    xSemaphoreGive(s_lock);
    cJSON_Delete(root);
    // 书架已有同名文件的标成已下载。/ Mark books whose target file already exists.
    for (int i = 0; i < count; ++i) {
        char path[BOOK_STORE_PATH_MAX + 200];
        if ((target_path(s_books[i].title, path, sizeof(path)) && file_exists(path)) ||
            (target_path_in(s_books[i].title, true, path, sizeof(path)) && file_exists(path))) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_books[i].imported = true;
            xSemaphoreGive(s_lock);
        }
    }
    char message[96];
    if (count) snprintf(message, sizeof(message), "第 %d 页 · 点书名下载到书架", page);
    else if (query[0]) snprintf(message, sizeof(message), "找不到符合的书");
    else snprintf(message, sizeof(message), page > 1 ? "没有更多书了" : "Readest 云端没有 EPUB");
    publish(READEST_SYNC_DONE, message);
}

/* ---- 下载 / download ---- */
static esp_err_t download_event(esp_http_client_event_t* event) {
    download_sink_t* sink = (download_sink_t*)event->user_data;
    if (!sink) return ESP_OK;
    if (event->event_id == HTTP_EVENT_ON_CONNECTED || event->event_id == HTTP_EVENT_ON_HEADER ||
        event->event_id == HTTP_EVENT_ON_DATA)
        sink->last_activity_us = esp_timer_get_time();
    if (event->event_id != HTTP_EVENT_ON_DATA) return ESP_OK;
    if (s_cancel) {
        sink->failed = true;
        return ESP_FAIL;
    }
    if (esp_http_client_get_status_code(event->client) != 200) return ESP_OK;
    if (event->data_len > 0 &&
        fwrite(event->data, 1, (size_t)event->data_len, sink->file) != (size_t)event->data_len) {
        sink->failed = true;
        return ESP_FAIL;
    }
    sink->written += (size_t)event->data_len;
    if (s_active_index >= 0 && s_active_index < s_book_count && s_books) {
        static uint32_t last_kb;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        readest_book_t* book = &s_books[s_active_index];
        book->received = (uint32_t)sink->written;
        uint32_t step = book->size ? book->size / 10u : 256u * 1024u;
        if (!step) step = 1;
        if (sink->written / step != last_kb / step) {
            last_kb = (uint32_t)sink->written;
            ++s_status.revision;
        }
        xSemaphoreGive(s_lock);
    }
    return ESP_OK;
}

static esp_err_t download_perform(esp_http_client_handle_t client, download_sink_t* sink) {
    for (;;) {
        if (s_cancel) return ESP_ERR_INVALID_STATE;
        esp_err_t err = esp_http_client_perform(client);
        if (err != ESP_ERR_HTTP_EAGAIN) return err;
        if (esp_timer_get_time() - sink->last_activity_us >= (int64_t)READEST_DOWNLOAD_TIMEOUT_MS * 1000)
            return ESP_ERR_TIMEOUT;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

static bool verify_epub(const char* path) {
    zip_reader_t* reader = NULL;
    if (zip_open(path, &reader) != ESP_OK || !reader) return false;
    bool ok = false;
    int index = zip_find(reader, "mimetype");
    if (index < 0) index = zip_find(reader, "/mimetype");
    if (index >= 0) {
        char mime[64] = {0};
        if (zip_extract(reader, index, mime, sizeof(mime) - 1) == ESP_OK)
            ok = strncmp(mime, "application/epub+zip", 20) == 0;
    }
    zip_close(reader);
    return ok;
}

// 签名下载地址来自 Readest，可能是其对象存储域名；只要求 HTTPS。
// The signed link may point at Readest's object storage; only HTTPS is required.
static bool fetch_file(const char* url, const char* temp) {
    if (!url || strncmp(url, "https://", 8)) {
        snprintf(s_download_error, sizeof(s_download_error), "下载地址格式不对");
        return false;
    }
    FILE* file = fopen(temp, "wb");
    if (!file) {
        snprintf(s_download_error, sizeof(s_download_error), "TF 卡无法写入");
        return false;
    }
    download_sink_t sink = {.file = file, .last_activity_us = esp_timer_get_time()};
    esp_http_client_config_t config = {
        .url = url,
        .timeout_ms = READEST_DOWNLOAD_TIMEOUT_MS,
        .is_async = true,
        .addr_type = HTTP_ADDR_TYPE_INET,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 4096,
        .buffer_size_tx = 4096,
        .event_handler = download_event,
        .user_data = &sink,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        fclose(file);
        unlink(temp);
        snprintf(s_download_error, sizeof(s_download_error), "下载内存不足");
        return false;
    }
    esp_http_client_set_header(client, "User-Agent", "kiikoread/kiikoread-readest");
    esp_http_client_set_header(client, "Accept", "*/*");
    esp_http_client_set_method(client, HTTP_METHOD_GET);
    esp_err_t err = download_perform(client, &sink);
    int status = esp_http_client_get_status_code(client);
    int64_t declared = esp_http_client_get_content_length(client);
    if (sink.failed && !s_cancel) snprintf(s_download_error, sizeof(s_download_error), "写入 TF 卡失败");
    else if (err != ESP_OK && !s_cancel) {
        int tls = 0, flags = 0;
        esp_err_t detail = esp_http_client_get_and_clear_last_tls_error(client, &tls, &flags);
        if (err == ESP_ERR_TIMEOUT) snprintf(s_download_error, sizeof(s_download_error), "下载等待超时，请重试");
        else if (flags) snprintf(s_download_error, sizeof(s_download_error), "下载证书校验失败 (0x%x)", flags);
        else snprintf(s_download_error, sizeof(s_download_error), "下载中断 (0x%x)",
                      (unsigned)(tls ? -tls : detail != ESP_OK ? detail : err));
    } else if (status != 200 && !s_cancel) {
        snprintf(s_download_error, sizeof(s_download_error), "下载失败 (HTTP %d)", status);
    } else if (!sink.written || (declared > 0 && (uint64_t)declared != sink.written)) {
        snprintf(s_download_error, sizeof(s_download_error), "文件不完整，请重试");
    }
    esp_http_client_cleanup(client);
    bool ok = err == ESP_OK && status == 200 && !sink.failed && sink.written &&
              !(declared > 0 && (uint64_t)declared != sink.written) && !s_cancel;
    if (fclose(file) != 0) ok = false;
    if (!ok) unlink(temp);
    return ok;
}

static bool download_one(int index) {
    readest_book_t* book = heap_caps_malloc(sizeof(*book), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char* response = heap_caps_calloc(1, READEST_DOWNLOAD_URL_MAX + 256, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    bool ok = false;
    s_download_error[0] = 0;
    if (!book || !response) {
        snprintf(s_download_error, sizeof(s_download_error), "内存不足");
        goto finish;
    }
    if (!readest_sync_book_get(index, book)) {
        snprintf(s_download_error, sizeof(s_download_error), "列表已变化，请刷新");
        goto finish;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_books[index].downloading = true;
    s_books[index].failed = false;
    s_books[index].received = 0;
    s_books[index].error[0] = 0;
    xSemaphoreGive(s_lock);
    publish(READEST_SYNC_DOWNLOADING, "正在取得下载地址…");
    if (!ensure_network()) {
        snprintf(s_download_error, sizeof(s_download_error), "%s", s_status.message);
        goto finish;
    }
    // 第一跳：拿签名地址；失败自动重试一次。/ Hop one: the signed link, retried once.
    int status = 0;
    bool got = false;
    for (int attempt = 0; attempt < 2 && !got && !s_cancel; ++attempt) {
        if (attempt) publish(READEST_SYNC_DOWNLOADING, "第一次失败，自动重试…");
        got = http_request(book->url, NULL, true, response, READEST_DOWNLOAD_URL_MAX + 256, &status) && status == 200;
    }
    if (!got) {
        if (status == 401) {
            forget_key();
            snprintf(s_download_error, sizeof(s_download_error), "Readest 登录已失效，请重新登录");
        } else if (s_http_error[0]) snprintf(s_download_error, sizeof(s_download_error), "%s", s_http_error);
        else snprintf(s_download_error, sizeof(s_download_error), "取得下载地址失败 (HTTP %d)", status);
        goto finish;
    }
    char* link = NULL;
    {
        cJSON* root = cJSON_Parse(response);
        const char* value = root ? json_string(root, "downloadUrl") : NULL;
        if (value && strlen(value) < READEST_DOWNLOAD_URL_MAX) link = strdup(value);
        if (root) cJSON_Delete(root);
    }
    if (!link) {
        snprintf(s_download_error, sizeof(s_download_error), "下载地址格式不对");
        goto finish;
    }
    char temp[BOOK_STORE_PATH_MAX + 64], target[BOOK_STORE_PATH_MAX + 200];
    snprintf(temp, sizeof(temp), "%s" READEST_STATE_DIR "/readest.part", s_state.root);
    {
        char dir[BOOK_STORE_PATH_MAX + 32];
        snprintf(dir, sizeof(dir), "%s" READEST_STATE_DIR, s_state.root);
        mkdir(dir, 0777);
    }
    publish(READEST_SYNC_DOWNLOADING, "正在下载…");
    s_active_index = index;
    bool fetched = fetch_file(link, temp);
    s_active_index = -1;
    free(link);
    if (!fetched) goto finish;
    if (!verify_epub(temp)) {
        unlink(temp);
        snprintf(s_download_error, sizeof(s_download_error), "文件不是有效的 EPUB");
        goto finish;
    }
    if (!target_path(book->title, target, sizeof(target))) {
        unlink(temp);
        snprintf(s_download_error, sizeof(s_download_error), "书名过长");
        goto finish;
    }
    {
        char dir[BOOK_STORE_PATH_MAX + 32];
        snprintf(dir, sizeof(dir), "%s" READEST_SUBDIR, s_state.root);
        mkdir(dir, 0777);
    }
    unlink(target);  // 同名旧档以云端为准 / A same-name copy is replaced by the cloud file
    if (rename(temp, target) != 0) {
        unlink(temp);
        snprintf(s_download_error, sizeof(s_download_error), "TF 卡保存失败");
        goto finish;
    }
    ok = true;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(s_imported[s_imported_tail % READEST_IMPORTED_MAX], sizeof(s_imported[0]), "%s", target);
    ++s_imported_tail;
    if (s_imported_tail - s_imported_head > READEST_IMPORTED_MAX) s_imported_head = s_imported_tail - READEST_IMPORTED_MAX;
    xSemaphoreGive(s_lock);
finish:
    if (index >= 0 && index < s_book_count && s_books) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_books[index].downloading = false;
        s_books[index].failed = !ok;
        if (ok) s_books[index].imported = true;
        else snprintf(s_books[index].error, sizeof(s_books[index].error), "%s",
                      s_download_error[0] ? s_download_error : "下载失败");
        xSemaphoreGive(s_lock);
    }
    if (ok) {
        ++s_import_count;
        publish(READEST_SYNC_DONE, "已下载并加入书架");
    } else {
        publish(s_cancel ? READEST_SYNC_CANCELLED : READEST_SYNC_FAILED,
                s_cancel ? "已取消" : (s_download_error[0] ? s_download_error : "下载失败"));
    }
    if (book) heap_caps_free(book);
    if (response) heap_caps_free(response);
    return ok;
}

/* ---- 后台任务 / worker ---- */
/* ---- koko：阅读进度同步 / koko: reading-progress sync ---- */
// 文档 ID 是 KOReader 的局部 MD5（Readest 的 book_hash）；位置用 /body/DocFragment[章节+1]，章节级同步。
// The document id is KOReader's partial MD5 (Readest's book_hash); positions use /body/DocFragment[chapter+1],
// i.e. chapter-level sync.
typedef struct { uint32_t a, b, c, d; uint64_t bytes; uint8_t block[64]; size_t fill; } md5_t;
static uint32_t md5_rol(uint32_t x, int c) { return (x << c) | (x >> (32 - c)); }
static void md5_block(md5_t* m, const uint8_t* p) {
    static const uint32_t K[64] = {
        0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
        0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
        0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
        0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
        0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
        0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
        0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
        0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391};
    static const uint8_t R[64] = {7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
                                  4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21};
    uint32_t w[16];
    for (int i = 0; i < 16; ++i) w[i] = (uint32_t)p[i*4] | ((uint32_t)p[i*4+1] << 8) | ((uint32_t)p[i*4+2] << 16) | ((uint32_t)p[i*4+3] << 24);
    uint32_t a = m->a, b = m->b, c = m->c, d = m->d;
    for (int i = 0; i < 64; ++i) {
        uint32_t f; int g;
        if (i < 16) { f = (b & c) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) & 15; }
        else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) & 15; }
        else { f = c ^ (b | ~d); g = (7 * i) & 15; }
        uint32_t t = d; d = c; c = b;
        b = b + md5_rol(a + f + K[i] + w[g], R[i]);
        a = t;
    }
    m->a += a; m->b += b; m->c += c; m->d += d;
}
static void md5_init(md5_t* m) { memset(m, 0, sizeof(*m)); m->a = 0x67452301; m->b = 0xefcdab89; m->c = 0x98badcfe; m->d = 0x10325476; }
static void md5_update(md5_t* m, const uint8_t* p, size_t n) {
    m->bytes += n;
    while (n) {
        size_t take = 64 - m->fill; if (take > n) take = n;
        memcpy(m->block + m->fill, p, take); m->fill += take; p += take; n -= take;
        if (m->fill == 64) { md5_block(m, m->block); m->fill = 0; }
    }
}
static void md5_hex(md5_t* m, char out[33]) {
    uint64_t bits = m->bytes * 8;
    uint8_t pad = 0x80, zero = 0;
    md5_update(m, &pad, 1);
    while (m->fill != 56) md5_update(m, &zero, 1);
    uint8_t len[8];
    for (int i = 0; i < 8; ++i) len[i] = (uint8_t)(bits >> (8 * i));
    md5_update(m, len, 8);
    const uint32_t v[4] = {m->a, m->b, m->c, m->d};
    for (int i = 0; i < 16; ++i) snprintf(out + i * 2, 3, "%02x", (unsigned)((v[i / 4] >> (8 * (i % 4))) & 0xff));
}
// KOReader partialMD5：在 256、1K、4K…（1024<<2i）处各取 1KB，读到文件尾为止。
// KOReader partialMD5: hash 1 KB at 256, 1K, 4K, ... (1024 << 2i) until end of file.
static bool partial_md5(const char* path, char out[33]) {
    FILE* file = fopen(path, "rb");
    if (!file) return false;
    md5_t m; md5_init(&m);
    uint8_t buf[1024];
    for (int i = -1; i <= 10; ++i) {
        long offset = i < 0 ? 256L : (1024L << (2 * i));
        if (fseek(file, offset, SEEK_SET) != 0) break;
        size_t got = fread(buf, 1, sizeof(buf), file);
        if (!got) break;
        md5_update(&m, buf, got);
    }
    fclose(file);
    md5_hex(&m, out);
    return true;
}

typedef struct {
    char path[sizeof(((readest_progress_t*)0)->path)];
    int chapter, pct;
    bool push_only;
} progress_req_t;
static progress_req_t s_preq;
static readest_progress_t s_pres;

static bool progress_parse_chapter(const char* xpointer, int* chapter) {
    const char* p = xpointer ? strstr(xpointer, "DocFragment[") : NULL;
    if (!p) return false;
    int n = atoi(p + 12);
    if (n < 1) return false;
    *chapter = n - 1;
    return true;
}

static bool progress_push(const char* doc, int chapter, int pct) {
    char body[192];
    snprintf(body, sizeof(body), "{\"document\":\"%s\",\"progress\":\"/body/DocFragment[%d]\",\"percentage\":%.4f}",
             doc, chapter + 1, (pct < 0 ? 0 : pct > 100 ? 100 : pct) / 100.0);
    char response[256];
    int status = 0;
    s_http_put = true;
    bool ok = http_request(READEST_BASE_URL READEST_PROGRESS_PATH, body, true, response, sizeof(response), &status);
    s_http_put = false;
    return ok && status == 200;
}

// 先拉云端：云端更靠后就交给主线程跳过去；否则（或云端没有）上传本机位置。
// Pull first: when the cloud is further ahead hand it to the main thread; otherwise (or with no remote) push.
static void progress_job(void) {
    progress_req_t req;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    req = s_preq;
    xSemaphoreGive(s_lock);
    char doc[33];
    if (!s_state.key[0] || !partial_md5(req.path, doc)) return;
    if (!req.push_only) {
        char url[200];
        snprintf(url, sizeof(url), READEST_BASE_URL READEST_PROGRESS_PATH "/%s", doc);
        char* response = heap_caps_calloc(1, READEST_RESPONSE_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!response) return;
        int status = 0;
        bool ok = http_request(url, NULL, true, response, READEST_RESPONSE_MAX, &status);
        if (ok && status == 401) { heap_caps_free(response); forget_key(); return; }
        if (ok && status == 200) {
            cJSON* root = cJSON_Parse(response);
            cJSON* pct = root ? cJSON_GetObjectItem(root, "percentage") : NULL;
            int chapter = 0;
            if (root && progress_parse_chapter(json_string(root, "progress"), &chapter) && cJSON_IsNumber(pct)) {
                int remote = (int)(pct->valuedouble * 100.0 + 0.5);
                if (remote > req.pct + 1 && chapter >= req.chapter) {
                    xSemaphoreTake(s_lock, portMAX_DELAY);
                    snprintf(s_pres.path, sizeof(s_pres.path), "%s", req.path);
                    s_pres.chapter = chapter;
                    s_pres.pct = remote;
                    s_pres.ready = true;
                    xSemaphoreGive(s_lock);
                    cJSON_Delete(root);
                    heap_caps_free(response);
                    return;
                }
                if (remote >= req.pct - 1 && remote <= req.pct + 1 && chapter == req.chapter) {
                    cJSON_Delete(root); heap_caps_free(response); return;  // 已一致 / already in step
                }
            }
            if (root) cJSON_Delete(root);
        } else if (!ok || status != 404) {
            heap_caps_free(response);
            return;
        }
        heap_caps_free(response);
    }
    (void)progress_push(doc, req.chapter, req.pct);
}

static void worker(void* argument) {
    (void)argument;
    int mode = s_work_mode, arg = s_work_arg;
    if (mode == 1) {
        download_one(arg);
    } else if (mode == 2) {
        progress_job();
    } else if (ensure_network()) {
        if (!s_state.key[0]) link_device();
        if (s_state.key[0] && !s_cancel) list_books(arg);
    }
    if (mode != 2) {
        if (s_cancel) publish(READEST_SYNC_CANCELLED, "已取消");
        if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.busy = false;
        if (s_status.state != READEST_SYNC_FAILED && s_status.state != READEST_SYNC_CANCELLED)
            s_status.state = READEST_SYNC_DONE;
        ++s_status.revision;
        if (s_lock) xSemaphoreGive(s_lock);
    }
    s_running = false;
    xSemaphoreGive(s_done);
    vTaskDelete(NULL);
}

static void init_once(void) {
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (!s_done) s_done = xSemaphoreCreateBinary();
}

static void load_root(void) {
    book_store_root_t root;
    if (book_store_upload_root(&root) == ESP_OK) snprintf(s_state.root, sizeof(s_state.root), "%s", root.path);
}

static esp_err_t start_work(int mode, int arg) {
    init_once();
    if (!s_lock || !s_done) return ESP_ERR_NO_MEM;
    if (s_running) return ESP_ERR_INVALID_STATE;
    if (s_task) {
        xSemaphoreTake(s_done, portMAX_DELAY);
        s_task = NULL;
    }
    if (!s_state.root[0]) load_root();
    if (!s_state.root[0]) {
        if (mode != 2) publish(READEST_SYNC_FAILED, "没有可用的存储");
        return ESP_ERR_NOT_FOUND;
    }
    s_linked = state_load();
    if (mode == 2 && !s_state.key[0]) return ESP_ERR_INVALID_STATE;  // koko：未登录不同步进度 / koko: no key, no sync
    s_cancel = false;
    s_work_mode = mode;
    s_work_arg = arg;
    while (xSemaphoreTake(s_done, 0) == pdTRUE) {
    }
    if (mode != 2) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.state = mode ? READEST_SYNC_DOWNLOADING : (s_state.key[0] ? READEST_SYNC_LISTING : READEST_SYNC_LINKING);
        s_status.busy = true;
        ++s_status.revision;
        xSemaphoreGive(s_lock);
    }
    s_running = true;
    if (xTaskCreate(worker, "readest_sync", 24576, NULL, 5, &s_task) != pdPASS) {
        s_running = false;
        s_task = NULL;
        publish(READEST_SYNC_FAILED, "内存不足，后台任务创建失败");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

/* ---- 公开 API / public API ---- */
esp_err_t readest_sync_start(int page) { return start_work(0, page < 1 ? 1 : page); }

esp_err_t readest_sync_download(int index) {
    if (index < 0 || index >= s_book_count) return ESP_ERR_INVALID_ARG;
    return start_work(1, index);
}

esp_err_t readest_sync_logout(void) {
    init_once();
    readest_sync_cancel_join();
    if (!s_state.root[0]) load_root();
    forget_key();
    s_state.username[0] = s_state.device_id[0] = 0;
    s_state_loaded = true;
    s_book_count = 0;
    set_code(NULL, NULL);
    publish(READEST_SYNC_IDLE, "已登出");
    return ESP_OK;
}

int readest_sync_book_count(void) { return s_book_count; }

bool readest_sync_book_get(int index, readest_book_t* out) {
    if (!out || !s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool valid = index >= 0 && index < s_book_count && s_books;
    if (valid) *out = s_books[index];
    xSemaphoreGive(s_lock);
    return valid;
}

bool readest_sync_busy(void) { return s_running; }

void readest_sync_get_status(readest_sync_status_t* status) {
    if (!status) return;
    init_once();
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    *status = s_status;
    snprintf(status->username, sizeof(status->username), "%s", s_state.username);
    if (s_lock) xSemaphoreGive(s_lock);
    status->busy = s_running;
    status->linked = s_linked;
}

void readest_sync_cancel_join(void) {
    if (s_task) {
        s_cancel = true;
        if (s_done) xSemaphoreTake(s_done, portMAX_DELAY);
        s_task = NULL;
        s_running = false;
        s_cancel = false;
    }
    if (s_owns_network) {
        read_pico_transfer_stop();
        s_owns_network = false;
    }
}

void readest_sync_close(void) {
    readest_sync_cancel_join();
    if (s_books) {
        heap_caps_free(s_books);
        s_books = NULL;
    }
    s_book_count = 0;
    s_linked = false;
    s_state_loaded = false;
    memset(&s_state, 0, sizeof(s_state));
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(&s_status, 0, sizeof(s_status));
    if (s_lock) xSemaphoreGive(s_lock);
}

unsigned readest_sync_import_count(void) { return s_import_count; }

void readest_sync_set_query(const char* query) {
    init_once();
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(s_query, sizeof(s_query), "%s", query ? query : "");
    xSemaphoreGive(s_lock);
}

void readest_sync_get_query(char* out, size_t cap) {
    if (!out || !cap) return;
    out[0] = 0;
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(out, cap, "%s", s_query);
    xSemaphoreGive(s_lock);
}

bool readest_sync_take_imported(char* out, size_t cap) {
    if (!out || !cap || !s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool any = s_imported_head != s_imported_tail;
    if (any) snprintf(out, cap, "%s", s_imported[s_imported_head++ % READEST_IMPORTED_MAX]);
    xSemaphoreGive(s_lock);
    return any;
}

esp_err_t readest_sync_progress(const char* path, int chapter, int pct, bool push_only, bool network_ready_only) {
    if (!path || !path[0] || chapter < 0) return ESP_ERR_INVALID_ARG;
    if (network_ready_only) {
        read_pico_transfer_status_t status;
        read_pico_transfer_get_status(&status);
        if (!status.network_ready) return ESP_ERR_INVALID_STATE;
    }
    init_once();
    if (!s_lock || s_running) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(s_preq.path, sizeof(s_preq.path), "%s", path);
    s_preq.chapter = chapter;
    s_preq.pct = pct;
    s_preq.push_only = push_only;
    xSemaphoreGive(s_lock);
    return start_work(2, 0);
}

bool readest_sync_progress_take(readest_progress_t* out) {
    if (!s_lock || !out) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ready = s_pres.ready;
    if (ready) { *out = s_pres; s_pres.ready = false; }
    xSemaphoreGive(s_lock);
    return ready;
}
