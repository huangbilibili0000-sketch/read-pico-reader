// SPDX-License-Identifier: Apache-2.0
// 中文：koko「只改這本書」逐书设置。开启后，文字/排版/阅读显示/阅读线/章节题头五组设置存成这本书自己的
//      TF 卡档案（/sdcard/.kiikoread/bookcfg/<路径哈希>.bin）；全局值留在 NVS 不变，关书或关掉开关时恢复。
//      阅读字体也逐书保存，开书时按这本书的选择装载。
// English: koko per-book settings. When enabled, the five groups (text, layout, display, guide, chapter
//      heading) live in the book's own TF profile; NVS globals stay untouched and are restored when the
//      book closes or the switch turns off. The reading font is per-book too and loads on open.

#define BOOK_PROFILE_DIR "/sdcard/.kiikoread/bookcfg"
#define BOOK_PROFILE_MAGIC 0x3150424bu  // "KBP1"

// 逐书字段清单；改动后旧档案因长度不同自动失效。/ Per-book fields; any change invalidates old files by size.
#define BOOK_PROFILE_FIELDS(X) \
    X(s_book_px) X(s_book_weight) X(s_book_weight_fine) X(s_book_antialias) X(s_book_background) \
    X(s_book_line) X(s_book_para) X(s_book_margin) X(s_book_margin_y) X(s_reader_immersive) \
    X(s_reader_default_fullscreen) X(s_reader_equal_margins) X(s_reader_hide_images) X(s_book_fonts) \
    X(s_book_vertical) X(s_book_tracking) X(s_book_reading_line) X(s_book_rule_offset) X(s_book_rule_lr) \
    X(s_book_rule_full) X(s_book_rule_saved) X(s_book_indent) X(s_book_indent_adjust) \
    X(s_book_heading_style) X(s_book_heading_align) X(s_book_heading_size) X(s_font) X(s_book_justify) X(s_book_hang)

#define BOOK_PROFILE_SIZE_OF(v) + sizeof(v)
enum { BOOK_PROFILE_BYTES = 0 BOOK_PROFILE_FIELDS(BOOK_PROFILE_SIZE_OF) };

static uint8_t s_book_profile_globals[BOOK_PROFILE_BYTES];
static char s_book_profile_path[160];

static void book_profile_pack(uint8_t *out) {
    size_t at = 0;
#define BOOK_PROFILE_PACK(v) memcpy(out + at, &(v), sizeof(v)); at += sizeof(v);
    BOOK_PROFILE_FIELDS(BOOK_PROFILE_PACK)
#undef BOOK_PROFILE_PACK
}

static void book_profile_unpack(const uint8_t *in) {
    size_t at = 0;
#define BOOK_PROFILE_UNPACK(v) memcpy(&(v), in + at, sizeof(v)); at += sizeof(v);
    BOOK_PROFILE_FIELDS(BOOK_PROFILE_UNPACK)
#undef BOOK_PROFILE_UNPACK
    s_book_background[sizeof(s_book_background) - 1] = 0;
    s_font[sizeof(s_font) - 1] = 0;
}

// 档名取书路径的 FNV-1a 64 位哈希。/ The file name is the FNV-1a 64-bit hash of the book path.
static bool book_profile_file(const char *book, char *out, size_t cap) {
    if (!book || !book[0]) return false;
    uint64_t hash = 1469598103934665603ull;
    for (const unsigned char *p = (const unsigned char *)book; *p; ++p) { hash ^= *p; hash *= 1099511628211ull; }
    int n = snprintf(out, cap, BOOK_PROFILE_DIR "/%016llx.bin", (unsigned long long)hash);
    return n > 0 && (size_t)n < cap;
}

static bool book_profile_write(const char *path) {
    if (!read_pico_sd_io_ready()) return false;
    mkdir("/sdcard/.kiikoread", 0777);
    mkdir(BOOK_PROFILE_DIR, 0777);
    uint8_t blob[BOOK_PROFILE_BYTES];
    book_profile_pack(blob);
    const uint32_t header[2] = {BOOK_PROFILE_MAGIC, (uint32_t)BOOK_PROFILE_BYTES};
    char tmp[sizeof(s_book_profile_path) + 8];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *file = fopen(tmp, "wb");
    if (!file) return false;
    bool ok = fwrite(header, 1, sizeof(header), file) == sizeof(header) &&
              fwrite(blob, 1, sizeof(blob), file) == sizeof(blob);
    ok = fclose(file) == 0 && ok;
    if (ok) { unlink(path); ok = rename(tmp, path) == 0; }
    if (!ok) unlink(tmp);
    return ok;
}

static bool book_profile_read(const char *path, uint8_t *blob) {
    if (!read_pico_sd_io_ready()) return false;
    FILE *file = fopen(path, "rb");
    if (!file) return false;
    uint32_t header[2] = {0};
    bool ok = fread(header, 1, sizeof(header), file) == sizeof(header) &&
              header[0] == BOOK_PROFILE_MAGIC && header[1] == BOOK_PROFILE_BYTES &&
              fread(blob, 1, BOOK_PROFILE_BYTES, file) == BOOK_PROFILE_BYTES;
    fclose(file);
    return ok;
}

bool app_settings_book_profile_active(void) { return s_book_profile_active; }

void app_settings_book_profile_flush(void) {
    if (!s_book_profile_active || !s_book_profile_dirty) return;
    if (book_profile_write(s_book_profile_path)) s_book_profile_dirty = false;
}

void app_settings_book_profile_close(void) {
    if (!s_book_profile_active) return;
    app_settings_book_profile_flush();
    book_profile_unpack(s_book_profile_globals);
    s_book_profile_active = s_book_profile_dirty = false;
    s_book_profile_path[0] = 0;
}

bool app_settings_book_profile_open(const char *book) {
    app_settings_book_profile_close();
    char path[sizeof(s_book_profile_path)];
    uint8_t blob[BOOK_PROFILE_BYTES];
    if (!book_profile_file(book, path, sizeof(path)) || !book_profile_read(path, blob)) return false;
    book_profile_pack(s_book_profile_globals);
    book_profile_unpack(blob);
    snprintf(s_book_profile_path, sizeof(s_book_profile_path), "%s", path);
    s_book_profile_active = true;
    s_book_profile_dirty = false;
    return true;
}

bool app_settings_book_profile_enable(const char *book, bool on) {
    if (on == s_book_profile_active) return true;
    if (!on) {
        char path[sizeof(s_book_profile_path)];
        snprintf(path, sizeof(path), "%s", s_book_profile_path);
        s_book_profile_dirty = false;
        app_settings_book_profile_close();
        if (path[0]) unlink(path);
        return true;
    }
    char path[sizeof(s_book_profile_path)];
    if (!book_profile_file(book, path, sizeof(path))) return false;
    // 从当前（全局）值复制一份作为这本书的起点。/ Start the book's profile from the current global values.
    book_profile_pack(s_book_profile_globals);
    if (!book_profile_write(path)) return false;
    snprintf(s_book_profile_path, sizeof(s_book_profile_path), "%s", path);
    s_book_profile_active = true;
    s_book_profile_dirty = false;
    return true;
}
