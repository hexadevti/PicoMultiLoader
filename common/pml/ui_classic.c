// ui.c - on-screen file browser: pick a .uf2 on the SD card, confirm, flash it and boot it.
// ui_classic.c - the classic menu: the file list of earlier versions, without Home and the rest of
// the graphical menu (ui.c). Built as pml2350-classic.uf2 / PicoMultiLoader-rp2040-classic.uf2.
#include "ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "plat.h"
#include "config.h"
#include "fileops.h"
#include "keyboard.h"
#include "lcd.h"
#include "sdcard.h"
#include "uf2_image.h"
#include "usb_drive.h"
#if PICOMULTILOADER_WIFI
#include "webserver.h"
#endif

// ---- colours / layout -------------------------------------------------------------------------
// The framebuffer holds palette indices; ui_init() loads the colours.
enum {
    C_BG,
    C_FG,
    C_DIM,
    C_ACCENT,
    C_SEL_BG,
    C_SEL_FG,
    C_ERR,
    C_OK,
    C_WARN,
    C_FIELD,   // text field background
    C_SIG_OFF, // unlit signal bars
};

#define MARGIN    8
#define TITLE_Y   6
#define PATH_Y    24
#define LIST_Y    46
#define ROW_H     15
#define FOOTER_Y  (LCD_H - 34)
#define LIST_ROWS ((FOOTER_Y - 4 - LIST_Y) / ROW_H)
#define COLS      ((LCD_W - 2 * MARGIN) / 7)

#define MAX_ENTRIES 256
#define PATH_MAX_LEN 256

// ---- state ------------------------------------------------------------------------------------
typedef struct {
    char *name;
    bool is_dir;
    uint32_t size;
} entry_t;

typedef enum {
    SCREEN_BROWSE,
    SCREEN_CONFIRM,
    SCREEN_ERROR,
    SCREEN_USB,
    SCREEN_WEB,
    SCREEN_WIFI,      // F1: Setup (the Wi-Fi network the web server joins, start folder, help)
    SCREEN_WIFI_SCAN, // pick a network from a scan
    SCREEN_HELP,      // how to use the loader (from F1)
    SCREEN_PICK,      // choose the start folder (from F1)
    SCREEN_FILES,     // F2: copy / move / delete / paste
    SCREEN_DELETE,    // confirm a delete
} screen_t;

static screen_t s_screen;
static bool s_sd_ok;
static char s_cwd[PATH_MAX_LEN]; // absolute FatFS path, "" for the root, e.g. "/apps"
static entry_t s_entries[MAX_ENTRIES];
static int s_count;
static int s_sel, s_top;
static int s_battery = -1;
static bool s_charging;

static char s_sel_path[PATH_MAX_LEN + 256];
static char s_sel_name[64];
static uf2_info_t s_info;
static char s_error[192];
static const char *s_path_override; // shown in the header instead of s_cwd

static char s_clip[PATH_MAX_LEN + 64]; // file or folder marked with Copy or Cut, "" = none
static bool s_clip_cut;                // Cut: Paste moves it instead of copying
static char s_note[80];                // result of the last file operation, shown in the footer
static lcd_color_t s_note_color;

// ---- helpers ----------------------------------------------------------------------------------
static bool at_root(void)
{
    return strcmp(s_cwd, SDCARD_MOUNT_POINT) == 0;
}

static bool load_setting(const char *key, char *buf, size_t len)
{
    return s_sd_ok && config_get(key, buf, len);
}

static void save_setting(const char *key, const char *value)
{
    if (s_sd_ok && !config_set(key, value)) {
        printf("ui: could not save %s\n", key);
    }
}

// True if `path` is a folder ("" and "/" are the root, which f_stat() can't look at).
static bool is_dir(const char *path)
{
    if (!path[0] || strcmp(path, "/") == 0) {
        return s_sd_ok;
    }
    FILINFO fi;
    return f_stat(path, &fi) == FR_OK && (fi.fattrib & AM_DIR);
}

// Folders are kept as "" for the root in memory, "/" in the settings file (empty = unset).
static void copy_dir(char *out, size_t len, const char *path)
{
    strlcpy(out, strcmp(path, "/") == 0 ? "" : path, len);
}

// Copy `s` into `out` (cols+1 bytes), cutting it to `cols` characters with a trailing "..".
static void fit(char *out, const char *s, int cols)
{
    int len = (int)strlen(s);
    if (len <= cols) {
        strcpy(out, s);
    } else {
        memcpy(out, s, cols - 2);
        strcpy(out + cols - 2, "..");
    }
}

static void format_size(char *out, size_t len, uint32_t bytes)
{
    uint32_t kb = (bytes + 1023) / 1024;
    if (kb < 10000) {
        snprintf(out, len, "%uKB", (unsigned)kb);
    } else {
        snprintf(out, len, "%uMB", (unsigned)(kb / 1024));
    }
}

// ---- directory listing ------------------------------------------------------------------------
static int cmp_entries(const void *a, const void *b)
{
    const entry_t *x = a, *y = b;
    if (x->is_dir != y->is_dir) {
        return x->is_dir ? -1 : 1;
    }
    return strcasecmp(x->name, y->name);
}

static bool has_uf2_ext(const char *name)
{
    size_t len = strlen(name);
    return len > 4 && strcasecmp(name + len - 4, PML_APP_EXT) == 0;
}

// Hidden files, macOS "._" files and "System Volume Information" aren't listed.
static bool hidden(const FILINFO *fi)
{
    return fi->fname[0] == '.' || (fi->fattrib & (AM_HID | AM_SYS)) ||
           strcasecmp(fi->fname, "System Volume Information") == 0;
}

static void free_entries(void)
{
    for (int i = 0; i < s_count; i++) {
        free(s_entries[i].name);
    }
    s_count = 0;
}

static void scan_dir(void)
{
    free_entries();
    s_sel = s_top = 0;
    if (!s_sd_ok) {
        return;
    }
    FF_DIR dir;
    if (f_opendir(&dir, sd_path(s_cwd)) != FR_OK) {
        printf("ui: cannot open %s\n", sd_path(s_cwd));
        return;
    }
    FILINFO fi;
    while (s_count < MAX_ENTRIES && f_readdir(&dir, &fi) == FR_OK && fi.fname[0]) {
        bool dir_entry = (fi.fattrib & AM_DIR) != 0;
        if (hidden(&fi) || (!dir_entry && !has_uf2_ext(fi.fname))) {
            continue;
        }
        entry_t *e = &s_entries[s_count];
        e->name = strdup(fi.fname);
        e->is_dir = dir_entry;
        e->size = dir_entry ? 0 : (uint32_t)fi.fsize;
        if (e->name) {
            s_count++;
        }
    }
    f_closedir(&dir);
    qsort(s_entries, s_count, sizeof(s_entries[0]), cmp_entries);
}

// Index 0 is ".." when not at the root; the rest map onto s_entries.
static int item_count(void)
{
    return s_count + (at_root() ? 0 : 1);
}

static entry_t *item_entry(int idx)
{
    int i = at_root() ? idx : idx - 1;
    return i >= 0 ? &s_entries[i] : NULL; // NULL = ".."
}

static void change_dir(const char *name)
{
    char prev[64] = "";
    if (name == NULL) { // go up
        char *slash = strrchr(s_cwd, '/');
        if (at_root() || !slash) {
            return;
        }
        strlcpy(prev, slash + 1, sizeof(prev));
        *slash = '\0';
    } else {
        size_t len = strlen(s_cwd);
        if (len + 1 + strlen(name) >= sizeof(s_cwd)) {
            return;
        }
        snprintf(s_cwd + len, sizeof(s_cwd) - len, "/%s", name);
    }
    scan_dir();
    // Coming back up: select the directory we came from.
    for (int i = 0; prev[0] && i < item_count(); i++) {
        entry_t *e = item_entry(i);
        if (e && e->is_dir && strcmp(e->name, prev) == 0) {
            s_sel = i;
            break;
        }
    }
    save_setting("last_dir", sd_path(s_cwd));
}

// ---- web server icon (top bar, shown while the server is on) ----------------------------------
#if PICOMULTILOADER_WIFI
static lcd_color_t s_icon_shown; // colour of the icon last drawn, 0 (C_BG) = none

static bool web_running(void)
{
    web_status_t st;
    webserver_status(&st);
    return st.state != WEB_OFF;
}

// C_BG when the server is off; green when it's ready, blue while starting, amber while
// reconnecting, red if it failed.
static lcd_color_t web_icon_color(void)
{
    web_status_t st;
    webserver_status(&st);
    switch (st.state) {
    case WEB_OFF:
        return C_BG;
    case WEB_STARTING:
    case WEB_CONNECTING:
        return C_ACCENT;
    case WEB_RUNNING:
        return st.ip[0] ? C_OK : C_WARN;
    default:
        return C_ERR;
    }
}

// A Wi-Fi fan, WEB_ICON_W x 11 pixels, top-left at (x, y).
#define WEB_ICON_W 15
static void draw_web_icon(int x, int y, lcd_color_t color)
{
    int cx = x + WEB_ICON_W / 2, cy = y + 10;
    for (int dy = 0; dy <= 10; dy++) {
        for (int dx = -WEB_ICON_W / 2; dx <= WEB_ICON_W / 2; dx++) {
            int r2 = dx * dx + dy * dy;
            bool dot = r2 <= 2;
            bool arc = 5 * abs(dx) <= 6 * dy && ((r2 >= 13 && r2 <= 28) || (r2 >= 49 && r2 <= 76));
            if (dot || arc) {
                lcd_fill_rect(cx + dx, cy - dy, 1, 1, color);
            }
        }
    }
}
#else
static bool web_running(void)
{
    return false;
}
#endif

// ---- drawing ----------------------------------------------------------------------------------
static void draw_header(void)
{
    lcd_fill_rect(0, 0, LCD_W, LCD_H, C_BG);
    lcd_text(MARGIN, TITLE_Y, "PicoMultiLoader", C_FG, FONT_LARGE);

    int right = LCD_W - MARGIN; // where the next item to the left of the battery ends
    if (s_battery >= 0) {
        // battery icon: 18x9 body + 2x5 nub, fill proportional to charge
        int bx = LCD_W - MARGIN - 20, by = TITLE_Y + 2;
        char pct[16];
        snprintf(pct, sizeof(pct), "%d%%", s_battery);
        lcd_text(bx - 4 - 7 * (int)strlen(pct), TITLE_Y, pct, C_FG, FONT_LARGE);
        lcd_fill_rect(bx, by, 18, 9, C_FG);
        lcd_fill_rect(bx + 1, by + 1, 16, 7, C_BG);
        lcd_fill_rect(bx + 18, by + 2, 2, 5, C_FG);
        lcd_fill_rect(bx + 2, by + 2, 14 * s_battery / 100, 5, s_charging ? C_OK : C_FG);
        right = bx - 4 - 7 * (int)strlen(pct) - 8;
    }
#if PICOMULTILOADER_WIFI
    s_icon_shown = web_icon_color();
    if (s_icon_shown != C_BG) {
        draw_web_icon(right - WEB_ICON_W, TITLE_Y + 1, s_icon_shown);
    }
#else
    (void)right;
#endif

    char path[COLS + 1], shown[PATH_MAX_LEN + 8];
    snprintf(shown, sizeof(shown), "Path: SD%s", s_path_override ? s_path_override : s_cwd);
    if (strlen(shown) == strlen("Path: SD")) {
        strcat(shown, "/");
    }
    fit(path, shown, COLS);
    lcd_text(MARGIN, PATH_Y, path, C_FG, FONT_LARGE);
    lcd_hline(MARGIN - 4, PATH_Y + 16, LCD_W - 2 * (MARGIN - 4), C_FG);
}

static void draw_footer(const char *line1, lcd_color_t line1_color, const char *keys)
{
    lcd_hline(MARGIN - 4, FOOTER_Y, LCD_W - 2 * (MARGIN - 4), C_FG);
    if (line1) {
        lcd_text(MARGIN, FOOTER_Y + 5, line1, line1_color, FONT_SMALL);
    }
    lcd_text(MARGIN, FOOTER_Y + 19, keys, C_FG, FONT_SMALL);
}

static void draw_browse(void)
{
    draw_header();

    int n = item_count();
    if (!s_sd_ok) {
        lcd_text(MARGIN, LIST_Y + 2 * ROW_H, "No SD card found.", C_ERR, FONT_LARGE);
        lcd_text(MARGIN, LIST_Y + 4 * ROW_H, "Insert a FAT32 card and press", C_DIM, FONT_LARGE);
        lcd_text(MARGIN, LIST_Y + 5 * ROW_H, "Enter to retry.", C_DIM, FONT_LARGE);
    } else if (n == 0) {
        lcd_text(MARGIN, LIST_Y + 2 * ROW_H, "No " PML_APP_EXT " files here.", C_DIM, FONT_LARGE);
    }

    if (s_sel < s_top) {
        s_top = s_sel;
    } else if (s_sel >= s_top + LIST_ROWS) {
        s_top = s_sel - LIST_ROWS + 1;
    }

    for (int row = 0; row < LIST_ROWS && s_top + row < n; row++) {
        int idx = s_top + row;
        int y = LIST_Y + row * ROW_H;
        bool sel = idx == s_sel;
        lcd_color_t fg = sel ? C_SEL_FG : C_FG;
        if (sel) {
            lcd_fill_rect(MARGIN - 4, y - 1, LCD_W - 2 * (MARGIN - 4), ROW_H, C_SEL_BG);
        }

        entry_t *e = item_entry(idx);
        char label[COLS + 1], buf[300];
        if (!e) {
            lcd_text(MARGIN, y, "[..]", fg, FONT_LARGE);
        } else if (e->is_dir) {
            snprintf(buf, sizeof(buf), "[%s]", e->name);
            fit(label, buf, COLS);
            lcd_text(MARGIN, y, label, fg, FONT_LARGE);
        } else {
            char size[12];
            format_size(size, sizeof(size), e->size);
            int size_cols = (int)strlen(size);
            fit(label, e->name, COLS - size_cols - 1);
            lcd_text(MARGIN, y, label, fg, FONT_LARGE);
            lcd_text(LCD_W - MARGIN - 7 * size_cols, y, size, sel ? C_SEL_FG : C_DIM, FONT_LARGE);
        }
    }

    // scroll bar
    if (n > LIST_ROWS) {
        int track = LIST_ROWS * ROW_H;
        int h = track * LIST_ROWS / n;
        int y = LIST_Y + (track - h) * s_top / (n - LIST_ROWS);
        lcd_fill_rect(LCD_W - 3, y - 1, 2, h, C_DIM);
    }

    char name[40], version[24], installed[PATH_MAX_LEN + 96];
    lcd_color_t color = C_DIM;
    if (s_note[0]) {
        strlcpy(installed, s_note, sizeof(installed));
        color = s_note_color;
    } else if (s_clip[0]) {
        snprintf(installed, sizeof(installed), "%s %s - V pastes, Esc forgets", s_clip_cut ? "Cut" : "Copied",
                 strrchr(s_clip, '/') + 1);
        color = C_ACCENT;
    } else if (uf2_installed(name, sizeof(name), version, sizeof(version))) {
        snprintf(installed, sizeof(installed), "Installed: %s %s", name, version);
    } else {
        snprintf(installed, sizeof(installed), "Installed: (none)");
    }
    char line[(LCD_W - 2 * MARGIN) / 6 + 1];
    fit(line, installed, (LCD_W - 2 * MARGIN) / 6);
    draw_footer(line, color,
#if PICOMULTILOADER_WIFI
                "Enter open  F1 Setup  F2 Files  F4 Web  F5 USB"
#else
                "Enter open  F1 Setup  F2 Files  F5 USB drive"
#endif
    );
}

static void draw_kv(int y, const char *key, const char *value)
{
    char v[COLS + 1];
    lcd_text(MARGIN, y, key, C_DIM, FONT_LARGE);
    fit(v, value, COLS - 10);
    lcd_text(MARGIN + 70, y, v, C_FG, FONT_LARGE);
}

static void draw_confirm(void)
{
    draw_header();
    char buf[96];
    int y = LIST_Y + 4;
    lcd_text(MARGIN, y, "Flash and run this app?", C_ACCENT, FONT_LARGE);
    y += 2 * ROW_H;
    draw_kv(y, "File", s_sel_name);
    y += ROW_H;
    draw_kv(y, "Program", s_info.name[0] ? s_info.name : "(no name in the file)");
    y += ROW_H;
    draw_kv(y, "Version", s_info.version[0] ? s_info.version : "-");
    y += ROW_H;
    draw_kv(y, "Built", s_info.build_date[0] ? s_info.build_date : "-");
    y += ROW_H;
    format_size(buf, sizeof(buf), s_info.addr_hi - s_info.addr_lo);
    draw_kv(y, "Size", buf);
    y += ROW_H;
    draw_kv(y, "Target", uf2_family_name(s_info.family));
    y += ROW_H;
    snprintf(buf, sizeof(buf), "flash, %u of %u KB", (unsigned)((s_info.addr_hi - s_info.addr_lo + 1023) / 1024),
             (unsigned)(uf2_flash_capacity() / 1024));
    draw_kv(y, "Type", buf);
    draw_footer(NULL, C_FG, "Enter: flash & run    Esc: back");
}

static void draw_wrapped(int y, const char *text, lcd_color_t color)
{
    char line[COLS + 1];
    size_t len = strlen(text);
    for (size_t pos = 0; pos < len; y += ROW_H) {
        size_t n = len - pos > COLS ? COLS : len - pos;
        if (pos + n < len) { // break at the last space
            size_t sp = n;
            while (sp > 0 && text[pos + sp] != ' ') {
                sp--;
            }
            if (sp > 0) {
                n = sp;
            }
        }
        memcpy(line, text + pos, n);
        line[n] = '\0';
        lcd_text(MARGIN, y, line, color, FONT_LARGE);
        pos += n;
        while (text[pos] == ' ') {
            pos++;
        }
    }
}

static void draw_error(void)
{
    draw_header();
    int y = LIST_Y + 4;
    lcd_text(MARGIN, y, "Can't run this file", C_ERR, FONT_LARGE);
    y += 2 * ROW_H;
    draw_kv(y, "File", s_sel_name);
    y += 2 * ROW_H;
    draw_wrapped(y, s_error, C_FG);
    draw_footer(NULL, C_FG, "Esc / Enter: back");
}

static usbdrive_state_t s_usb_shown = USBDRIVE_OFF;

static void draw_usb(void)
{
    usbdrive_state_t st = usbdrive_state();
    s_usb_shown = st;
    draw_header();
    int y = LIST_Y + 4;
    lcd_text(MARGIN, y, "USB drive mode", C_ACCENT, FONT_LARGE);
    y += 2 * ROW_H;
    char buf[48];
    snprintf(buf, sizeof(buf), "%u MB", (unsigned)usbdrive_size_mb());
    draw_kv(y, "SD card", buf);
    y += 2 * ROW_H;

    const char *status, *help;
    lcd_color_t color;
    switch (st) {
    case USBDRIVE_CONNECTED:
        status = "Connected to the PC";
        color = C_OK;
        help = "The SD card is now a drive on your PC. Copy your " PML_APP_EXT " files, then eject "
               "the drive on the PC to come back here.";
        break;
    case USBDRIVE_SUSPENDED:
        status = "Cable unplugged or PC asleep";
        color = C_ERR;
        help = "Plug the cable back in, or press Esc to leave USB drive mode.";
        break;
    default:
        status = "Waiting for the PC...";
        color = C_FG;
        help = PML_USB_WAIT;
        break;
    }
    lcd_text(MARGIN, y, "Status", C_DIM, FONT_LARGE);
    lcd_text(MARGIN + 70, y, status, color, FONT_LARGE);
    y += 2 * ROW_H;
    draw_wrapped(y, help, C_DIM);
    draw_footer(NULL, C_FG, st == USBDRIVE_CONNECTED ? "Esc: stop (eject on the PC first!)"
                                                     : "Esc: back to the file list");
}

static void leave_usb(void)
{
    usbdrive_stop(); // remounts the card
    s_sd_ok = sdcard_mount();
    if (!s_sd_ok || !is_dir(s_cwd)) {
        strlcpy(s_cwd, SDCARD_MOUNT_POINT, sizeof(s_cwd));
    }
    scan_dir();
    s_screen = SCREEN_BROWSE;
}

#if PICOMULTILOADER_WIFI
static void stop_web(void);
#endif

static void enter_usb(void)
{
#if PICOMULTILOADER_WIFI
    if (web_running()) {
        stop_web(); // the PC gets the raw card; the web server can't share it
    }
#endif
    free_entries(); // the listing goes stale while the PC owns the card
    if (!usbdrive_start()) {
        s_sd_ok = sdcard_mount();
        scan_dir();
        snprintf(s_error, sizeof(s_error), "Could not start USB drive mode: no SD card, or it did not answer.");
        strlcpy(s_sel_name, "(SD card)", sizeof(s_sel_name));
        s_screen = SCREEN_ERROR;
        return;
    }
    s_screen = SCREEN_USB;
}

// ---- web server mode (F4) ---------------------------------------------------------------------
#if PICOMULTILOADER_WIFI
static uint32_t s_web_rev_shown;
static uint64_t s_web_drawn_us;

static void draw_web(void)
{
    web_status_t st;
    s_web_rev_shown = webserver_status(&st);
    s_web_drawn_us = time_us_64();
    draw_header();
    int y = LIST_Y + 4;
    lcd_text(MARGIN, y, "Web file manager", C_ACCENT, FONT_LARGE);
    y += 2 * ROW_H;

    char buf[96];
    switch (st.state) {
    case WEB_STARTING:
        lcd_text(MARGIN, y, "Starting Wi-Fi...", C_FG, FONT_LARGE);
        break;
    case WEB_CONNECTING:
        draw_kv(y, "Network", st.ssid);
        y += ROW_H;
        lcd_text(MARGIN, y, "Status", C_DIM, FONT_LARGE);
        lcd_text(MARGIN + 70, y, "Connecting...", C_FG, FONT_LARGE);
        y += 2 * ROW_H;
        draw_wrapped(y, "If it can't join within 20 s, the loader starts its own Wi-Fi network instead.", C_DIM);
        break;
    case WEB_RUNNING:
        if (st.ap_mode) {
            draw_kv(y, "Wi-Fi", st.ssid);
            y += ROW_H;
            draw_kv(y, "Password", st.password);
            y += ROW_H;
        } else {
            draw_kv(y, "Network", st.ssid);
            y += ROW_H;
        }
        lcd_text(MARGIN, y, "Open", C_DIM, FONT_LARGE);
        if (st.ip[0]) {
            snprintf(buf, sizeof(buf), "http://%s/", st.ip);
            lcd_text(MARGIN + 70, y, buf, C_OK, FONT_LARGE);
            y += ROW_H;
            lcd_text(MARGIN + 70, y, "http://" WEB_HOSTNAME ".local/", C_FG, FONT_LARGE);
        } else {
            lcd_text(MARGIN + 70, y, "(reconnecting...)", C_ERR, FONT_LARGE);
        }
        y += 2 * ROW_H;
        if (st.activity[0]) {
            char act[COLS + 1];
            fit(act, st.activity, COLS);
            lcd_text(MARGIN, y, act, C_FG, FONT_LARGE);
            y += ROW_H + 2;
            if (st.progress >= 0) {
                int w = LCD_W - 2 * MARGIN;
                lcd_fill_rect(MARGIN, y, w, 10, C_FG);
                lcd_fill_rect(MARGIN + 1, y + 1, w - 2, 8, C_BG);
                lcd_fill_rect(MARGIN + 2, y + 2, (w - 4) * st.progress / 100, 6, C_ACCENT);
            }
        }
        if (st.ap_mode) {
            draw_wrapped(FOOTER_Y - 3 * ROW_H, "Join this network, or save your own Wi-Fi in Setup (F1) to use that instead.", C_DIM);
        }
        break;
    case WEB_FAILED:
    default:
        lcd_text(MARGIN, y, "Wi-Fi failed", C_ERR, FONT_LARGE);
        y += 2 * ROW_H;
        draw_wrapped(y, st.error, C_FG);
        break;
    }
    draw_footer(st.state == WEB_FAILED ? "The server is still on until you stop it." : "Esc leaves it running in the background.",
                C_DIM, st.state == WEB_FAILED ? "F4 / Esc: stop" : "Esc: back to the files   F4: stop server");
}

static uint32_t s_web_changes_seen;

static void stop_web(void)
{
    webserver_stop();
    s_web_changes_seen = webserver_changes();
    if (!s_sd_ok || !is_dir(s_cwd)) {
        strlcpy(s_cwd, SDCARD_MOUNT_POINT, sizeof(s_cwd));
    }
    config_reload(); // the browser may have changed anything
    scan_dir();
    s_screen = SCREEN_BROWSE;
}

static void draw_progress(size_t done, size_t total);
static bool s_res_asked; // told that installing the Wi-Fi files erases the app's data

// The Wi-Fi firmware and the web page live in the last 256 KB of flash (uf2_res_*): true if they
// are there. If not, installs them from the SD card; if an app keeps data there, says so first.
static bool res_ensure(void)
{
    res_state_t st = uf2_res_check();
    if (st == RES_OK) {
        return true;
    }
    strlcpy(s_sel_name, "(Wi-Fi files)", sizeof(s_sel_name));
    if (st == RES_NO_FILE) {
        snprintf(s_error, sizeof(s_error), "This loader was built without the Wi-Fi files. Copy a release build "
                 "to the SD card.");
        s_screen = SCREEN_ERROR;
        return false;
    }
    if (st == RES_USED && !s_res_asked) {
        s_res_asked = true;
        snprintf(s_error, sizeof(s_error), "Wi-Fi needs the last 256 KB of flash, where the installed app keeps "
                 "data. Try again to install it anyway.");
        s_screen = SCREEN_ERROR;
        return false;
    }
    char err[80];
    draw_header();
    lcd_text(MARGIN, LIST_Y + 4, "Installing the Wi-Fi files...", C_ACCENT, FONT_LARGE);
    draw_footer(NULL, C_FG, "Do not switch off");
    lcd_flush();
    draw_progress(0, 1);
    if (!uf2_res_install(draw_progress, err, sizeof(err))) {
        snprintf(s_error, sizeof(s_error), "Could not install the Wi-Fi files: %s", err);
        s_screen = SCREEN_ERROR;
        return false;
    }
    return true;
}

static void enter_web(void)
{
    if (!s_sd_ok) {
        snprintf(s_error, sizeof(s_error), "Insert an SD card first.");
        strlcpy(s_sel_name, "(SD card)", sizeof(s_sel_name));
        s_screen = SCREEN_ERROR;
        return;
    }
    if (!res_ensure()) {
        return;
    }
    s_web_changes_seen = webserver_changes();
    if (!webserver_start()) {
        snprintf(s_error, sizeof(s_error), "Could not start the web server: the Wi-Fi chip did not start.");
        strlcpy(s_sel_name, "(web server)", sizeof(s_sel_name));
        s_screen = SCREEN_ERROR;
        return;
    }
    s_screen = SCREEN_WEB;
}
#endif

// ---- Setup (F1) -------------------------------------------------------------------------------
// Setup can switch to the graphical menu (RP2350: the boot stub loads the one the "ui" setting picks)
#define MENU_SWITCH PML_MENU_SWITCH
enum {
#if PICOMULTILOADER_WIFI
    WF_SSID, WF_PASS, WF_SHOW, WF_SCAN, WF_SAVE, WF_FORGET, WF_AUTO,
#endif
    WF_START,
#if MENU_SWITCH
    WF_MENU,
#endif
    WF_HELP, WF_ROWS
};
#define WF_ROW_H   17
#define WF_FIELD_X (MARGIN + 74)
#define WF_COLS    ((LCD_W - MARGIN - WF_FIELD_X - 4) / 7)
#define MAX_APS    24

static int s_wf_row;
static char s_wf_msg[64];
static lcd_color_t s_wf_msg_color;
#if PICOMULTILOADER_WIFI
static char s_wf_ssid[33], s_wf_pass[65];
static bool s_wf_show, s_wf_dirty;
static bool s_web_auto; // start the web server at switch-on
static web_ap_t s_aps[MAX_APS];
static int s_ap_count, s_ap_sel, s_ap_top;
#endif

static void wf_message(const char *msg, lcd_color_t color)
{
    strlcpy(s_wf_msg, msg, sizeof(s_wf_msg));
    s_wf_msg_color = color;
}

// ---- help (F1 > Help) -------------------------------------------------------------------------
// "#" starts a heading, "" is a blank line; everything else is wrapped to the screen width.
static const char *const HELP_TEXT[] = {
    "#What it does",
#if PML_RP2040
    "Copy Raspberry Pi Pico (RP2040) programs (" PML_APP_EXT " files) to the SD card, pick one here, and the loader flashes it and boots it.",
#elif PML_P4
    "Copy ESP32-P4 firmware (" PML_APP_EXT " files) to the SD card, pick one here, and the loader flashes it and boots it.",
#else
    "Copy Raspberry Pi Pico 2 (RP2350) programs (" PML_APP_EXT " files) to the SD card, pick one here, and the loader flashes it and boots it.",
#endif
    "",
    "#The file list",
    "Up/Down, PgUp/PgDn, Home/End: move.",
    "Enter or Right: open a folder, or show the details of a " PML_APP_EXT " file.",
    "Enter on the details screen: flash and run it. Esc: back.",
    "Backspace or Left: parent folder.",
    "The installed app starts after flashing, or on power-on.",
#if PICOMULTILOADER_WIFI
    "F1: Setup (Wi-Fi network, start folder) and this help.",
    "F2: copy, move or delete. F4: web file manager. F5: USB drive mode.",
#else
    "F1: Setup (start folder) and this help.",
    "F2: copy, move or delete. F5: USB drive mode.",
#endif
    "Only folders and " PML_APP_EXT " files are listed. The last folder and file are remembered.",
    "No card? Insert a FAT32 card and press Enter.",
    "",
    "#Copy, move and delete (F2)",
    "F2 opens a menu for the selected file or folder: Copy, Cut (to move it), Paste and Delete.",
    "Shortcuts in the file list: C copy, X cut, V paste into the folder shown, Del delete. Esc forgets what was copied.",
    "Copy or Cut, go to another folder, then Paste. Pasting a copy where the name is taken adds a number, e.g. app (2)" PML_APP_EXT ".",
    "Deleting a folder deletes everything in it.",
#if PML_MENU_FILES
    PML_LOADER_GUI_NAME " and " PML_LOADER_CLASSIC_NAME " in the root (the menus) can't be deleted or moved from here.",
#endif
    "",
    "#Installing the loader",
#if PML_P4
    "Flash PicoMultiLoader-esp32p4.bin at 0x0 over the USB-C port (esptool or the web flasher): the loader sits in the "
    "factory partition and the apps you pick go to the app partition, so the loader is never overwritten.",
#elif PML_RP2040
    "PicoMultiLoader is the Pico's own firmware, no other bootloader needed: hold BOOTSEL, plug in USB and copy "
    "PicoMultiLoader-rp2040-classic.uf2 to the drive that appears (PicoMultiLoader-rp2040.uf2 is the graphical "
    "menu).",
#else
    "PicoMultiLoader replaces uf2loader: hold BOOTSEL, plug in USB and copy " PML_STUB_NAME " (an 8 KB boot "
    "stub) to the drive that appears. Put " PML_LOADER_CLASSIC_NAME " (this menu) and " PML_LOADER_GUI_NAME " (the graphical one) in the "
    "root of the SD card: the stub loads the one Setup > Menu style picks, or the other if it is missing.",
    "Without that file the menu can't open; the stub then starts the app, or BOOTSEL if there is none.",
#endif
    "",
    "#Back to the loader",
#if PML_P4
    "Hold Up, F1 or F5 while pressing reset or switching on: this menu opens instead of the app. The board's BOOT "
    "button also works: press it within 0.5 s after releasing RESET.",
    "It also opens when no app is installed. Your own apps can call picomultiloader_reboot_to_menu() from loader_api.h.",
#else
    "Hold Up, F1 or F5 while switching on: this menu opens instead of the app. "
    "It also opens when no app is installed, and when an app asks for it (the uf2loader way).",
#endif
    "",
    "#Which files work",
#if PML_P4
    "App images for the ESP32-P4 (ESP-IDF, Arduino, MicroPython) built for this chip revision. Merged *.factory.bin "
    "images work too: only the app part is used, and the bootloader is never overwritten.",
#else
#if PML_RP2040
    "UF2 files for the RP2040 built to run from flash (the normal Pico SDK build), up to 1788 KB.",
#else
    "UF2 files for the RP2350 built to run from flash (the normal Pico SDK build), up to " PML_APP_KB " KB. RP2040 files are refused.",
#endif
    "RAM-only (no_flash) apps are not supported. The installed app keeps working after a restart.",
#endif
    "Each file is checked before flashing; an unsuitable one shows why.",
    "",
    "#Setup (F1)",
#if PICOMULTILOADER_WIFI
    "Type the network name and password, or choose Scan for networks and pick one.",
    "Up/Down or Tab: move. Backspace: delete. Enter: select.",
    "Save keeps the network in picomultiloader.cfg on the SD card. Forget removes it.",
    "2.4 GHz networks only. Passwords are 8-64 characters, or empty for an open network.",
    "Wi-Fi autostart: ON starts the web file manager in the background at switch-on, as if you pressed F4 and then Esc. OFF (the default) waits for F4.",
#else
    "Up/Down: move. Enter: select. Settings are kept in picomultiloader.cfg on the SD card.",
#endif
    "Start folder: the folder the file list opens in at switch-on. Choose one, or Remember the last folder (the default).",
#if PML_MENU_SWITCH
    "Menu style: Enter switches to the graphical menu (Home, Files, control center) and restarts. Its Control center "
    "(F1) switches back.",
#endif
    "",
#if PICOMULTILOADER_WIFI
    "#Web file manager (F4)",
    "Joins your saved network and shows the address to open in a browser. http://" WEB_HOSTNAME ".local/ often works too.",
    "With no network saved, or if joining fails within 20 s, it makes its own network PicoMultiLoader-XXXX. Its password and the address http://192.168.4.1/ are shown on screen.",
    "In the browser: upload (drag and drop works), download, rename, delete, new folder, and Flash a " PML_APP_EXT " straight away.",
    "There is no login: use it on trusted networks only.",
    "Esc goes back to the files and keeps the server running. A Wi-Fi icon at the top shows it is on: green ready, blue starting, amber reconnecting, red failed. The file list refreshes when the browser changes files.",
    "F4 shows the server screen again; F4 there stops it. Flashing a file or USB drive mode stops it too.",
    "",
#endif
    "#USB drive mode (F5)",
    "Shows the SD card on a PC as a USB drive. " PML_USB_HELP,
    "Eject the drive on the PC when done: the loader takes the card back by itself. Esc also leaves, but only press it after ejecting.",
#if PICOMULTILOADER_WIFI
    "Starting USB drive mode stops the web server.",
#endif
    "",
    "#Serial console",
    "115200 baud on the " PML_SERIAL_PORT ". Arrows, Enter, Backspace, Del, Esc, F1, F2, F4, F5 and typing work like the PicoCalc keyboard.",
    "",
    "#This help",
    "Up/Down: scroll. PgUp/PgDn: page. Home/End: top/bottom. Esc: back.",
};

#define HELP_MAX_LINES 200
typedef struct {
    const char *text;
    uint8_t len;
    bool heading;
} help_line_t;

static help_line_t s_help[HELP_MAX_LINES];
static int s_help_count, s_help_top;

static void help_add(const char *text, size_t len, bool heading)
{
    if (s_help_count < HELP_MAX_LINES) {
        s_help[s_help_count++] = (help_line_t){text, (uint8_t)len, heading};
    }
}

// Wrap HELP_TEXT into screen lines (once).
static void help_layout(void)
{
    if (s_help_count) {
        return;
    }
    for (size_t i = 0; i < sizeof(HELP_TEXT) / sizeof(HELP_TEXT[0]); i++) {
        const char *t = HELP_TEXT[i];
        bool heading = t[0] == '#';
        t += heading;
        size_t len = strlen(t);
        if (!len) {
            help_add("", 0, false);
        }
        for (size_t pos = 0; pos < len;) {
            size_t n = len - pos > COLS - 1 ? COLS - 1 : len - pos; // leave room for the scroll bar
            if (pos + n < len) { // break at the last space
                size_t sp = n;
                while (sp > 0 && t[pos + sp] != ' ') {
                    sp--;
                }
                if (sp > 0) {
                    n = sp;
                }
            }
            help_add(t + pos, n, heading);
            pos += n;
            while (t[pos] == ' ') {
                pos++;
            }
        }
    }
}

static void enter_help(void)
{
    help_layout();
    s_help_top = 0;
    s_screen = SCREEN_HELP;
}

static void draw_help(void)
{
    draw_header();
    int max_top = s_help_count > LIST_ROWS ? s_help_count - LIST_ROWS : 0;
    if (s_help_top > max_top) {
        s_help_top = max_top;
    }
    for (int r = 0; r < LIST_ROWS && s_help_top + r < s_help_count; r++) {
        const help_line_t *l = &s_help[s_help_top + r];
        char line[COLS + 1];
        memcpy(line, l->text, l->len);
        line[l->len] = '\0';
        lcd_text(MARGIN, LIST_Y + r * ROW_H, line, l->heading ? C_ACCENT : C_FG, FONT_LARGE);
    }
    if (max_top) { // scroll bar
        int track = LIST_ROWS * ROW_H;
        int h = track * LIST_ROWS / s_help_count;
        int y = LIST_Y + (track - h) * s_help_top / max_top;
        lcd_fill_rect(LCD_W - 3, y - 1, 2, h, C_DIM);
    }
    char where[32];
    int last = s_help_top + LIST_ROWS < s_help_count ? s_help_top + LIST_ROWS : s_help_count;
    snprintf(where, sizeof(where), "Help  line %d of %d", last, s_help_count);
    draw_footer(where, C_DIM, "Up/Down scroll  PgUp/PgDn page  Esc back");
}

static bool help_key(int key)
{
    switch (key) {
    case KEY_UP:
        s_help_top -= s_help_top > 0;
        return true;
    case KEY_DOWN:
        s_help_top++; // clamped when drawing
        return true;
    case KEY_PAGE_UP:
    case KEY_LEFT:
        s_help_top = s_help_top > LIST_ROWS - 1 ? s_help_top - (LIST_ROWS - 1) : 0;
        return true;
    case KEY_PAGE_DOWN:
    case KEY_RIGHT:
    case ' ':
        s_help_top += LIST_ROWS - 1;
        return true;
    case KEY_HOME:
        s_help_top = 0;
        return true;
    case KEY_END:
        s_help_top = s_help_count;
        return true;
    case KEY_ESC:
    case KEY_ENTER:
    case KEY_BACKSPACE:
    case KEY_F1:
        s_screen = SCREEN_WIFI;
        return true;
    default:
        return false;
    }
}

static void enter_wifi(void)
{
#if PICOMULTILOADER_WIFI
    if (!s_sd_ok || !web_wifi_load(s_wf_ssid, sizeof(s_wf_ssid), s_wf_pass, sizeof(s_wf_pass))) {
        s_wf_ssid[0] = s_wf_pass[0] = '\0';
    }
    s_wf_show = false;
    s_wf_dirty = false;
    s_wf_row = s_wf_ssid[0] ? WF_PASS : WF_SSID;
    wf_message(s_wf_ssid[0] ? "This network is used when you press F4." : "No network set up yet.", C_DIM);
#else
    s_wf_row = WF_START;
    wf_message("", C_DIM);
#endif
    s_screen = SCREEN_WIFI;
}

// ---- start folder (Setup) ---------------------------------------------------------------------
// Rows: "use this folder", "remember the last folder", then ".." (below the root) and subfolders.
enum { PICK_USE, PICK_LAST, PICK_FIRST };
#define MAX_PICK 128

static char s_start_dir[PATH_MAX_LEN]; // folder to open at switch-on, "/" = root; "" = the last one used
static char s_pick[PATH_MAX_LEN];      // folder being looked at in the picker ("" = root)
static char *s_pick_dirs[MAX_PICK];
static int s_pick_count, s_pick_sel, s_pick_top;

static bool pick_at_root(void)
{
    return strcmp(s_pick, SDCARD_MOUNT_POINT) == 0;
}

static int pick_rows(void)
{
    return PICK_FIRST + (pick_at_root() ? 0 : 1) + s_pick_count;
}

// Subfolder index for a row, -1 for "..", -2 for the two fixed rows.
static int pick_dir_index(int row)
{
    if (row < PICK_FIRST) {
        return -2;
    }
    row -= PICK_FIRST;
    if (!pick_at_root()) {
        if (row == 0) {
            return -1;
        }
        row--;
    }
    return row;
}

static int cmp_names(const void *a, const void *b)
{
    return strcasecmp(*(char *const *)a, *(char *const *)b);
}

static void pick_scan(void)
{
    for (int i = 0; i < s_pick_count; i++) {
        free(s_pick_dirs[i]);
    }
    s_pick_count = 0;
    s_pick_sel = s_pick_top = 0;
    FF_DIR dir;
    if (f_opendir(&dir, sd_path(s_pick)) != FR_OK) {
        return;
    }
    FILINFO fi;
    while (s_pick_count < MAX_PICK && f_readdir(&dir, &fi) == FR_OK && fi.fname[0]) {
        if (!(fi.fattrib & AM_DIR) || hidden(&fi)) {
            continue;
        }
        char *name = strdup(fi.fname);
        if (name) {
            s_pick_dirs[s_pick_count++] = name;
        }
    }
    f_closedir(&dir);
    qsort(s_pick_dirs, s_pick_count, sizeof(s_pick_dirs[0]), cmp_names);
}

// "SD/apps" for "/apps", "SD/" for the root.
static void sd_name(char *out, size_t len, const char *path)
{
    snprintf(out, len, "SD%s", path[0] ? path : "/");
}

static void enter_pick(void)
{
    if (!s_sd_ok) {
        wf_message("Insert an SD card first.", C_ERR);
        return;
    }
    const char *from = s_start_dir[0] ? s_start_dir : s_cwd;
    copy_dir(s_pick, sizeof(s_pick), is_dir(from) ? from : SDCARD_MOUNT_POINT);
    pick_scan();
    s_screen = SCREEN_PICK;
}

static void draw_pick(void)
{
    s_path_override = s_pick;
    draw_header();
    s_path_override = NULL;
    int n = pick_rows();
    if (s_pick_sel < s_pick_top) {
        s_pick_top = s_pick_sel;
    } else if (s_pick_sel >= s_pick_top + LIST_ROWS) {
        s_pick_top = s_pick_sel - LIST_ROWS + 1;
    }
    for (int r = 0; r < LIST_ROWS && s_pick_top + r < n; r++) {
        int row = s_pick_top + r, y = LIST_Y + r * ROW_H;
        bool sel = row == s_pick_sel;
        if (sel) {
            lcd_fill_rect(MARGIN - 4, y - 1, LCD_W - 2 * (MARGIN - 4), ROW_H, C_SEL_BG);
        }
        char label[COLS + 1], buf[PATH_MAX_LEN + 8];
        int d = pick_dir_index(row);
        lcd_color_t fg = sel ? C_SEL_FG : C_FG;
        if (row == PICK_USE) {
            fit(label, "Use this folder", COLS);
            fg = sel ? C_SEL_FG : C_OK;
        } else if (row == PICK_LAST) {
            fit(label, "Remember the last folder instead", COLS);
            fg = sel ? C_SEL_FG : C_ACCENT;
        } else if (d == -1) {
            fit(label, "[..]", COLS);
        } else {
            snprintf(buf, sizeof(buf), "[%s]", s_pick_dirs[d]);
            fit(label, buf, COLS);
        }
        lcd_text(MARGIN, y, label, fg, FONT_LARGE);
    }
    if (n > LIST_ROWS) { // scroll bar
        int track = LIST_ROWS * ROW_H;
        int h = track * LIST_ROWS / n;
        int y = LIST_Y + (track - h) * s_pick_top / (n - LIST_ROWS);
        lcd_fill_rect(LCD_W - 3, y - 1, 2, h, C_DIM);
    }
    draw_footer("Choose the folder to open at switch-on", C_DIM, "Enter open/choose  Left up  Esc cancel");
}

static void pick_up(void)
{
    char *slash = strrchr(s_pick, '/');
    if (pick_at_root() || !slash) {
        return;
    }
    char prev[64];
    strlcpy(prev, slash + 1, sizeof(prev));
    *slash = '\0';
    pick_scan();
    for (int row = PICK_FIRST; row < pick_rows(); row++) { // select the folder we came from
        int d = pick_dir_index(row);
        if (d >= 0 && strcmp(s_pick_dirs[d], prev) == 0) {
            s_pick_sel = row;
            break;
        }
    }
}

static bool pick_key(int key)
{
    int n = pick_rows();
    switch (key) {
    case KEY_UP:
        s_pick_sel = s_pick_sel > 0 ? s_pick_sel - 1 : n - 1;
        return true;
    case KEY_DOWN:
        s_pick_sel = s_pick_sel + 1 < n ? s_pick_sel + 1 : 0;
        return true;
    case KEY_PAGE_UP:
        s_pick_sel = s_pick_sel > LIST_ROWS ? s_pick_sel - LIST_ROWS : 0;
        return true;
    case KEY_PAGE_DOWN:
        s_pick_sel = s_pick_sel + LIST_ROWS < n ? s_pick_sel + LIST_ROWS : n - 1;
        return true;
    case KEY_HOME:
        s_pick_sel = 0;
        return true;
    case KEY_END:
        s_pick_sel = n - 1;
        return true;
    case KEY_BACKSPACE:
    case KEY_LEFT:
        pick_up();
        return true;
    case KEY_ESC:
        s_screen = SCREEN_WIFI;
        return true;
    case KEY_ENTER:
    case KEY_RIGHT:
        break;
    default:
        return false;
    }
    int d = pick_dir_index(s_pick_sel);
    if (s_pick_sel == PICK_USE || s_pick_sel == PICK_LAST) {
        if (key == KEY_RIGHT) {
            return true;
        }
        char msg[64], name[48];
        if (s_pick_sel == PICK_USE) {
            strlcpy(s_start_dir, sd_path(s_pick), sizeof(s_start_dir));
            sd_name(name, sizeof(name), s_pick);
            snprintf(msg, sizeof(msg), "Opens %.40s at switch-on.", name);
        } else {
            s_start_dir[0] = '\0';
            snprintf(msg, sizeof(msg), "Opens the last folder used.");
        }
        save_setting("start_dir", s_start_dir);
        printf("ui: start folder %s\n", s_start_dir[0] ? s_start_dir : "(last used)");
        wf_message(msg, C_OK);
        s_screen = SCREEN_WIFI;
    } else if (d == -1) {
        pick_up();
    } else if (strlen(s_pick) + 1 + strlen(s_pick_dirs[d]) < sizeof(s_pick)) {
        strlcat(s_pick, "/", sizeof(s_pick));
        strlcat(s_pick, s_pick_dirs[d], sizeof(s_pick));
        pick_scan();
    }
    return true;
}

static void draw_option(int y, const char *text, bool sel)
{
    if (sel) {
        lcd_fill_rect(MARGIN - 4, y - 3, LCD_W - 2 * (MARGIN - 4), ROW_H + 2, C_SEL_BG);
    }
    lcd_text(MARGIN, y, text, sel ? C_SEL_FG : C_FG, FONT_LARGE);
}

#if MENU_SWITCH
static void draw_wifi(void);

// The graphical menu instead of this one: saved, then a restart loads it
static void switch_menu(void)
{
    if (!s_sd_ok) {
        wf_message("Insert the SD card first.", C_ERR);
#if PML_MENU_FILES
    } else if (!fileops_exists(UF2_LOADER_GUI)) {
        wf_message("Copy " PML_LOADER_GUI_NAME " to the SD card first.", C_ERR);
#endif
    } else if (!config_set("ui", "")) {
        wf_message("Could not save (SD card?).", C_ERR);
    } else {
        wf_message("Restarting...", C_OK);
        draw_wifi();
        lcd_flush();
        uf2_restart_menu();
    }
}
#endif

static void draw_start_option(int y)
{
    char start[COLS + 1], buf[PATH_MAX_LEN + 24], name[PATH_MAX_LEN + 4];
    if (s_start_dir[0]) {
        sd_name(name, sizeof(name), strcmp(s_start_dir, "/") == 0 ? "" : s_start_dir);
    } else {
        strlcpy(name, "last used", sizeof(name));
    }
    snprintf(buf, sizeof(buf), "Start folder: %s", name);
    fit(start, buf, COLS);
    draw_option(y, start, s_wf_row == WF_START);
}

#if PICOMULTILOADER_WIFI
static void draw_field(int y, const char *label, const char *text, bool masked, bool sel)
{
    lcd_text(MARGIN, y, label, sel ? C_ACCENT : C_DIM, FONT_LARGE);
    lcd_fill_rect(WF_FIELD_X - 4, y - 3, LCD_W - MARGIN - WF_FIELD_X + 4, ROW_H + 2, sel ? C_SEL_BG : C_FIELD);
    char shown[66];
    size_t len = strlen(text);
    if (masked) {
        memset(shown, '*', len);
        shown[len] = '\0';
    } else {
        strlcpy(shown, text, sizeof(shown));
    }
    if (sel) {
        strlcat(shown, "_", sizeof(shown)); // cursor
    }
    size_t n = strlen(shown);
    const char *tail = n > WF_COLS ? shown + n - WF_COLS : shown; // keep the end (where you type) visible
    lcd_text(WF_FIELD_X, y, tail, sel ? C_SEL_FG : C_FG, FONT_LARGE);
}

static void draw_wifi(void)
{
    draw_header();
    int y = LIST_Y + 4;
    int x = lcd_text(MARGIN, y, "Setup", C_ACCENT, FONT_LARGE);
    lcd_text(x + 10, y, "Wi-Fi for the web server (F4)", C_DIM, FONT_LARGE);
    y += WF_ROW_H + 3;
    draw_field(y, "Network", s_wf_ssid, false, s_wf_row == WF_SSID);
    y += WF_ROW_H;
    draw_field(y, "Password", s_wf_pass, !s_wf_show, s_wf_row == WF_PASS);
    y += WF_ROW_H + 3;
    draw_option(y, s_wf_show ? "Show password: yes" : "Show password: no", s_wf_row == WF_SHOW);
    y += WF_ROW_H;
    draw_option(y, "Scan for networks...", s_wf_row == WF_SCAN);
    y += WF_ROW_H;
    draw_option(y, s_wf_dirty ? "Save *" : "Save", s_wf_row == WF_SAVE);
    y += WF_ROW_H;
    draw_option(y, "Forget this network", s_wf_row == WF_FORGET);
    y += WF_ROW_H + 3;
    draw_option(y, s_web_auto ? "Wi-Fi autostart: ON" : "Wi-Fi autostart: OFF", s_wf_row == WF_AUTO);
    y += WF_ROW_H;
    draw_start_option(y);
    y += WF_ROW_H;
#if MENU_SWITCH
    draw_option(y, "Menu style: classic", s_wf_row == WF_MENU);
    y += WF_ROW_H;
#endif
    draw_option(y, "Help: how to use the loader", s_wf_row == WF_HELP);
    y += WF_ROW_H + 4;
    if (s_wf_msg[0]) { // the last result, else a hint for the row (no room for both)
        lcd_text(MARGIN, y, s_wf_msg, s_wf_msg_color, FONT_LARGE);
    } else {
        draw_wrapped(y, s_wf_row <= WF_PASS    ? "Type to edit, Backspace deletes. 2.4 GHz networks only."
                        : s_wf_row == WF_HELP ? "Keys, flashing, Wi-Fi, web and USB drive mode explained."
                        : s_wf_row == WF_START ? "The folder the file list opens in when you switch on."
#if MENU_SWITCH
                        : s_wf_row == WF_MENU  ? "Enter: the graphical menu instead. Restarts."
#endif
                        : s_wf_row == WF_AUTO  ? "ON: the web file manager starts by itself at switch-on."
                                              : "F4 joins this network and starts the web file manager.",
                     C_DIM);
    }
    draw_footer(NULL, C_FG, s_wf_dirty ? "Up/Down move  Enter select  Esc discard"
                                       : "Up/Down move  Enter select  Esc back");
}

static void draw_signal(int x, int y, int rssi, lcd_color_t color)
{
    int bars = rssi >= -55 ? 4 : rssi >= -67 ? 3 : rssi >= -78 ? 2 : 1;
    for (int i = 0; i < 4; i++) {
        int h = 3 + 3 * i;
        lcd_fill_rect(x + i * 4, y + 12 - h, 3, h, i < bars ? color : C_SIG_OFF);
    }
}

static void draw_wifi_scan(void)
{
    draw_header();
    lcd_text(MARGIN, LIST_Y - 2, s_ap_count ? "Choose a network" : "No networks found", C_ACCENT, FONT_LARGE);
    int top = LIST_Y + ROW_H + 2, rows = (FOOTER_Y - 4 - top) / ROW_H;
    if (s_ap_sel < s_ap_top) {
        s_ap_top = s_ap_sel;
    } else if (s_ap_sel >= s_ap_top + rows) {
        s_ap_top = s_ap_sel - rows + 1;
    }
    for (int r = 0; r < rows && s_ap_top + r < s_ap_count; r++) {
        int i = s_ap_top + r, y = top + r * ROW_H;
        bool sel = i == s_ap_sel;
        if (sel) {
            lcd_fill_rect(MARGIN - 4, y - 1, LCD_W - 2 * (MARGIN - 4), ROW_H, C_SEL_BG);
        }
        char name[COLS + 1];
        fit(name, s_aps[i].ssid, COLS - 6);
        lcd_text(MARGIN, y, name, sel ? C_SEL_FG : C_FG, FONT_LARGE);
        if (!s_aps[i].secure) {
            lcd_text(LCD_W - MARGIN - 18 - 7 * 5, y, "open", sel ? C_SEL_FG : C_DIM, FONT_LARGE);
        }
        draw_signal(LCD_W - MARGIN - 16, y, s_aps[i].rssi, sel ? C_SEL_FG : C_OK);
    }
    draw_footer(NULL, C_FG, s_ap_count ? "Up/Down select  Enter choose  Esc back" : "Esc: back");
}

static void wifi_scan(void)
{
    if (web_running()) {
        wf_message("Stop the web server (F4) to scan.", C_ERR);
        return;
    }
    if (!res_ensure()) {
        return;
    }
    wf_message("Scanning...", C_FG);
    draw_wifi();
    lcd_flush();
    int n = web_wifi_scan(s_aps, MAX_APS);
    if (n < 0) {
        wf_message("Scan failed - is the Wi-Fi chip working?", C_ERR);
        return;
    }
    s_ap_count = n;
    s_ap_sel = s_ap_top = 0;
    s_screen = SCREEN_WIFI_SCAN;
}

static void wifi_save(void)
{
    size_t pl = strlen(s_wf_pass);
    if (!s_wf_ssid[0]) {
        wf_message("Enter the network name first.", C_ERR);
        s_wf_row = WF_SSID;
    } else if (pl > 0 && pl < 8) {
        wf_message("The password needs 8+ characters.", C_ERR);
        s_wf_row = WF_PASS;
    } else if (!s_sd_ok || !web_wifi_save(s_wf_ssid, s_wf_pass)) {
        wf_message("Could not save (SD card?).", C_ERR);
    } else {
        s_wf_dirty = false;
        wf_message(web_running() ? "Saved. Restart the web server to use it." : "Saved. Press F4 to connect.", C_OK);
    }
}
#else
static void draw_wifi(void)
{
    draw_header();
    int y = LIST_Y + 4;
    lcd_text(MARGIN, y, "Setup", C_ACCENT, FONT_LARGE);
    y += WF_ROW_H + 3;
    draw_start_option(y);
    y += WF_ROW_H;
#if MENU_SWITCH
    draw_option(y, "Menu style: classic", s_wf_row == WF_MENU);
    y += WF_ROW_H;
#endif
    draw_option(y, "Help: how to use the loader", s_wf_row == WF_HELP);
    y += WF_ROW_H + 4;
    lcd_text(MARGIN, y, s_wf_msg, s_wf_msg_color, FONT_LARGE);
    y += ROW_H + 2;
    draw_wrapped(y, s_wf_row == WF_HELP ? "Keys, flashing and USB drive mode explained."
#if MENU_SWITCH
                    : s_wf_row == WF_MENU ? "Enter: the graphical menu instead. Restarts."
#endif
                                        : "The folder the file list opens in when you switch on.",
                 C_DIM);
    draw_footer(NULL, C_FG, "Up/Down move  Enter select  Esc back");
}
#endif

// Returns false if the key isn't used here.
static bool wifi_key(int key)
{
#if PICOMULTILOADER_WIFI
    char *field = s_wf_row == WF_SSID ? s_wf_ssid : s_wf_row == WF_PASS ? s_wf_pass : NULL;
    size_t cap = s_wf_row == WF_SSID ? sizeof(s_wf_ssid) : sizeof(s_wf_pass);
    if (field && key >= 0x20 && key < 0x7F) {
        size_t len = strlen(field);
        if (len + 1 < cap) {
            field[len] = (char)key;
            field[len + 1] = '\0';
            s_wf_dirty = true;
        }
        return true;
    }
#endif
    switch (key) {
    case KEY_UP:
        s_wf_row = (s_wf_row + WF_ROWS - 1) % WF_ROWS;
        s_wf_msg[0] = '\0';
        return true;
    case KEY_DOWN:
    case KEY_TAB:
        s_wf_row = (s_wf_row + 1) % WF_ROWS;
        s_wf_msg[0] = '\0';
        return true;
    case KEY_HOME:
        s_wf_row = 0;
        return true;
    case KEY_END:
        s_wf_row = WF_ROWS - 1; // Help
        return true;
#if PICOMULTILOADER_WIFI
    case KEY_BACKSPACE:
    case KEY_DEL:
        if (field && field[0]) {
            field[strlen(field) - 1] = '\0';
            s_wf_dirty = true;
        }
        return true;
#endif
    case KEY_ESC:
    case KEY_F1:
        s_screen = SCREEN_BROWSE;
        return true;
    case KEY_ENTER:
        break;
    default:
        return false;
    }
    switch (s_wf_row) {
#if PICOMULTILOADER_WIFI
    case WF_SSID:
        s_wf_row = WF_PASS;
        break;
    case WF_PASS:
        s_wf_row = WF_SAVE;
        break;
    case WF_SHOW:
        s_wf_show = !s_wf_show;
        break;
    case WF_SCAN:
        wifi_scan();
        break;
    case WF_SAVE:
        wifi_save();
        break;
    case WF_FORGET:
        web_wifi_save("", "");
        s_wf_ssid[0] = s_wf_pass[0] = '\0';
        s_wf_dirty = false;
        s_wf_row = WF_SSID;
        wf_message(web_running() ? "Forgotten. Used when the server restarts." : "Forgotten. F4 will start its own network.", C_OK);
        break;
    case WF_AUTO:
        s_web_auto = !s_web_auto;
        save_setting("web_auto", s_web_auto ? "1" : "0");
        printf("ui: Wi-Fi autostart %s\n", s_web_auto ? "on" : "off");
        wf_message(s_web_auto ? "The web server starts at switch-on." : "The web server waits for F4.", C_OK);
        break;
#endif
    case WF_START:
        enter_pick();
        break;
#if MENU_SWITCH
    case WF_MENU:
        switch_menu();
        break;
#endif
    case WF_HELP:
        enter_help();
        break;
    }
    return true;
}

#if PICOMULTILOADER_WIFI
static bool wifi_scan_key(int key)
{
    switch (key) {
    case KEY_UP:
        s_ap_sel = s_ap_sel > 0 ? s_ap_sel - 1 : (s_ap_count ? s_ap_count - 1 : 0);
        return true;
    case KEY_DOWN:
        s_ap_sel = s_ap_sel + 1 < s_ap_count ? s_ap_sel + 1 : 0;
        return true;
    case KEY_ENTER:
        if (s_ap_count) {
            web_ap_t *ap = &s_aps[s_ap_sel];
            if (strcmp(ap->ssid, s_wf_ssid) != 0) {
                strlcpy(s_wf_ssid, ap->ssid, sizeof(s_wf_ssid));
                s_wf_pass[0] = '\0';
                s_wf_dirty = true;
            }
            s_wf_row = ap->secure ? WF_PASS : WF_SAVE;
            wf_message(ap->secure ? "Now type the password, then Save." : "Open network: just Save.", C_FG);
        }
        s_screen = SCREEN_WIFI;
        return true;
    case KEY_ESC:
    case KEY_BACKSPACE:
    case KEY_LEFT:
        s_screen = SCREEN_WIFI;
        return true;
    default:
        return false;
    }
}
#endif

static bool inspect_file(void);
static void flash_and_run(void);
static void draw_progress(size_t done, size_t total);

// Rescan the current folder, keeping the selection where possible.
static void rescan_dir(void)
{
    char name[64] = "";
    int sel = s_sel;
    entry_t *e = item_count() ? item_entry(s_sel) : NULL;
    if (e) {
        strlcpy(name, e->name, sizeof(name));
    }
    if (!is_dir(s_cwd)) { // the browser removed this folder
        strlcpy(s_cwd, SDCARD_MOUNT_POINT, sizeof(s_cwd));
        name[0] = '\0';
        sel = 0;
    }
    scan_dir();
    int n = item_count();
    s_sel = sel < n ? sel : (n > 0 ? n - 1 : 0);
    for (int i = 0; name[0] && i < n; i++) {
        entry_t *it = item_entry(i);
        if (it && strcmp(it->name, name) == 0) {
            s_sel = i;
            break;
        }
    }
}

// ---- copy / move / delete (F2) ----------------------------------------------------------------
enum { FA_COPY, FA_CUT, FA_PASTE, FA_DELETE, FA_FORGET };
static int s_fa_items[5], s_fa_count, s_fa_sel;
static char s_fa_path[PATH_MAX_LEN + 64]; // the file or folder the menu / delete screen is about
static bool s_fa_is_dir;

static void note(lcd_color_t color, const char *fmt, const char *arg)
{
    snprintf(s_note, sizeof(s_note), fmt, arg);
    s_note_color = color;
}

// The selected file or folder (not ".."); fills s_fa_path.
static entry_t *selected_entry(void)
{
    entry_t *e = item_count() ? item_entry(s_sel) : NULL;
    if (e) {
        snprintf(s_fa_path, sizeof(s_fa_path), "%s/%s", s_cwd, e->name);
        s_fa_is_dir = e->is_dir;
    }
    return e;
}

// The loader itself on the RP2350: the boot stub loads this menu (or the graphical one) from it.
static bool protected_path(const char *path)
{
#if PML_MENU_FILES
    return strcasecmp(path, UF2_LOADER_GUI) == 0 || strcasecmp(path, UF2_LOADER_CLASSIC) == 0;
#else
    (void)path;
    return false;
#endif
}

static void select_name(const char *name)
{
    for (int i = 0; i < item_count(); i++) {
        entry_t *e = item_entry(i);
        if (e && strcmp(e->name, name) == 0) {
            s_sel = i;
            return;
        }
    }
}

static void mark(bool cut)
{
    entry_t *e = selected_entry();
    if (!e) {
        return;
    }
    if (cut && protected_path(s_fa_path)) {
        note(C_ERR, "%s is the loader menu; it stays here.", e->name);
        return;
    }
    strlcpy(s_clip, s_fa_path, sizeof(s_clip));
    s_clip_cut = cut;
}

static void ask_delete(void)
{
    entry_t *e = selected_entry();
    if (!e) {
        return;
    }
    if (protected_path(s_fa_path)) {
        note(C_ERR, "%s is the loader menu; delete it from a PC.", e->name);
        s_screen = SCREEN_BROWSE;
        return;
    }
    s_screen = SCREEN_DELETE;
}

static void draw_delete(void)
{
    draw_header();
    int y = LIST_Y + 4;
    lcd_text(MARGIN, y, s_fa_is_dir ? "Delete this folder?" : "Delete this file?", C_ERR, FONT_LARGE);
    y += 2 * ROW_H;
    draw_kv(y, s_fa_is_dir ? "Folder" : "File", strrchr(s_fa_path, '/') + 1);
    y += 2 * ROW_H;
    if (s_fa_is_dir) {
        draw_wrapped(y, "Everything in it is deleted too. This can't be undone.", C_FG);
    } else {
        draw_wrapped(y, "This can't be undone.", C_FG);
    }
    draw_footer(NULL, C_FG, "Enter: delete    Esc: cancel");
}

static void do_delete(void)
{
    char err[96], name[64];
    strlcpy(name, strrchr(s_fa_path, '/') + 1, sizeof(name));
    lcd_fill_rect(0, FOOTER_Y + 1, LCD_W, LCD_H - FOOTER_Y - 1, C_BG);
    lcd_text(MARGIN, FOOTER_Y + 19, "Deleting...", C_FG, FONT_SMALL);
    lcd_flush();
    if (fileops_delete(s_fa_path, err, sizeof(err))) {
        note(C_OK, "Deleted %s", name);
        if (strcasecmp(s_clip, s_fa_path) == 0) {
            s_clip[0] = '\0';
        }
    } else {
        note(C_ERR, "%s", err);
    }
    rescan_dir();
    s_screen = SCREEN_BROWSE;
}

#define COPY_NAME_Y (LIST_Y + 4 + 5 * ROW_H)
static char s_copy_shown[64];

static void copy_progress(const char *name, uint64_t done, uint64_t total)
{
#if PICOMULTILOADER_WIFI
    if (web_running()) {
        webserver_poll(); // keep the browser's connections alive during a long copy
    }
#endif
    if (strcmp(name, s_copy_shown) != 0) {
        strlcpy(s_copy_shown, name, sizeof(s_copy_shown));
        char line[COLS + 1];
        fit(line, name, COLS);
        lcd_fill_rect(0, COPY_NAME_Y, LCD_W, ROW_H, C_BG);
        lcd_text(MARGIN, COPY_NAME_Y, line, C_FG, FONT_LARGE);
        lcd_flush_rows(COPY_NAME_Y, ROW_H);
    }
    draw_progress((size_t)(done / 1024), (size_t)(total / 1024 ? total / 1024 : 1));
}

// "name (2).ext", "name (3).ext"... for a copy whose name is taken in the folder shown.
static bool free_name(char *out, size_t len, const char *name, bool is_dir)
{
    snprintf(out, len, "%s/%s", s_cwd, name);
    const char *dot = is_dir ? NULL : strrchr(name, '.');
    int base = dot && dot != name ? (int)(dot - name) : (int)strlen(name);
    for (int n = 2; fileops_exists(out); n++) {
        if (n > 99) {
            return false;
        }
        snprintf(out, len, "%s/%.*s (%d)%s", s_cwd, base, name, n, name + base);
    }
    return true;
}

static void paste(void)
{
    if (!s_clip[0]) {
        note(C_DIM, "%sNothing to paste: copy (C) or cut (X) a file first.", "");
        return;
    }
    const char *name = strrchr(s_clip, '/') + 1;
    if (!fileops_exists(s_clip)) {
        note(C_ERR, "%s is gone; nothing to paste.", name);
        s_clip[0] = '\0';
        return;
    }
    bool folder = is_dir(s_clip);
    size_t src_len = strlen(s_clip);
    if (folder && strncasecmp(s_cwd, s_clip, src_len) == 0 && (s_cwd[src_len] == '\0' || s_cwd[src_len] == '/')) {
        note(C_ERR, "Can't put %s inside itself.", name);
        return;
    }
    bool same_folder = (size_t)(name - 1 - s_clip) == strlen(s_cwd) && strncasecmp(s_clip, s_cwd, strlen(s_cwd)) == 0;
    static char dst[PATH_MAX_LEN + 80], shown[PATH_MAX_LEN + 96]; // static: the main stack is small
    char err[96];
    if (s_clip_cut) {
        if (same_folder) {
            note(C_DIM, "%s is already in this folder.", name);
            return;
        }
        snprintf(dst, sizeof(dst), "%s/%s", s_cwd, name);
        if (fileops_exists(dst)) {
            note(C_ERR, "There is already a %s here.", name);
            return;
        }
        if (!fileops_move(s_clip, dst, err, sizeof(err))) {
            note(C_ERR, "%s", err);
            return;
        }
        note(C_OK, "Moved %s here", name);
        s_clip[0] = '\0';
    } else {
        if (!free_name(dst, sizeof(dst), name, folder)) {
            note(C_ERR, "Too many copies of %s here.", name);
            return;
        }
        draw_header();
        lcd_text(MARGIN, LIST_Y + 4, folder ? "Copying folder..." : "Copying...", C_ACCENT, FONT_LARGE);
        sd_name(shown, sizeof(shown), s_clip);
        draw_kv(LIST_Y + 4 + 2 * ROW_H, "From", shown);
        sd_name(shown, sizeof(shown), dst);
        draw_kv(LIST_Y + 4 + 3 * ROW_H, "To", shown);
        draw_footer(NULL, C_FG, "Please wait");
        lcd_flush();
        s_copy_shown[0] = '\0';
        draw_progress(0, 1);
        if (!fileops_copy(s_clip, dst, copy_progress, err, sizeof(err))) {
            note(C_ERR, "%s", err);
            rescan_dir();
            return;
        }
        note(C_OK, "Copied to %s", strrchr(dst, '/') + 1);
    }
    scan_dir();
    select_name(strrchr(dst, '/') + 1);
}

static void enter_files(void)
{
    entry_t *e = selected_entry();
    s_fa_count = 0;
    if (e) {
        s_fa_items[s_fa_count++] = FA_COPY;
        s_fa_items[s_fa_count++] = FA_CUT;
    }
    if (s_clip[0]) {
        s_fa_items[s_fa_count++] = FA_PASTE;
    }
    if (e) {
        s_fa_items[s_fa_count++] = FA_DELETE;
    }
    if (s_clip[0]) {
        s_fa_items[s_fa_count++] = FA_FORGET;
    }
    if (!s_fa_count) {
        note(C_DIM, "%sSelect a file or folder first.", "");
        return;
    }
    s_fa_sel = 0;
    s_screen = SCREEN_FILES;
}

static void draw_files(void)
{
    draw_header();
    int y = LIST_Y + 4;
    entry_t *e = item_count() ? item_entry(s_sel) : NULL;
    char buf[PATH_MAX_LEN + 80];
    if (e) {
        draw_kv(y, e->is_dir ? "Folder" : "File", e->name);
    } else {
        lcd_text(MARGIN, y, "This folder", C_DIM, FONT_LARGE);
    }
    y += 2 * ROW_H;
    for (int i = 0; i < s_fa_count; i++, y += WF_ROW_H) {
        char label[COLS + 1];
        switch (s_fa_items[i]) {
        case FA_COPY:
            strlcpy(buf, "Copy  (C)", sizeof(buf));
            break;
        case FA_CUT:
            strlcpy(buf, "Cut, to move it  (X)", sizeof(buf));
            break;
        case FA_PASTE:
            snprintf(buf, sizeof(buf), "Paste %s here  (V)", strrchr(s_clip, '/') + 1);
            break;
        case FA_DELETE:
            strlcpy(buf, "Delete  (Del)", sizeof(buf));
            break;
        default:
            snprintf(buf, sizeof(buf), "Forget the %s item", s_clip_cut ? "cut" : "copied");
            break;
        }
        fit(label, buf, COLS);
        draw_option(y, label, i == s_fa_sel);
    }
    if (s_clip[0]) {
        y += ROW_H;
        char where[PATH_MAX_LEN + 72];
        sd_name(where, sizeof(where), s_clip);
        snprintf(buf, sizeof(buf), "%s: %s", s_clip_cut ? "Cut" : "Copied", where);
        draw_wrapped(y, buf, C_DIM);
    }
    draw_footer(NULL, C_FG, "Up/Down move  Enter select  Esc back");
}

static bool files_key(int key)
{
    switch (key) {
    case KEY_UP:
        s_fa_sel = s_fa_sel > 0 ? s_fa_sel - 1 : s_fa_count - 1;
        return true;
    case KEY_DOWN:
    case KEY_TAB:
        s_fa_sel = s_fa_sel + 1 < s_fa_count ? s_fa_sel + 1 : 0;
        return true;
    case KEY_ESC:
    case KEY_BACKSPACE:
    case KEY_LEFT:
    case KEY_F2:
        s_screen = SCREEN_BROWSE;
        return true;
    case KEY_ENTER:
    case KEY_RIGHT:
        break;
    default:
        return false;
    }
    s_screen = SCREEN_BROWSE;
    switch (s_fa_items[s_fa_sel]) {
    case FA_COPY:
        mark(false);
        break;
    case FA_CUT:
        mark(true);
        break;
    case FA_PASTE:
        paste();
        break;
    case FA_DELETE:
        ask_delete();
        break;
    default:
        s_clip[0] = '\0';
        break;
    }
    return true;
}

#if PICOMULTILOADER_WIFI
// Runs on every screen: the server keeps going in the background.
static void web_tick(void)
{
    if (!web_running()) {
        if (s_icon_shown != C_BG && s_screen != SCREEN_USB) {
            ui_redraw(); // drop the icon
        }
        return;
    }
    char path[sizeof(s_sel_path)];
    if (webserver_take_flash_request(path, sizeof(path))) {
        // let the reply reach the browser
        for (uint64_t until = time_us_64() + 300000; time_us_64() < until;) {
            webserver_poll();
        }
        stop_web();
        strlcpy(s_sel_path, path, sizeof(s_sel_path));
        strlcpy(s_sel_name, strrchr(path, '/') + 1, sizeof(s_sel_name));
        if (inspect_file()) {
            flash_and_run(); // reboots on success, else shows the error screen
        } else {
            ui_redraw();
        }
        return;
    }
    if (s_screen == SCREEN_WEB) {
        web_status_t st;
        // redraw on changes, at most 4 times a second (uploads update the progress a lot)
        if (webserver_status(&st) != s_web_rev_shown && time_us_64() - s_web_drawn_us > 250000) {
            ui_redraw();
        }
        return;
    }
    uint32_t changes = webserver_changes();
    if (s_screen == SCREEN_BROWSE && changes != s_web_changes_seen) {
        s_web_changes_seen = changes;
        rescan_dir();
        ui_redraw();
    } else if (web_icon_color() != s_icon_shown) {
        ui_redraw();
    }
}
#endif

void ui_tick(void)
{
#if PICOMULTILOADER_WIFI
    web_tick();
#endif
    if (s_screen != SCREEN_USB) {
        return;
    }
    usbdrive_state_t st = usbdrive_state();
    if (st == USBDRIVE_EJECTED) {
        leave_usb();
        ui_redraw();
    } else if (st != s_usb_shown) {
        ui_redraw();
    }
}

void ui_redraw(void)
{
    switch (s_screen) {
    case SCREEN_BROWSE:
        draw_browse();
        break;
    case SCREEN_CONFIRM:
        draw_confirm();
        break;
    case SCREEN_ERROR:
        draw_error();
        break;
    case SCREEN_USB:
        draw_usb();
        break;
    case SCREEN_WIFI:
        draw_wifi();
        break;
    case SCREEN_HELP:
        draw_help();
        break;
    case SCREEN_PICK:
        draw_pick();
        break;
    case SCREEN_FILES:
        draw_files();
        break;
    case SCREEN_DELETE:
        draw_delete();
        break;
#if PICOMULTILOADER_WIFI
    case SCREEN_WEB:
        draw_web();
        break;
    case SCREEN_WIFI_SCAN:
        draw_wifi_scan();
        break;
#else
    default:
        break;
#endif
    }
    lcd_flush();
}

// ---- flashing ---------------------------------------------------------------------------------
#define BAR_X MARGIN
#define BAR_Y 170
#define BAR_W (LCD_W - 2 * MARGIN)
#define BAR_H 16

static void draw_progress(size_t done, size_t total)
{
    static int last = -1;
    int pct = total ? (int)((uint64_t)done * 100 / total) : 0;
    if (pct == last || (pct % 2 && done != total)) {
        return;
    }
    last = done == total ? -1 : pct;

    lcd_fill_rect(BAR_X, BAR_Y, BAR_W, BAR_H, C_FG);
    lcd_fill_rect(BAR_X + 1, BAR_Y + 1, BAR_W - 2, BAR_H - 2, C_BG);
    lcd_fill_rect(BAR_X + 2, BAR_Y + 2, (BAR_W - 4) * pct / 100, BAR_H - 4, C_ACCENT);
    char txt[16];
    snprintf(txt, sizeof(txt), "%d%%", pct);
    lcd_fill_rect(0, BAR_Y + BAR_H + 6, LCD_W, 14, C_BG);
    lcd_text((LCD_W - 7 * (int)strlen(txt)) / 2, BAR_Y + BAR_H + 6, txt, C_FG, FONT_LARGE);
    lcd_flush_rows(BAR_Y, BAR_H + 6 + 14);
}

static void flash_and_run(void)
{
#if PICOMULTILOADER_WIFI
    if (web_running()) {
        webserver_stop(); // nothing should touch the card or the radio while flashing
    }
#endif
    char err[96];
    draw_header();
    lcd_text(MARGIN, LIST_Y + 4, "Flashing...", C_ACCENT, FONT_LARGE);
    draw_kv(LIST_Y + 4 + 2 * ROW_H, "File", s_sel_name);
    char buf[80];
    snprintf(buf, sizeof(buf), "%s %s", s_info.name[0] ? s_info.name : "(unnamed)", s_info.version);
    draw_kv(LIST_Y + 4 + 3 * ROW_H, "App", buf);
    draw_footer(NULL, C_FG, "Do not switch off");
    lcd_flush();
    draw_progress(0, 1);

    if (!uf2_flash(s_sel_path, &s_info, draw_progress, err, sizeof(err))) {
        snprintf(s_error, sizeof(s_error), "Flashing failed: %s. The previous app may be damaged; "
                 "flash another one.", err);
        s_screen = SCREEN_ERROR;
        ui_redraw();
        return;
    }
    save_setting("last_file", s_sel_name);

    lcd_text(MARGIN, BAR_Y + BAR_H + 30, "Done. Starting app...", C_OK, FONT_LARGE);
    lcd_flush();
    sleep_ms(400);
    uf2_boot_installed();
}

// ---- input ------------------------------------------------------------------------------------
// Check s_sel_path; go to the confirm screen if it can be flashed, else to the error screen.
static bool inspect_file(void)
{
    char err[96];
    if (!uf2_inspect(s_sel_path, &s_info, err, sizeof(err))) {
        snprintf(s_error, sizeof(s_error), "%s", err);
        s_screen = SCREEN_ERROR;
        return false;
    }
    s_screen = SCREEN_CONFIRM;
    return true;
}

static void open_selected(void)
{
    if (!s_sd_ok) {
        sdcard_unmount();
        s_sd_ok = sdcard_mount();
        config_reload();
        strlcpy(s_cwd, SDCARD_MOUNT_POINT, sizeof(s_cwd));
        scan_dir();
        return;
    }
    if (item_count() == 0) {
        return;
    }
    entry_t *e = item_entry(s_sel);
    if (!e) {
        change_dir(NULL);
        return;
    }
    if (e->is_dir) {
        change_dir(e->name);
        return;
    }

    snprintf(s_sel_path, sizeof(s_sel_path), "%s/%s", s_cwd, e->name);
    strlcpy(s_sel_name, e->name, sizeof(s_sel_name));
    inspect_file();
}

void ui_key(int key)
{
    switch (s_screen) {
    case SCREEN_BROWSE: {
        int n = item_count();
        bool had_note = s_note[0];
        s_note[0] = '\0';
        switch (key) {
        case KEY_UP:
            s_sel = s_sel > 0 ? s_sel - 1 : (n > 0 ? n - 1 : 0);
            break;
        case KEY_DOWN:
            s_sel = s_sel + 1 < n ? s_sel + 1 : 0;
            break;
        case KEY_PAGE_UP:
            s_sel = s_sel > LIST_ROWS ? s_sel - LIST_ROWS : 0;
            break;
        case KEY_PAGE_DOWN:
            s_sel = s_sel + LIST_ROWS < n ? s_sel + LIST_ROWS : (n > 0 ? n - 1 : 0);
            break;
        case KEY_HOME:
            s_sel = 0;
            break;
        case KEY_END:
            s_sel = n > 0 ? n - 1 : 0;
            break;
        case KEY_ENTER:
        case KEY_RIGHT:
            open_selected();
            break;
        case KEY_BACKSPACE:
        case KEY_LEFT:
            change_dir(NULL);
            break;
        case KEY_F1:
            enter_wifi();
            break;
#if PICOMULTILOADER_WIFI
        case KEY_F4:
            if (web_running()) {
                s_screen = SCREEN_WEB; // already on in the background
            } else {
                enter_web();
            }
            break;
#endif
        case KEY_F5:
            enter_usb();
            break;
        case KEY_F2:
            enter_files();
            break;
        case KEY_DEL:
            ask_delete();
            break;
        case 'c':
        case 'C':
            mark(false);
            break;
        case 'x':
        case 'X':
            mark(true);
            break;
        case 'v':
        case 'V':
            paste();
            break;
        case KEY_ESC: // forget the copied item; otherwise nothing: the app only starts after a flash or a restart
            if (!s_clip[0] && !had_note) {
                return;
            }
            s_clip[0] = '\0';
            break;
        default:
            if (!had_note) {
                return;
            }
            break;
        }
        break;
    }
    case SCREEN_CONFIRM:
        if (key == KEY_ENTER) {
            flash_and_run();
            return;
        }
        if (key == KEY_ESC || key == KEY_BACKSPACE || key == KEY_LEFT) {
            s_screen = SCREEN_BROWSE;
            break;
        }
        return;
    case SCREEN_USB:
        if (key == KEY_ESC) {
            leave_usb();
            break;
        }
        return;
    case SCREEN_WIFI:
        if (!wifi_key(key)) {
            return;
        }
        break;
    case SCREEN_HELP:
        if (!help_key(key)) {
            return;
        }
        break;
    case SCREEN_PICK:
        if (!pick_key(key)) {
            return;
        }
        break;
    case SCREEN_FILES:
        if (!files_key(key)) {
            return;
        }
        break;
    case SCREEN_DELETE:
        if (key == KEY_ENTER) {
            do_delete();
            break;
        }
        if (key == KEY_ESC || key == KEY_BACKSPACE || key == KEY_LEFT) {
            s_screen = SCREEN_BROWSE;
            break;
        }
        return;
#if PICOMULTILOADER_WIFI
    case SCREEN_WIFI_SCAN:
        if (!wifi_scan_key(key)) {
            return;
        }
        break;
    case SCREEN_WEB: {
        web_status_t st;
        webserver_status(&st);
        if (key == KEY_F4 || (key == KEY_ESC && st.state == WEB_FAILED)) {
            lcd_fill_rect(0, FOOTER_Y + 1, LCD_W, LCD_H - FOOTER_Y - 1, C_BG);
            lcd_text(MARGIN, FOOTER_Y + 19, "Stopping...", C_FG, FONT_SMALL);
            lcd_flush();
            stop_web();
            break;
        }
        if (key == KEY_ESC || key == KEY_BACKSPACE || key == KEY_LEFT) {
            s_screen = SCREEN_BROWSE; // the server keeps running
            break;
        }
        return;
    }
#else
    case SCREEN_WEB:
    case SCREEN_WIFI_SCAN:
        s_screen = SCREEN_BROWSE;
        break;
#endif
    case SCREEN_ERROR:
        if (key == KEY_ESC || key == KEY_ENTER || key == KEY_BACKSPACE || key == KEY_LEFT) {
            s_screen = SCREEN_BROWSE;
            break;
        }
        return;
    }
    ui_redraw();
}

void ui_set_battery(int percent, bool charging)
{
    if (percent != s_battery || charging != s_charging) {
        s_battery = percent;
        s_charging = charging;
        ui_redraw();
    }
}

// The graphical menu's boot screen: the classic one just logs the checks.
void ui_boot(bool sd_ok)
{
    (void)sd_ok;
}

void ui_boot_check(const char *what, const char *result, bool ok)
{
    printf("boot: %s %s%s\n", what, result, ok ? "" : " (!)");
}

uint8_t ui_backlight(void)
{
    return 200;
}

void ui_init(bool sd_ok)
{
    lcd_set_palette(C_BG, RGB565(18, 20, 28));
    lcd_set_palette(C_FG, RGB565(235, 235, 235));
    lcd_set_palette(C_DIM, RGB565(140, 145, 160));
    lcd_set_palette(C_ACCENT, RGB565(120, 200, 255));
    lcd_set_palette(C_SEL_BG, RGB565(215, 215, 215));
    lcd_set_palette(C_SEL_FG, RGB565(10, 10, 10));
    lcd_set_palette(C_ERR, RGB565(255, 100, 100));
    lcd_set_palette(C_OK, RGB565(110, 220, 110));
    lcd_set_palette(C_WARN, RGB565(255, 190, 80));
    lcd_set_palette(C_FIELD, RGB565(40, 44, 58));
    lcd_set_palette(C_SIG_OFF, RGB565(70, 74, 90));

    s_sd_ok = sd_ok;
    s_screen = SCREEN_BROWSE;
    strlcpy(s_cwd, SDCARD_MOUNT_POINT, sizeof(s_cwd));

    // Open the start folder from Setup, else the last directory, else the root
    char last[PATH_MAX_LEN];
    if (!load_setting("start_dir", s_start_dir, sizeof(s_start_dir))) {
        s_start_dir[0] = '\0';
    }
    if (s_start_dir[0] && is_dir(s_start_dir)) {
        copy_dir(s_cwd, sizeof(s_cwd), s_start_dir);
    } else if (load_setting("last_dir", last, sizeof(last)) && last[0] == '/' && is_dir(last)) {
        copy_dir(s_cwd, sizeof(s_cwd), last);
    }
    printf("ui: opening %s\n", sd_path(s_cwd));
    scan_dir();

    // Preselect the file that was flashed last
    char last_file[64];
    if (load_setting("last_file", last_file, sizeof(last_file))) {
        for (int i = 0; i < item_count(); i++) {
            entry_t *e = item_entry(i);
            if (e && !e->is_dir && strcmp(e->name, last_file) == 0) {
                s_sel = i;
                break;
            }
        }
    }

#if PICOMULTILOADER_WIFI
    // Wi-Fi autostart: bring the web server up in the background (the top icon shows its state)
    char web_auto[4];
    s_web_auto = load_setting("web_auto", web_auto, sizeof(web_auto)) && web_auto[0] == '1';
    res_state_t res = uf2_res_check();
    if ((res == RES_BLANK || res == RES_OLD) && sd_ok) {
        res_ensure(); // the first start of a new loader: nothing is lost
    }
    if (s_web_auto && sd_ok && uf2_res_ready() && !webserver_autostart_ok()) {
        printf("ui: Wi-Fi autostart skipped: it did not finish last time\n");
    } else if (s_web_auto && sd_ok && uf2_res_ready()) {
        s_web_changes_seen = webserver_changes();
        if (!webserver_start()) {
            printf("ui: Wi-Fi autostart failed\n");
        }
    }
#endif
    ui_redraw();
}
