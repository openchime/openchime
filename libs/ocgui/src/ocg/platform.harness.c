/* The harness's desktop (platform.h): what the driven client asks of the
 * desktop, recorded, and what the driver set, answered. The harness and test
 * builds only. */
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
#include "ocg/platform.h"
#include "ocs/clock.h"
#include "ocv/audio_dev.h"
#include "ocv/media.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int    g_on;
static char  *g_log;          /* the events, comma-separated objects */
static size_t g_len, g_cap;

static const char *const KEYS[] = {
    "pick_files", "pick_save", "clipboard_text", "clipboard_files", "clipboard_html", "clipboard_image",
    "idle_ms", "reduce_motion", "high_contrast", "prefers_light", "autostart", "browser",
    "audio_inputs", "audio_outputs", "share_rect", "capture_exclude",
};
enum { NKEYS = sizeof KEYS / sizeof KEYS[0] };
static char *g_answer[NKEYS];

void ocg_plat_harness_on(int on) { g_on = on ? 1 : 0; }
int  ocg_plat_harness_active(void) { return g_on; }

void ocg_plat_harness_record(const char *json) {
    if (!json) return;
    size_t n = strlen(json), need = g_len + n + 2;
    if (need > g_cap) {
        size_t cap = g_cap ? g_cap : 4096;
        while (cap < need) cap *= 2;
        char *p = realloc(g_log, cap);
        if (!p) return;
        g_log = p; g_cap = cap;
    }
    if (g_len) g_log[g_len++] = ',';
    memcpy(g_log + g_len, json, n);
    g_len += n;
    g_log[g_len] = '\0';
}

void ocg_plat_harness_event(const char *what, const char *fmt, ...) {
    char w[64], body[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof body, fmt ? fmt : "", ap);
    va_end(ap);
    char ev[4200];
    snprintf(ev, sizeof ev, "{\"what\":\"%s\"%s%s}", ocg_plat_harness_esc(what, w, sizeof w), body[0] ? "," : "", body);
    ocg_plat_harness_record(ev);
}

const char *ocg_plat_harness_esc(const char *s, char *out, size_t cap) {
    size_t o = 0;
    if (!out || !cap) return "";
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p && o + 7 < cap; p++) {
        if (*p == '"' || *p == '\\') { out[o++] = '\\'; out[o++] = (char)*p; }
        else if (*p == '\n') { out[o++] = '\\'; out[o++] = 'n'; }
        else if (*p < 0x20) o += (size_t)snprintf(out + o, cap - o, "\\u%04x", *p);
        else out[o++] = (char)*p;
    }
    out[o] = '\0';
    return out;
}

int ocg_plat_harness_events(char *out, size_t cap) {
    if (!out || cap < g_len + 3) return -1;
    out[0] = '[';
    if (g_len) memcpy(out + 1, g_log, g_len);
    out[g_len + 1] = ']';
    out[g_len + 2] = '\0';
    return (int)(g_len + 2);
}

void ocg_plat_harness_clear(void) { g_len = 0; if (g_log) g_log[0] = '\0'; }

int ocg_plat_harness_set(const char *key, const char *value) {
    for (int i = 0; key && i < NKEYS; i++)
        if (!strcmp(KEYS[i], key)) {
            char *v = value ? strdup(value) : NULL;
            if (value && !v) return 0;
            free(g_answer[i]);
            g_answer[i] = v;
            return 1;
        }
    return 0;
}

/* The audio devices, as the platform has them -- or, under the harness, as
 * `audio_inputs` / `audio_outputs` say ("id=Name;id=Name", empty for none), so
 * a flow can take a device away and bring it back. */
int ocg_plat_audio_list(int capture, ocv_audio_device *out, int cap) {
    const char *a = g_on ? ocg_plat_harness_answer(capture ? "audio_inputs" : "audio_outputs") : NULL;
    if (!a) return ocv_audio_list(capture, out, cap);
    int n = 0;
    for (const char *p = a; *p && n < cap; ) {
        const char *semi = strchr(p, ';'), *end = semi ? semi : p + strlen(p);
        const char *eq = memchr(p, '=', (size_t)(end - p));
        if (eq) {
            memset(&out[n], 0, sizeof out[n]);
            snprintf(out[n].id, sizeof out[n].id, "%.*s", (int)(eq - p), p);
            snprintf(out[n].name, sizeof out[n].name, "%.*s", (int)(end - eq - 1), eq + 1);
            out[n].is_default = n == 0;
            n++;
        }
        p = semi ? semi + 1 : end;
    }
    return n;
}

const char *ocg_plat_harness_answer(const char *key) {
    for (int i = 0; key && i < NKEYS; i++)
        if (!strcmp(KEYS[i], key)) return g_answer[i];
    return NULL;
}
/* ---- the stand-ins ------------------------------------------------------------ */

void ocg_plat_harness_flash(void) { ocg_plat_harness_event("flash", ""); }

int ocg_plat_harness_badge(int count, uint32_t rgb) {
    ocg_plat_harness_event("badge", "\"count\":%d,\"rgb\":%u", count, (unsigned)rgb);
    return 1;
}

int ocg_plat_harness_capture_exclude(void) {
    const char *a = ocg_plat_harness_answer("capture_exclude");
    return a && a[0] == '1';
}

int ocg_plat_harness_share_rect(int *x, int *y, int *w, int *h) {
    const char *a = ocg_plat_harness_answer("share_rect");
    return a && sscanf(a, "%d,%d,%d,%d", x, y, w, h) == 4;
}

void ocg_plat_harness_progress(uint64_t done, uint64_t total) {
    ocg_plat_harness_event("progress", "\"done\":%llu,\"total\":%llu", (unsigned long long)done, (unsigned long long)total);
}

/* The browser is the driver, which reads the link here. */
static unsigned g_browser_opens;
unsigned ocg_plat_harness_browser_opens(void) { return g_browser_opens; }

int ocg_plat_harness_browser(const char *url) {
    char e[2048];
    g_browser_opens++;
    ocg_plat_harness_event("browser", "\"url\":\"%s\"", ocg_plat_harness_esc(url, e, sizeof e));
    const char *a = ocg_plat_harness_answer("browser");
    return a && !strcmp(a, "fail") ? 0 : 1;     /* "fail": the desktop could not open it */
}

int ocg_plat_harness_tray(const char *tooltip) {
    char e[256];
    ocg_plat_harness_event("tray", "\"tooltip\":\"%s\"", ocg_plat_harness_esc(tooltip ? tooltip : "OpenChime", e, sizeof e));
    return 1;
}

void ocg_plat_harness_tray_done(void) { ocg_plat_harness_event("tray_done", ""); }

/* The files the driver chose, NUL between, as the dialog hands them back;
 * none, a cancel. */
int ocg_plat_harness_pick_files(const char *filter, int multi, char *out, size_t cap) {
    char e[512];
    ocg_plat_harness_event("pick_files", "\"filter\":\"%s\",\"multi\":%d",
                           ocg_plat_harness_esc(filter ? filter : "", e, sizeof e), multi ? 1 : 0);
    if (!out || cap < 2) return 0;
    out[0] = out[1] = 0;
    const char *a = ocg_plat_harness_answer("pick_files");
    int n = 0;
    size_t o = 0;
    while (a && *a) {
        size_t l = strcspn(a, "\n");
        if (o + l + 2 > cap) break;
        memcpy(out + o, a, l);
        out[o + l] = 0;
        o += l + 1;
        n++;
        if (!multi) break;
        a += l + (a[l] == '\n');
    }
    out[o] = 0;
    return n;
}

int ocg_plat_harness_pick_save(const char *suggested, char *out, size_t cap) {
    char e[512];
    ocg_plat_harness_event("pick_save", "\"suggested\":\"%s\"", ocg_plat_harness_esc(suggested ? suggested : "", e, sizeof e));
    const char *a = ocg_plat_harness_answer("pick_save");
    if (!out || !cap || !a || !*a) return 0;
    snprintf(out, cap, "%s", a);
    return 1;
}

void ocg_plat_harness_file_saved(const char *path) {
    char e[1024];
    ocg_plat_harness_event("file_saved", "\"path\":\"%s\"", ocg_plat_harness_esc(path, e, sizeof e));
}

int ocg_plat_harness_autostart_get(void) {
    const char *a = ocg_plat_harness_answer("autostart");
    return a && !strcmp(a, "1");
}

void ocg_plat_harness_autostart_set(int on) {
    ocg_plat_harness_event("autostart", "\"on\":%d", on ? 1 : 0);
    ocg_plat_harness_set("autostart", on ? "1" : "0");
}

void ocg_plat_harness_url_scheme(const char *scheme) {
    char e[128];
    ocg_plat_harness_event("url_scheme", "\"scheme\":\"%s\"", ocg_plat_harness_esc(scheme, e, sizeof e));
}

void ocg_plat_harness_sound(const char *name) {
    char e[128];
    ocg_plat_harness_event("sound", "\"name\":\"%s\"", ocg_plat_harness_esc(name, e, sizeof e));
}

uint32_t ocg_plat_harness_idle_ms(void) {
    const char *a = ocg_plat_harness_answer("idle_ms");
    return a ? (uint32_t)strtoul(a, NULL, 10) : 0;
}

int ocg_plat_harness_desktop(const char *key) {
    const char *a = ocg_plat_harness_answer(key);
    return a ? atoi(a) : -1;
}

void ocg_plat_harness_clipboard_set(const char *utf8) {
    char e[4096];
    ocg_plat_harness_event("clipboard_set", "\"text\":\"%s\"", ocg_plat_harness_esc(utf8 ? utf8 : "", e, sizeof e));
    ocg_plat_harness_set("clipboard_text", utf8 ? utf8 : "");
}

char *ocg_plat_harness_clipboard_files(void) {
    const char *a = ocg_plat_harness_answer("clipboard_files");
    if (!a || !*a) return NULL;
    size_t l = strlen(a);
    char *out = malloc(l + 2);
    if (!out) return NULL;
    for (size_t i = 0; i < l; i++) out[i] = a[i] == '\n' ? 0 : a[i];
    out[l] = out[l + 1] = 0;
    return out;
}

char *ocg_plat_harness_clipboard_html(void) {
    const char *a = ocg_plat_harness_answer("clipboard_html");
    return a && *a ? strdup(a) : NULL;
}

/* The picture in the file the driver named, its extension its type. */
uint8_t *ocg_plat_harness_clipboard_image(size_t *len, char ext[8]) {
    *len = 0; ext[0] = 0;
    const char *a = ocg_plat_harness_answer("clipboard_image");
    FILE *f = a && *a ? fopen(a, "rb") : NULL;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = n > 0 ? malloc((size_t)n) : NULL;
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
    fclose(f);
    if (!b) return NULL;
    const char *dot = strrchr(a, '.');
    snprintf(ext, 8, "%s", dot ? dot + 1 : "png");
    *len = (size_t)n;
    return b;
}

void ocg_plat_harness_clock_hold(uint64_t wall_ms) {
    ocs_clock_hold(ocs_clock_held() ? ocs_clock_mono_ms() : 1000000u, wall_ms);
    ocv_media_clock_hold_at_harness((int64_t)ocs_clock_mono_ms() * 1000);
}

void ocg_plat_harness_clock_advance(uint64_t ms) {
    /* A thread just started takes its times from before the step, and every one
     * has done what fell due by its end (ocv/media.h). */
    ocv_media_clock_settle_harness();
    ocs_clock_advance(ms);
    if (ms) ocv_media_clock_advance_us((int64_t)ms * 1000);
    ocv_media_clock_settle_harness();
}
#endif

#if !(defined(OC_HARNESS) || defined(OC_TEST_SEAMS))
#include "ocg/platform.h"
/* Outside the harness: the devices as the platform has them. */
int ocg_plat_audio_list(int capture, ocv_audio_device *out, int cap) { return ocv_audio_list(capture, out, cap); }
#endif
