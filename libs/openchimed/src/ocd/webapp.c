#include "ocd/webapp.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "ocd/config.h"     /* the mode the page is told */
#include "mbedtls/sha256.h"
#include "ocd/widget.h"     /* where the widget is served */
#include "ocd/tts_data.h"   /* ocd_data_dir_find: the same beside-the-binary lookup */

/* The page and the loader, compiled in (tools/build/embed_res.sh, the Makefile's
 * WEBAPP_RES). */

/* Threads need the page cross-origin isolated (SharedArrayBuffer); the two
 * headers say so. The bundle is versioned by the daemon that serves it, so a
 * browser may keep it until the daemon changes. */
#define ISOLATION "Cross-Origin-Opener-Policy: same-origin\r\n" \
                  "Cross-Origin-Embedder-Policy: require-corp\r\n"
#define NO_CACHE  "Cache-Control: no-cache\r\n"

/* The page's mode (openchime.html): `normal` as compiled in, rewritten to
 * `development` when the daemon is, so the development inputs work on a page
 * from a development daemon and on no other. The page never takes its mode
 * from its own address. */
#define MODE_MARK     "/*OC_MODE*/'normal'"
#define MODE_MARK_DEV "/*OC_MODE*/'development'"

static char  *g_html;
static size_t g_html_len;
static char  *g_wasm;
static size_t g_wasm_len;
static char  *g_wasm_gz;       /* openchime.wasm.gz, when it matches the wasm */
static size_t g_wasm_gz_len;
static char  *g_js;            /* the harness client's own loader (js_beside) */
static size_t g_js_len;
/* Each route's ETags (its body's, its gzip copy's) and the wasm's headers. */
static char   g_etag[3][24], g_etag_gz[3][28];
static char   g_wasm_extra[256];
static ocd_http_route g_routes[4];
static size_t g_n_routes;
static int g_loaded;

static char *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    struct stat st;
    if (fstat(fileno(f), &st) != 0 || st.st_size <= 0 || st.st_size > 64 * 1024 * 1024) { fclose(f); return NULL; }
    char *d = malloc((size_t)st.st_size);
    if (!d) { fclose(f); return NULL; }
    size_t got = fread(d, 1, (size_t)st.st_size, f);
    fclose(f);
    if (got != (size_t)st.st_size) { free(d); return NULL; }
    *len = got;
    return d;
}

/* CRC-32 (the gzip trailer's, ISO 3309), for ocd_webapp_gzip_matches. */
static uint32_t crc32_of(const unsigned char *p, size_t n) {
    static uint32_t table[256];
    static int ready;
    if (!ready) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        ready = 1;
    }
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

int ocd_webapp_gzip_matches(const void *gz, size_t gz_len, const void *body, size_t body_len) {
    const unsigned char *g = gz;
    if (!g || gz_len < 18 || g[0] != 0x1F || g[1] != 0x8B || g[2] != 8) return 0;
    const unsigned char *t = g + gz_len - 8;   /* CRC-32, then the length mod 2^32, little-endian */
    uint32_t crc  = (uint32_t)t[0] | (uint32_t)t[1] << 8 | (uint32_t)t[2] << 16 | (uint32_t)t[3] << 24;
    uint32_t size = (uint32_t)t[4] | (uint32_t)t[5] << 8 | (uint32_t)t[6] << 16 | (uint32_t)t[7] << 24;
    return size == (uint32_t)body_len && crc == crc32_of(body, body_len);
}

/* `"<16 hex of the SHA-256>"`, with `-gz` inside the quotes for the gzip copy:
 * an ETag names one representation. */
static void etags(const void *body, size_t len, char *etag, size_t ecap, char *etag_gz, size_t gcap) {
    unsigned char h[32];
    char hex[17];
    mbedtls_sha256(body, len, h, 0);
    for (int i = 0; i < 8; i++) snprintf(hex + 2 * i, 3, "%02x", h[i]);
    snprintf(etag, ecap, "\"%s\"", hex);
    snprintf(etag_gz, gcap, "\"%s-gz\"", hex);
}

static void static_route(ocd_http_route *r, const char *path, const char *ctype, const void *body, size_t len, const char *extra) {
    memset(r, 0, sizeof *r);
    r->method = "GET"; r->path = path; r->prefix = 0; r->kind = OCD_HTTP_STATIC;
    r->max_body = 0; r->ctype = ctype; r->body = body; r->body_len = len;
    r->extra = extra;
}

static void route(const char *path, const char *ctype, const void *body, size_t len,
                  const void *gz, size_t gz_len) {
    int i = (int)g_n_routes;
    ocd_http_route *r = &g_routes[g_n_routes++];
    static_route(r, path, ctype, body, len, ISOLATION NO_CACHE);
    etags(body, len, g_etag[i], sizeof g_etag[i], g_etag_gz[i], sizeof g_etag_gz[i]);
    r->etag = g_etag[i];
    if (gz && gz_len) { r->gz_body = gz; r->gz_len = gz_len; r->etag_gz = g_etag_gz[i]; }
}

/* A loader is of the module it was linked with. The one compiled in is of the
 * module that ships; where the run names another module's folder
 * (OPENCHIME_DEV_HARNESS_WEB), the loader beside it, when there is one, goes
 * with it. */
static int js_beside(const char *dir) {
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    const char *web = ocd_config_get()->harness.web;
    char path[1200];
    if (!web || !web[0]) return 0;
    snprintf(path, sizeof path, "%s/openchime.js", dir);
    g_js = read_file(path, &g_js_len);
#else
    (void)dir;
#endif
    return g_js != NULL;
}

int ocd_webapp_built(void) { return ocd_webapp_js_len > 0; }

int ocd_webapp_load(const char *exe_dir, char *err, size_t errcap) {
    char dir[1024], path[1200];
    if (!ocd_webapp_built()) {
        if (err && errcap) snprintf(err, errcap, "the web client was not built into this daemon (make build-web, then make build-daemon)");
        return 0;
    }
    if (!ocd_data_dir_find(OCD_WEBAPP_SYSTEM_DIR, exe_dir, "web", dir, sizeof dir, err, errcap))
        return 0;
    snprintf(path, sizeof path, "%s/openchime.wasm", dir);
    g_wasm = read_file(path, &g_wasm_len);
    if (!g_wasm) {
        if (err && errcap) snprintf(err, errcap, "%s: cannot read", path);
        return 0;
    }
    /* The gzip copy the build wrote beside it, if it is of this wasm. One
     * left from another build would send a browser the wrong client, so it
     * is passed over, and the wasm goes uncompressed. */
    snprintf(path, sizeof path, "%s/openchime.wasm.gz", dir);
    g_wasm_gz = read_file(path, &g_wasm_gz_len);
    if (g_wasm_gz && !ocd_webapp_gzip_matches(g_wasm_gz, g_wasm_gz_len, g_wasm, g_wasm_len)) {
        fprintf(stderr, "web client: %s is not of openchime.wasm beside it; sending the wasm uncompressed\n", path);
        free(g_wasm_gz); g_wasm_gz = NULL; g_wasm_gz_len = 0;
    }
    const void *html = ocd_webapp_html;
    size_t html_len = ocd_webapp_html_len;
    if (ocd_config_get()->mode == OCD_MODE_DEVELOPMENT) {
        const char *page = (const char *)ocd_webapp_html;
        const char *at = strstr(page, MODE_MARK);
        size_t ml = sizeof MODE_MARK - 1, dl = sizeof MODE_MARK_DEV - 1;
        if (!at || !(g_html = malloc(ocd_webapp_html_len - ml + dl))) {
            if (err && errcap) snprintf(err, errcap, "the page cannot be told development mode");
            free(g_wasm); g_wasm = NULL;
            free(g_wasm_gz); g_wasm_gz = NULL; g_wasm_gz_len = 0;
            return 0;
        }
        size_t pre = (size_t)(at - page);
        memcpy(g_html, page, pre);
        memcpy(g_html + pre, MODE_MARK_DEV, dl);
        memcpy(g_html + pre + dl, at + ml, ocd_webapp_html_len - pre - ml);
        g_html_len = ocd_webapp_html_len - ml + dl;
        html = g_html; html_len = g_html_len;
    }
    g_n_routes = 0;
    route(OCD_WEBAPP_PATH,                  "text/html; charset=utf-8",       html,         html_len, NULL, 0);
    if (js_beside(dir))
        route(OCD_WEBAPP_PATH "openchime.js", "text/javascript; charset=utf-8", g_js, g_js_len, NULL, 0);
    else
        route(OCD_WEBAPP_PATH "openchime.js", "text/javascript; charset=utf-8", ocd_webapp_js, ocd_webapp_js_len,
              ocd_webapp_js_gz, ocd_webapp_js_gz_len);
    route(OCD_WEBAPP_PATH "openchime.wasm", "application/wasm",               g_wasm,       g_wasm_len,
          g_wasm_gz, g_wasm_gz_len);
    /* The wasm's size as it will be once decoded, for the page's progress: with
     * Content-Encoding, Content-Length is the compressed size. */
    snprintf(g_wasm_extra, sizeof g_wasm_extra, ISOLATION NO_CACHE "X-OC-Size: %zu\r\n", g_wasm_len);
    g_routes[g_n_routes - 1].extra = g_wasm_extra;
    /* The front door: a browser at the workspace's address gets the client. */
    ocd_http_route *r = &g_routes[g_n_routes++];
    memset(r, 0, sizeof *r);
    r->method = "GET"; r->path = "/"; r->prefix = 0; r->kind = OCD_HTTP_REDIRECT;
    r->max_body = 0; r->ctype = NULL; r->body = OCD_WEBAPP_PATH; r->body_len = 0; r->extra = NULL;
    g_loaded = 1;
    return 1;
}

int ocd_webapp_loaded(void) { return g_loaded; }

const ocd_http_route *ocd_webapp_routes(size_t *n) {
    *n = g_loaded ? g_n_routes : 0;
    return g_routes;
}

/* The widget's files are public, and loaded by pages of other sites: a module
 * and a style sheet only with leave to (CORS), a page cross-origin isolated
 * only what says it may be embedded (CORP). */
#define EMBEDDED "Access-Control-Allow-Origin: *\r\nCross-Origin-Resource-Policy: cross-origin\r\nX-Content-Type-Options: nosniff\r\n"
#define FOR_GOOD "Cache-Control: public, max-age=31536000, immutable\r\n"

const ocd_http_route *ocd_webapp_widget_routes(size_t *n) {
    static ocd_http_route routes[OCD_WEBAPP_WIDGET_ROUTES];
    static char etag[2][24], etag_gz[2][28], js[64], css[64];
    char h[24], hz[28];
    etags(ocd_widget_panel_js, ocd_widget_panel_js_len, h, sizeof h, hz, sizeof hz);
    snprintf(js, sizeof js, OCD_WIDGET_PREFIX "panel.%.16s.js", h + 1);
    etags(ocd_widget_panel_css, ocd_widget_panel_css_len, h, sizeof h, hz, sizeof hz);
    snprintf(css, sizeof css, OCD_WIDGET_PREFIX "panel.%.16s.css", h + 1);
    static_route(&routes[0], OCD_WIDGET_PREFIX "widget.js", "text/javascript; charset=utf-8",
                 ocd_widget_js, ocd_widget_js_len, EMBEDDED NO_CACHE);
    routes[0].gz_body = (const char *)ocd_widget_js_gz; routes[0].gz_len = ocd_widget_js_gz_len;
    static_route(&routes[1], OCD_WIDGET_PREFIX "licenses.txt", "text/plain; charset=utf-8",
                 ocd_widget_licenses, ocd_widget_licenses_len, EMBEDDED NO_CACHE);
    for (int i = 0; i < 2; i++) {
        etags(routes[i].body, routes[i].body_len, etag[i], sizeof etag[i], etag_gz[i], sizeof etag_gz[i]);
        routes[i].etag = etag[i];
        routes[i].etag_gz = etag_gz[i];
    }
    /* Named by what they hold, so a browser need never ask for them again. */
    static_route(&routes[2], js, "text/javascript; charset=utf-8", ocd_widget_panel_js, ocd_widget_panel_js_len, EMBEDDED FOR_GOOD);
    routes[2].gz_body = (const char *)ocd_widget_panel_js_gz; routes[2].gz_len = ocd_widget_panel_js_gz_len;
    static_route(&routes[3], css, "text/css; charset=utf-8", ocd_widget_panel_css, ocd_widget_panel_css_len, EMBEDDED FOR_GOOD);
    routes[3].gz_body = (const char *)ocd_widget_panel_css_gz; routes[3].gz_len = ocd_widget_panel_css_gz_len;
    *n = OCD_WEBAPP_WIDGET_ROUTES;
    return routes;
}

int ocd_webapp_is_redirect(const char *uri, size_t n, const char *host) {
    if (!g_loaded || !uri || !host || !host[0]) return 0;
    /* The app is served on the TLS port only: its origin is https. */
    static const char SCHEME[] = "https://";
    size_t sl = sizeof SCHEME - 1, hl = strlen(host), pl = strlen(OCD_WEBAPP_PATH);
    return n == sl + hl + pl && memcmp(uri, SCHEME, sl) == 0 && memcmp(uri + sl, host, hl) == 0 &&
           memcmp(uri + sl + hl, OCD_WEBAPP_PATH, pl) == 0;
}
