/* A channel's RSS 2.0 and Atom 1.0 feeds (feed.h). */

#include "ocd/feed.h"

#include <stdio.h>
#include <string.h>

/* ---- text ------------------------------------------------------------------ */

static int is_ws(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

/* `cp` as UTF-8 into out[0..4); its length, 0 for one that is no character. */
static size_t utf8_put(uint32_t cp, char *out) {
    if (cp == 0 || (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) return 0;
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) { out[0] = (char)(0xC0 | (cp >> 6)); out[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12)); out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F)); return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18)); out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* The entity at in[0] ('&'), of at most `n` bytes: its text into out[0..4) and
 * its length in *olen; how many input bytes it took, 0 when it is none of the
 * five XML defines nor a numeric reference (it is then text as it stands). */
static size_t entity(const char *in, size_t n, char *out, size_t *olen) {
    size_t semi = 1;
    while (semi < n && semi < 12 && in[semi] != ';') semi++;
    if (semi >= n || in[semi] != ';') return 0;
    const char *e = in + 1;
    size_t el = semi - 1;
    static const struct { const char *name; char ch; } NAMED[] = {
        { "lt", '<' }, { "gt", '>' }, { "amp", '&' }, { "quot", '"' }, { "apos", '\'' },
    };
    for (size_t k = 0; k < sizeof NAMED / sizeof NAMED[0]; k++)
        if (strlen(NAMED[k].name) == el && !memcmp(e, NAMED[k].name, el)) { out[0] = NAMED[k].ch; *olen = 1; return semi + 1; }
    if (el >= 2 && e[0] == '#') {
        uint32_t cp = 0;
        int hex = e[1] == 'x' || e[1] == 'X';
        for (size_t k = hex ? 2 : 1; k < el; k++) {
            char c = e[k];
            uint32_t d;
            if (c >= '0' && c <= '9') d = (uint32_t)(c - '0');
            else if (hex && c >= 'a' && c <= 'f') d = (uint32_t)(c - 'a' + 10);
            else if (hex && c >= 'A' && c <= 'F') d = (uint32_t)(c - 'A' + 10);
            else return 0;
            cp = cp * (hex ? 16u : 10u) + d;
            if (cp > 0x10FFFF) return 0;
        }
        *olen = utf8_put(cp, out);
        return semi + 1;
    }
    return 0;
}

/* The length of the UTF-8 sequence at s[0] of `n` bytes, or 0 when it is not one. */
static size_t utf8_len(const unsigned char *s, size_t n) {
    size_t k = s[0] < 0x80 ? 1 : (s[0] & 0xE0) == 0xC0 ? 2 : (s[0] & 0xF0) == 0xE0 ? 3 : (s[0] & 0xF8) == 0xF0 ? 4 : 0;
    if (!k || k > n || (k == 2 && s[0] < 0xC2)) return 0;
    for (size_t i = 1; i < k; i++) if ((s[i] & 0xC0) != 0x80) return 0;
    return k;
}

/* As ocd_feed_plain; `tags` 0 reads '<' as text, for a title, which is text. */
static void plain(const char *in, size_t len, char *out, size_t cap, size_t max_chars, int tags) {
    if (!cap) return;
    size_t o = 0, chars = 0;
    int space = 0, cut = 0;
    for (size_t i = 0; i < len && !cut; ) {
        char buf[4];
        size_t bl = 0;
        if (tags && in[i] == '<') {                      /* a tag: a word break */
            while (i < len && in[i] != '>') i++;
            i++;
            space = 1;
            continue;
        }
        if (is_ws(in[i])) { space = 1; i++; continue; }
        if (in[i] == '&') {
            size_t used = entity(in + i, len - i, buf, &bl);
            if (used) {
                i += used;
                if (bl == 1 && is_ws(buf[0])) { space = 1; continue; }
                if (!bl) continue;
            } else { buf[0] = '&'; bl = 1; i++; }
        } else {
            bl = utf8_len((const unsigned char *)in + i, len - i);
            if (!bl) { buf[0] = '?'; bl = 1; i++; }      /* not UTF-8: said as a question mark */
            else { memcpy(buf, in + i, bl); i += bl; }
        }
        if (space && o) {
            if (chars + 1 > max_chars || o + 1 >= cap) { cut = 1; break; }
            out[o++] = ' '; chars++;
        }
        space = 0;
        if (chars + 1 > max_chars || o + bl >= cap) { cut = 1; break; }
        memcpy(out + o, buf, bl); o += bl; chars++;
    }
    if (cut) {
        while (o > 0 && out[o - 1] == ' ') o--;
        static const char ELL[] = "\xE2\x80\xA6";
        while (o > 0 && o + 3 >= cap) {                  /* room for the ellipsis, on a boundary */
            o--;
            while (o > 0 && ((unsigned char)out[o] & 0xC0) == 0x80) o--;
        }
        if (o + 3 < cap) { memcpy(out + o, ELL, 3); o += 3; }
    }
    out[o] = '\0';
}

void ocd_feed_plain(const char *in, size_t len, char *out, size_t cap, size_t max_chars) {
    plain(in, len, out, cap, max_chars, 1);
}

/* ---- the scanner ----------------------------------------------------------- */

/* A field being read: raw text, entities decoded once, CDATA as it is. */
typedef struct { char *buf; size_t cap, n; } fieldbuf;

static void field_put(fieldbuf *f, const char *s, size_t n) {
    if (!f || !f->buf) return;
    size_t room = f->n + 1 < f->cap ? f->cap - f->n - 1 : 0;
    if (n > room) n = room;
    memcpy(f->buf + f->n, s, n);
    f->n += n;
    f->buf[f->n] = '\0';
}

static void field_text(fieldbuf *f, const char *s, size_t n) {
    for (size_t i = 0; i < n; ) {
        if (s[i] == '&') {
            char b[4]; size_t bl = 0;
            size_t used = entity(s + i, n - i, b, &bl);
            if (used) { field_put(f, b, bl); i += used; continue; }
        }
        size_t j = i + 1;
        while (j < n && s[j] != '&') j++;
        field_put(f, s + i, j - i);
        i = j;
    }
}

/* The fields of the item being read. */
typedef struct {
    char title[1024], link[OCW_FEED_URL_MAX + 1], id[OCD_FEED_ID_MAX], summary[8192], content[8192];
    int  have_link;
} rawitem;

typedef struct {
    char name[32];     /* the local name; "" for a prefixed element */
} frame;

/* Where in `s` (`n` bytes) `needle` next is, from `from`; n when it is not. */
static size_t find(const char *s, size_t n, size_t from, const char *needle) {
    size_t nl = strlen(needle);
    for (size_t i = from; i + nl <= n; i++) if (!memcmp(s + i, needle, nl)) return i;
    return n;
}

/* An attribute's value from a start tag's attributes `a` (`n` bytes), entities
 * decoded, into `out`; 1 when it is there. */
static int attr(const char *a, size_t n, const char *name, char *out, size_t cap) {
    size_t nl = strlen(name);
    for (size_t i = 0; i + nl < n; i++) {
        if ((i == 0 || is_ws(a[i - 1])) && !memcmp(a + i, name, nl)) {
            size_t j = i + nl;
            while (j < n && is_ws(a[j])) j++;
            if (j >= n || a[j] != '=') continue;
            j++;
            while (j < n && is_ws(a[j])) j++;
            if (j >= n || (a[j] != '"' && a[j] != '\'')) continue;
            char q = a[j++];
            size_t e = j;
            while (e < n && a[e] != q) e++;
            fieldbuf f = { out, cap, 0 };
            out[0] = '\0';
            field_text(&f, a + j, e - j);
            return 1;
        }
    }
    return 0;
}

static void trim(char *s) {
    size_t n = strlen(s), a = 0;
    while (a < n && is_ws(s[a])) a++;
    while (n > a && is_ws(s[n - 1])) n--;
    memmove(s, s + a, n - a);
    s[n - a] = '\0';
}

static void item_done(ocd_feed *f, rawitem *ri) {
    if (f->n >= OCD_FEED_MAX_ITEMS) return;
    ocd_feed_item *it = &f->items[f->n];
    memset(it, 0, sizeof *it);
    trim(ri->link); trim(ri->id);
    plain(ri->title, strlen(ri->title), it->title, sizeof it->title, OCW_FEED_TITLE_MAX / 2, 0);
    snprintf(it->link, sizeof it->link, "%s", ri->link);
    const char *sum = ri->summary[0] ? ri->summary : ri->content;
    ocd_feed_plain(sum, strlen(sum), it->summary, sizeof it->summary, OCD_FEED_SUMMARY_MAX);
    const char *id = ri->id[0] ? ri->id : ri->link[0] ? ri->link : it->title;
    snprintf(it->id, sizeof it->id, "%.*s", (int)(sizeof it->id - 1), id);   /* an id cut to fit is still the same each time */
    if (!it->id[0]) return;                              /* nothing to know it by: passed over */
    f->n++;
}

int ocd_feed_parse(const char *xml, size_t len, ocd_feed *out) {
    memset(out, 0, sizeof *out);
    if (!xml) return -1;
    static __thread rawitem ri;
    char ftitle[1024] = "";
    frame st[OCD_FEED_MAX_DEPTH];
    int depth = 0, root = -1;                            /* root: 0 RSS, 1 Atom */
    int item_depth = -1;                                 /* the depth of the open item or entry */
    fieldbuf cap = { NULL, 0, 0 };
    int cap_depth = -1;
    size_t i = 0;
    if (len >= 3 && (unsigned char)xml[0] == 0xEF && (unsigned char)xml[1] == 0xBB && (unsigned char)xml[2] == 0xBF) i = 3;
    while (i < len) {
        if (xml[i] != '<') {
            size_t j = i;
            while (j < len && xml[j] != '<') j++;
            if (cap.buf && depth >= cap_depth) field_text(&cap, xml + i, j - i);
            i = j;
            continue;
        }
        if (len - i >= 4 && !memcmp(xml + i, "<!--", 4)) { i = find(xml, len, i + 4, "-->") + 3; continue; }
        if (len - i >= 9 && !memcmp(xml + i, "<![CDATA[", 9)) {
            size_t e = find(xml, len, i + 9, "]]>");
            if (cap.buf && depth >= cap_depth) field_put(&cap, xml + i + 9, e - (i + 9));
            i = e + 3;
            continue;
        }
        if (len - i >= 2 && xml[i + 1] == '?') { i = find(xml, len, i + 2, "?>") + 2; continue; }
        if (len - i >= 2 && xml[i + 1] == '!') {         /* a DOCTYPE: passed over, its subset too */
            int br = 0;
            size_t j = i + 2;
            for (; j < len; j++) {
                if (xml[j] == '[') br++;
                else if (xml[j] == ']') br--;
                else if (xml[j] == '>' && br <= 0) break;
            }
            i = j + 1;
            continue;
        }
        /* A tag. Quoted attribute values may hold '>'. */
        size_t j = i + 1;
        char q = 0;
        for (; j < len; j++) {
            if (q) { if (xml[j] == q) q = 0; }
            else if (xml[j] == '"' || xml[j] == '\'') q = xml[j];
            else if (xml[j] == '>') break;
        }
        if (j >= len) break;                             /* cut short: what was read stands */
        const char *t = xml + i + 1;
        size_t tn = j - i - 1;
        i = j + 1;
        int end = tn && t[0] == '/';
        if (end) { t++; tn--; }
        int empty = !end && tn && t[tn - 1] == '/';      /* "</>" is an end tag, not an empty one */
        if (empty) tn--;
        size_t nl = 0;
        while (nl < tn && !is_ws(t[nl]) && t[nl] != '/') nl++;
        char name[32] = "";
        int prefixed = memchr(t, ':', nl) != NULL;
        if (!prefixed && nl < sizeof name) { memcpy(name, t, nl); name[nl] = '\0'; }
        if (end) {
            if (depth == 0) continue;
            depth--;
            if (cap.buf && depth + 1 == cap_depth) { cap.buf = NULL; cap_depth = -1; }
            if (depth == item_depth) {
                item_done(out, &ri);
                item_depth = -1;
            }
            continue;
        }
        /* A start tag. */
        if (depth == 0 && root < 0) {
            if (!strcmp(name, "rss")) root = 0;
            else if (!strcmp(name, "feed")) root = 1;
            else return -1;
            out->atom = root;
        }
        if (depth >= OCD_FEED_MAX_DEPTH) return -1;
        const char *parent = depth ? st[depth - 1].name : "";
        const char *grand = depth > 1 ? st[depth - 2].name : "";
        size_t want_cap = 0;
        char *want_buf = NULL;
        if (!cap.buf && item_depth < 0) {
            /* The feed's own title; an item or entry opened. */
            if (!strcmp(name, "title") && ((root == 0 && depth == 2 && !strcmp(parent, "channel") && !strcmp(grand, "rss")) ||
                                           (root == 1 && depth == 1))) {
                want_buf = ftitle; want_cap = sizeof ftitle;
            } else if ((root == 0 && depth == 2 && !strcmp(name, "item") && !strcmp(parent, "channel")) ||
                       (root == 1 && depth == 1 && !strcmp(name, "entry"))) {
                if (!empty) { memset(&ri, 0, sizeof ri); item_depth = depth; }
            }
        } else if (!cap.buf && depth == item_depth + 1) {
            if (!strcmp(name, "title")) { want_buf = ri.title; want_cap = sizeof ri.title; }
            else if (root == 0 && !strcmp(name, "link")) { want_buf = ri.link; want_cap = sizeof ri.link; }
            else if (root == 0 && !strcmp(name, "guid")) { want_buf = ri.id; want_cap = sizeof ri.id; }
            else if (root == 0 && !strcmp(name, "description")) { want_buf = ri.summary; want_cap = sizeof ri.summary; }
            else if (root == 1 && !strcmp(name, "id")) { want_buf = ri.id; want_cap = sizeof ri.id; }
            else if (root == 1 && !strcmp(name, "summary")) { want_buf = ri.summary; want_cap = sizeof ri.summary; }
            else if (root == 1 && !strcmp(name, "content")) { want_buf = ri.content; want_cap = sizeof ri.content; }
            else if (root == 1 && !strcmp(name, "link")) {
                /* The first alternate link: rel absent or "alternate". */
                char rel[32] = "", href[OCW_FEED_URL_MAX + 1];
                int has_rel = attr(t + nl, tn - nl, "rel", rel, sizeof rel);
                if ((!has_rel || !strcmp(rel, "alternate")) && !ri.have_link &&
                    attr(t + nl, tn - nl, "href", href, sizeof href)) {
                    snprintf(ri.link, sizeof ri.link, "%s", href);
                    ri.have_link = 1;
                }
            }
        }
        if (want_buf && !empty) {
            want_buf[0] = '\0';
            cap.buf = want_buf; cap.cap = want_cap; cap.n = 0;
            cap_depth = depth + 1;
        }
        if (empty) continue;
        memcpy(st[depth].name, name, sizeof name);
        depth++;
    }
    if (root < 0) return -1;
    plain(ftitle, strlen(ftitle), out->title, sizeof out->title, OCW_FEED_TITLE_MAX / 2, 0);
    return 0;
}

void ocd_feed_new_items(const ocd_feed *f, const char *last_id, int *n, int *more) {
    *n = 0; *more = 0;
    if (!f || f->n <= 0) return;
    if (!last_id || !last_id[0]) { *n = 1; return; }
    int k = 0;
    while (k < f->n && strcmp(f->items[k].id, last_id) != 0) k++;
    *n = k < OCD_FEED_POST_MAX ? k : OCD_FEED_POST_MAX;
    *more = k - *n;
}

size_t ocd_feed_item_body(const ocd_feed_item *it, char *out, size_t cap) {
    if (!cap) return 0;
    int n = snprintf(out, cap, "%s%s%s%s%s",
                     it->title[0] ? it->title : "(untitled)",
                     it->link[0] ? "\n" : "", it->link,
                     it->summary[0] ? "\n\n" : "", it->summary);
    if (n < 0) { out[0] = '\0'; return 0; }
    return (size_t)n < cap ? (size_t)n : cap - 1;
}
