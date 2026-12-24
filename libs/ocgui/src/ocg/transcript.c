/* The transcript: the message list, scrolling, selection, links and hit
 * testing in it. */

#include "ocg/transcript.h"
#include "oct/richtext.h"
#include "ocg/activity.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/field.h"
#include "ocg/history.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/platform.h"
#include "ocg/ui.h"

static uint64_t   g_sv_aid;

static char       g_sv_title[OCW_SNIPPET_TITLE_MAX + 1];

static char       g_sv_file[128];

static int        g_sv_is_file;   /* the viewer shows a shared text file, not a snippet (View raw) */

static int        g_sv_lang;

static uint64_t   g_sv_mid;       /* the message the snippet is on, 0 for a file */

static int        g_sv_edited;

static oct_lex_tok *g_sv_toks;

static size_t     g_sv_ntoks;

static char *g_src_text;

static ocg_rectf g_src_rect;    /* where its text was drawn, for assistive technology */

static char     g_confirm_url[OCG_TRANSCRIPT_CONFIRM_URL_CAP]; /* OCG_CONF_LINK_OPEN: the address, as the parser found it */

void ocg_transcript_snippet_view_open(ocg_window *hwnd, const oca_attachment *at, uint64_t mid) {
    if (!at) return;
    g_sv_mid = mid;
    g_sv_edited = at->edited_at != 0;
    g_sv_aid = at->id;
    snprintf(g_sv_title, sizeof g_sv_title, "%s", at->title[0] ? at->title : at->filename);
    snprintf(g_sv_file, sizeof g_sv_file, "%s", at->filename);
    g_sv_lang = oct_lex_language(at->language);
    g_sv_is_file = 0;
    free(g_sv_toks); g_sv_toks = NULL; g_sv_ntoks = 0;
    ocg_msgtext_snip_want(at->id);
    ocg_ui_modal_enter(hwnd, ocg_ui_sv_open_ref());
    ocg_draw_ovl_use(OCG_OVL_SNIPPET);
}

void ocg_transcript_file_view_open(ocg_window *hwnd, const oca_attachment *at) {
    if (!at) return;
    /* The snippet's viewer, on a file: its whole text, plain, under its name,
     * fetched into memory as a snippet's is. */
    oca_attachment a = *at;
    a.title[0] = '\0';
    a.language[0] = '\0';
    ocg_transcript_snippet_view_open(hwnd, &a, 0);
    g_sv_is_file = 1;
    oca_client_file_opened(ocg_ui_client(), at->id);
}

int ocg_transcript_file_viewable(const char *mime, uint64_t size, int reclaimed) {
    if (reclaimed || !mime || size > OCG_TRANSCRIPT_VIEW_RAW_MAX) return 0;
    return !strncmp(mime, "text/", 5) || !strcmp(mime, "application/json") || !strcmp(mime, "application/xml");
}

void ocg_transcript_draw_snippet_view(ocg_gfx *rt, ocg_rectf body) {
    size_t len = 0;
    const char *text = ocg_msgtext_snip_text(g_sv_aid, &len);
    if (!text) {
        ocg_draw_text(rt, ocg_app_snip_failed(g_sv_aid) ? (g_sv_is_file ? "This file could not be loaded." : "This snippet could not be loaded.")
                                                    : "Loading\xE2\x80\xA6",
                  ocg_draw_ui(), ocg_draw_rf(body.left + 16, body.top + 8, body.right - 16, body.top + 32), OCG_COL_MUTED);
        return;
    }
    if (!g_sv_toks && len) {
        size_t cap = len / 2 + 16;
        g_sv_toks = malloc(cap * sizeof *g_sv_toks);
        g_sv_ntoks = g_sv_toks ? oct_lex(g_sv_lang, text, len, g_sv_toks, cap) : 0;
    }
    int lines = 1;
    for (size_t i = 0; i < len; i++) if (text[i] == '\n') lines++;
    float lh = OCG_LINE_H;
    ocg_draw_ovl_use(OCG_OVL_SNIPPET);
    float y = ocg_draw_ovl_begin(rt, body, (float)lines * lh + 12);
    int first = (int)((body.top + 6 - y) / lh);
    if (first < 0) first = 0;
    int show = (int)((body.bottom - body.top) / lh) + 2;
    float gutter = ocg_draw_text_width("00000", ocg_draw_code()) + OCG_UIS(12.0f);
    for (int l = first; l < first + show && l < lines; l++) {
        char num[16]; snprintf(num, sizeof num, "%d", l + 1);
        ocg_draw_code()->align = ST_ALIGN_RIGHT;
        ocg_draw_text(rt, num, ocg_draw_code(), ocg_draw_rf(body.left + 8, y + (float)l * lh, body.left + gutter - 8, y + (float)(l + 1) * lh),
                  OCG_COL_FAINT);
        ocg_draw_code()->align = ST_ALIGN_LEFT;
    }
    ocg_msgtext_draw_code_lines(rt, text, len, g_sv_toks, g_sv_ntoks, body.left + gutter, y + (float)first * lh,
                    body.right - 16, lh, first, show);
    ocg_draw_ovl_end(rt, body);
}

void ocg_transcript_source_view_open(ocg_window *hwnd, const char *body) {
    free(g_src_text);
    g_src_text = strdup(body ? body : "");
    if (!g_src_text) return;
    ocg_ui_modal_enter(hwnd, ocg_ui_src_open_ref());
    ocg_draw_ovl_use(OCG_OVL_SOURCE);
}

void ocg_transcript_draw_source_view(ocg_gfx *rt, ocg_rectf body) {
    const char *t = g_src_text ? g_src_text : "";
    float l = body.left + 16, r = body.right - 16;
    ocg_draw_ovl_use(OCG_OVL_SOURCE);
    g_src_rect = body;
    if (!t[0]) {
        ocg_draw_text(rt, "This message has no text.", ocg_draw_ui(), ocg_draw_rf(l, body.top + 8, r, body.top + 32), OCG_COL_MUTED);
        return;
    }
    float h = ocg_draw_text_height(t, ocg_draw_code_w(), r - l);
    float y = ocg_draw_ovl_begin(rt, body, h + 12);
    ocg_draw_text(rt, t, ocg_draw_code_w(), ocg_draw_rf(l, y, r, y + h + 4), OCG_COL_TEXT);
    ocg_draw_ovl_end(rt, body);
}

void ocg_transcript_poll_toggle(uint64_t mid, uint8_t idx) {
    const oca_model *m = ocg_ui_model();
    if (!m || !ocg_ui_client()) return;
    uint64_t ch = ocg_ui_msg_channel_of(mid);
    const oca_poll_view *p = oca_model_poll(m, ch, mid);
    if (!p || idx >= p->n_options || ocg_msgtext_poll_closed(p)) return;
    uint16_t bit = (uint16_t)(1u << idx);
    uint16_t sel = (p->flags & OCW_POLL_MULTI) ? (uint16_t)(p->mine ^ bit) : (p->mine == bit ? 0 : bit);
    uint8_t picks[OCW_POLL_MAX_OPTIONS], n = 0;
    for (uint8_t i = 0; i < p->n_options; i++)
        if (sel & (1u << i)) picks[n++] = i;
    oca_client_vote(ocg_ui_client(), ch, mid, picks, n);
    if (m->voterlist_open && m->voterlist_message == mid) oca_client_list_poll_voters(ocg_ui_client(), ch, mid);
}

int ocg_transcript_pt_in(ocg_rectf r, int x, int y) {
    return (float)x >= r.left && (float)x < r.right &&
           (float)y >= r.top  && (float)y < r.bottom;
}

int ocg_transcript_msgrow_at(int x, int y) {
    for (int i = 0; i < ocg_history_n_msgrows(); i++)
        if ((float)y >= ocg_history_msgrows()[i].top && (float)y < ocg_history_msgrows()[i].bot &&
            (float)x >= ocg_history_msgrows()[i].left && (float)x < ocg_history_msgrows()[i].right) return i;
    return -1;
}

/* Y only, deliberately: this is for dragging a selection. Once the drag has
 * started, sliding the pointer out of the pane should keep extending it to the
 * nearest row rather than dropping the selection. */
static int msgrow_at_y(int y) {
    for (int i = 0; i < ocg_history_n_msgrows(); i++)
        if ((float)y >= ocg_history_msgrows()[i].top && (float)y < ocg_history_msgrows()[i].bot) return i;
    return -1;
}

static int msgrow_clamp(int y) {
    int r = msgrow_at_y(y);
    if (r >= 0 || ocg_history_n_msgrows() == 0) return r;
    return (float)y < ocg_history_msgrows()[0].top ? 0 : ocg_history_n_msgrows() - 1;
}

/* Map a client point over row `ri` to a uint8_t offset in that message's body —
 * bytes end to end since ARCH-106, which is also what selection slices and the
 * clipboard copies. */
static uint32_t hit_pos(int ri, int x, int y) {
    const oca_model *m = ocg_ui_model();
    if (!m || !ocg_ui_sel()) return 0;
    const oca_channel *c = oca_model_channel((oca_model *)m, ocg_ui_sel());
    const oca_msg *msg = ocg_ui_find_msg(c, ocg_history_msgrows()[ri].mid);
    if (!msg) return 0;
    ocg_mlay_ent *l = ocg_msgtext_body_layout(msg, ocg_history_msgrows()[ri].cw);
    if (!l) return 0;
    float lx = (float)x - ocg_history_msgrows()[ri].bx, ly = (float)y - ocg_history_msgrows()[ri].by;
    if (lx < 0) lx = 0;
    if (ly < 0) ly = 0;
    if (l->ntab) {
        /* A table is one unit of a selection (MARKDOWN.md §1a): a point on
         * its upper half is before it, on its lower half after it. */
        int k;
        float lyl = ocg_msgtext_mtab_up(l, ly, &k);
        if (k >= 0) {
            const ocg_mtab *t = &l->tab[k];
            return (uint32_t)(ly - t->top < t->seg_h / 2 ? t->rt.start : t->rt.start + t->rt.len);
        }
        ly = lyl;
    }
    bool trailing = false, inside = false;
    size_t pos = st_hit_point(l->lay, lx, ly, &inside, &trailing);
    /* A trailing hit advances past the whole character, not one byte. */
    if (trailing) {
        st_rect cr = st_hit_pos(l->lay, pos, true);
        (void)cr;
        size_t nb = pos + 1;
        while (nb < l->blen && ((unsigned char)ocg_msgtext_body_text(msg)[nb] & 0xC0) == 0x80) nb++;
        pos = nb;
    }
    if (pos > l->blen) pos = l->blen;
    return (uint32_t)pos;
}

/* ---- clickable links (item 97) -----------------------------------
 *
 * The shared parser marks a bare URL (OCT_RT_LINK); this is the half that turns
 * one into something you can press. The span is re-derived per query rather
 * than cached on the row: scanning one body is microseconds, a cache is a
 * second thing to invalidate on every edit, and this runs only on a click or a
 * hover move.
 *
 * `inside` is not optional. HitTestPoint returns the NEAREST text position when
 * the point is past the end of a line, so without it every click in the empty
 * space to the right of a message ending in a URL would open a browser. */
static int link_at(int ri, int x, int y, char *out, size_t cap) {
    const oca_model *m = ocg_ui_model();
    const oca_channel *c;
    const oca_msg *msg;
    const char *u8;
    size_t blen, n, i, pos;
    oct_rt_span sp[OCT_RT_MAX];
    ocg_mlay_ent *l;
    bool trailing = false, inside = false;
    float lx, ly;

    if (out && cap) out[0] = 0;
    if (ri < 0 || ri >= ocg_history_n_msgrows() || !m || !ocg_ui_sel()) return 0;
    c = oca_model_channel((oca_model *)m, ocg_ui_sel());
    msg = ocg_ui_find_msg(c, ocg_history_msgrows()[ri].mid);
    if (!msg || msg->deleted) return 0;
    u8 = ocg_msgtext_body_text(msg);
    blen = u8 ? strlen(u8) : 0;
    if (!blen) return 0;

    lx = (float)x - ocg_history_msgrows()[ri].bx;
    ly = (float)y - ocg_history_msgrows()[ri].by;
    if (lx < 0 || ly < 0) return 0;
    l = ocg_msgtext_body_layout(msg, ocg_history_msgrows()[ri].cw);
    if (!l) return 0;
    if (l->ntab) {
        /* In a table, a link is a cell's: its spans are the cell's, with the
         * body's offsets, so the address is read exactly as below. */
        int k;
        float lyl = ocg_msgtext_mtab_up(l, ly, &k);
        if (k >= 0) {
            const ocg_mcell *cl;
            if (ocg_msgtext_mtab_hit(msg, l, ocg_history_msgrows()[ri].cw, lx, ly, &cl, &pos) < 0 || !cl || pos == SIZE_MAX) return 0;
            if (ocg_msgtext_pos_covered(msg, pos)) return 0;
            n = oct_rt_scan_cell(u8, cl->start, cl->len, sp, OCT_RT_MAX);
            if (n > OCT_RT_MAX) n = OCT_RT_MAX;
            for (i = 0; i < n; i++) {
                size_t off, tl;
                if (pos < sp[i].start || pos >= sp[i].start + sp[i].len) continue;
                (void)off; (void)tl;
                if (sp[i].style == OCT_RT_LABELLED) {   /* labelled, or a linkifier's: its address */
                    char url[1024];
                    if (!oct_rt_target_url(u8, blen, &sp[i], url, sizeof url)) continue;
                    if (out && cap) snprintf(out, cap, "%s", url);
                    return 2;
                }
                if (sp[i].style == OCT_RT_LINK) {
                    if (out && cap) {
                        size_t nb = sp[i].len < cap - 1 ? sp[i].len : cap - 1;
                        memcpy(out, u8 + sp[i].start, nb);
                        out[nb] = 0;
                    }
                    return 1;
                }
            }
            return 0;
        }
        ly = lyl;
    }
    pos = st_hit_point(l->lay, lx, ly, &inside, &trailing);
    if (!inside || ocg_msgtext_pos_covered(msg, pos)) return 0;
    {   /* An action's name is not the author's text: the spans start past it
         * (REQ-058), exactly as ocg_msgtext_body_layout scanned them. */
        size_t lead = ocg_msgtext_body_lead(msg);
        if (lead > blen || pos < lead) return 0;
        u8 += lead; blen -= lead; pos -= lead;
    }

    /* Byte offsets both sides now — the span comparison is direct. */
    n = oct_rt_scan(u8, blen, sp, OCT_RT_MAX);
    if (n > OCT_RT_MAX) n = OCT_RT_MAX;
    for (i = 0; i < n; i++) {
        size_t off, tl;
        (void)off; (void)tl;
        char url[1024];
        if (sp[i].style == OCT_RT_LABELLED && pos >= sp[i].start && pos < sp[i].start + sp[i].len &&
            oct_rt_target_url(u8, blen, &sp[i], url, sizeof url)) {
            /* A labelled link, or a workspace linkifier's (MARKDOWN.md §4):
             * what it OPENS is the address, not the text. */
            if (out && cap) snprintf(out, cap, "%s", url);
            return 2;
        }
        if (!(sp[i].style & OCT_RT_LINK)) continue;
        if (pos >= sp[i].start && pos < sp[i].start + sp[i].len) {
            if (out && cap) {
                size_t nb = sp[i].len < cap - 1 ? sp[i].len : cap - 1;
                memcpy(out, u8 + sp[i].start, nb);
                out[nb] = 0;
            }
            return 1;
        }
    }
    return 0;
}

/* The channel a `#name` under the pointer refers to, or 0. The same shape as
 * link_at and for the same reasons -- spans re-derived per query, `inside`
 * required so the empty space right of a line is not a hit. */
static uint64_t chanref_at(int ri, int x, int y) {
    const oca_model *m = ocg_ui_model();
    const oca_channel *c;
    const oca_msg *msg;
    const char *u8;
    size_t blen, n, i, pos;
    oct_chanref cr[OCT_CHANREF_MAX];
    ocg_mlay_ent *l;
    bool trailing = false, inside = false;
    float lx, ly;

    if (ri < 0 || ri >= ocg_history_n_msgrows() || !m || !ocg_ui_sel()) return 0;
    c = oca_model_channel((oca_model *)m, ocg_ui_sel());
    msg = ocg_ui_find_msg(c, ocg_history_msgrows()[ri].mid);
    if (!msg || msg->deleted) return 0;
    u8 = ocg_msgtext_body_text(msg);
    blen = u8 ? strlen(u8) : 0;
    if (!blen) return 0;

    lx = (float)x - ocg_history_msgrows()[ri].bx;
    ly = (float)y - ocg_history_msgrows()[ri].by;
    if (lx < 0 || ly < 0) return 0;
    l = ocg_msgtext_body_layout(msg, ocg_history_msgrows()[ri].cw);
    if (!l) return 0;
    if (l->ntab) {
        int k;
        float lyl = ocg_msgtext_mtab_up(l, ly, &k);
        if (k >= 0) {   /* a cell's reference, scanned in the cell (MARKDOWN.md §1a) */
            const ocg_mcell *cl;
            if (ocg_msgtext_mtab_hit(msg, l, ocg_history_msgrows()[ri].cw, lx, ly, &cl, &pos) < 0 || !cl || pos == SIZE_MAX) return 0;
            if (ocg_msgtext_pos_covered(msg, pos)) return 0;
            const char *cs = u8 + cl->start;
            size_t p = pos - cl->start;
            n = oct_chanref_scan(cs, cl->len, cr, OCT_CHANREF_MAX);
            if (n > OCT_CHANREF_MAX) n = OCT_CHANREF_MAX;
            for (i = 0; i < n; i++)
                if (p >= cr[i].start && p < cr[i].start + cr[i].len)
                    return ocg_msgtext_pos_in_link(cs, cl->len, cr[i].start) ? 0 : ocg_msgtext_chanref_resolve(cr[i].name);
            return 0;
        }
        ly = lyl;
    }
    pos = st_hit_point(l->lay, lx, ly, &inside, &trailing);
    if (!inside || ocg_msgtext_pos_covered(msg, pos)) return 0;
    {   /* Past an action's name, as ocg_msgtext_body_layout scanned it (REQ-058). */
        size_t lead = ocg_msgtext_body_lead(msg);
        if (lead > blen || pos < lead) return 0;
        u8 += lead; blen -= lead; pos -= lead;
    }

    n = oct_chanref_scan(u8, blen, cr, OCT_CHANREF_MAX);
    if (n > OCT_CHANREF_MAX) n = OCT_CHANREF_MAX;
    for (i = 0; i < n; i++)
        if (pos >= cr[i].start && pos < cr[i].start + cr[i].len)
            return ocg_msgtext_pos_in_link(u8, blen, cr[i].start) ? 0 : ocg_msgtext_chanref_resolve(cr[i].name);
    return 0;
}

uint64_t ocg_transcript_chanref_under(int x, int y) {
    int r;
    if (ocg_ui_any_overlay(ocg_ui_model()) || !ocg_ui_transcript_shell()) return 0;
    r = ocg_transcript_msgrow_at(x, y);
    return r < 0 ? 0 : chanref_at(r, x, y);
}

/* One link of a message row, published where its first character is drawn
 * (body bytes `start`, `len`, the text before `lead` being an action's name). */
static void publish_link(const ocg_msgrow *row, ocg_mlay_ent *l, size_t lead, size_t start, size_t len,
                         const char *name, int k, ocg_rectf vis) {
    st_rect a = st_hit_pos(l->lay, lead + start, false), b = st_hit_pos(l->lay, lead + start + len - 1, true);
    float x0 = row->bx + a.x, y0 = row->by + a.y, x1 = row->bx + (b.y == a.y ? b.x + b.w : a.x + a.w);
    ocg_rectf r = ocg_draw_rf(x0, y0, x1 > x0 + 1 ? x1 : x0 + a.w, y0 + a.h);
    float cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
    if (cx < vis.left || cx > vis.right || cy < vis.top || cy > vis.bottom) return;
    char aid[64];
    snprintf(aid, sizeof aid, "message.%llu.link.%d", (unsigned long long)row->mid, k);
    ocg_draw_control(aid, name, r);
}

void ocg_transcript_publish_links(ocg_rectf vis) {
    const oca_model *m = ocg_ui_model();
    if (!m || !ocg_ui_sel() || ocg_ui_any_overlay(m) || !ocg_ui_transcript_shell()) return;
    const oca_channel *c = oca_model_channel((oca_model *)m, ocg_ui_sel());
    for (int ri = 0; c && ri < ocg_history_n_msgrows(); ri++) {
        const ocg_msgrow *row = &ocg_history_msgrows()[ri];
        const oca_msg *msg = ocg_ui_find_msg(c, row->mid);
        if (!msg || msg->deleted) continue;
        const char *u8 = ocg_msgtext_body_text(msg);
        size_t blen = u8 ? strlen(u8) : 0, lead = ocg_msgtext_body_lead(msg);
        if (!blen || lead > blen) continue;
        ocg_mlay_ent *l = ocg_msgtext_body_layout(msg, row->cw);
        if (!l || l->ntab) continue;      /* a table's cells are hit through the pointer alone */
        const char *t = u8 + lead;
        size_t tl = blen - lead;
        int k = 0;
        oct_rt_span sp[OCT_RT_MAX];
        size_t n = oct_rt_scan(t, tl, sp, OCT_RT_MAX);
        if (n > OCT_RT_MAX) n = OCT_RT_MAX;
        for (size_t i = 0; i < n; i++) {
            size_t off, al;
            char name[300];
            char url[1024];
            (void)off; (void)al;
            if (sp[i].style == OCT_RT_LABELLED && oct_rt_target_url(t, tl, &sp[i], url, sizeof url))
                snprintf(name, sizeof name, "Link to %.240s", url);
            else if (sp[i].style & OCT_RT_LINK)
                snprintf(name, sizeof name, "Link to %.*s", (int)(sp[i].len < 240 ? sp[i].len : 240), t + sp[i].start);
            else continue;
            if (ocg_msgtext_pos_covered(msg, lead + sp[i].start)) continue;
            publish_link(row, l, lead, sp[i].start, sp[i].len, name, k++, vis);
        }
        oct_chanref cr[OCT_CHANREF_MAX];
        n = oct_chanref_scan(t, tl, cr, OCT_CHANREF_MAX);
        if (n > OCT_CHANREF_MAX) n = OCT_CHANREF_MAX;
        for (size_t i = 0; i < n; i++) {
            if (ocg_msgtext_pos_in_link(t, tl, cr[i].start) || !ocg_msgtext_chanref_resolve(cr[i].name)) continue;
            if (ocg_msgtext_pos_covered(msg, lead + cr[i].start)) continue;
            char name[120];
            snprintf(name, sizeof name, "Channel #%s", cr[i].name);
            publish_link(row, l, lead, cr[i].start, cr[i].len, name, k++, vis);
        }
    }
}

int ocg_transcript_link_under(int x, int y, char *out, size_t cap) {
    int r;
    if (out && cap) out[0] = 0;
    if (ocg_ui_any_overlay(ocg_ui_model()) || !ocg_ui_transcript_shell()) return 0;
    r = ocg_transcript_msgrow_at(x, y);
    return r < 0 ? 0 : link_at(r, x, y, out, cap);
}

void ocg_transcript_link_open(const char *url) {
    if (!url || !url[0]) return;
    g_confirm_url[0] = 0;
    /* An OpenChime permalink is followed here, in the app, and never handed to
     * the system: it names a message, not a page (MARKDOWN.md §4, ARCH-96). */
    if (!SDL_strncasecmp(url, "openchime://", 12)) { ocg_ui_permalink_follow(ocg_bars_main(), url); return; }
    if (SDL_strncasecmp(url, "http://", 7) && SDL_strncasecmp(url, "https://", 8)) return;
    ocg_plat_open_link(url);
}

void ocg_transcript_link_open_labelled(ocg_window *hwnd, const char *url) {
    if (!url || !url[0]) return;
    /* A labelled permalink goes nowhere outside the app, and following one
     * checks the workspace and what the reader may see, so it asks nothing. */
    if (!SDL_strncasecmp(url, "openchime://", 12)) { ocg_ui_permalink_follow(hwnd, url); return; }
    if (SDL_strncasecmp(url, "http://", 7) && SDL_strncasecmp(url, "https://", 8)) return;
    snprintf(g_confirm_url, sizeof g_confirm_url, "%s", url);
    const char *h = strstr(url, "://");
    h = h ? h + 3 : url;
    size_t hl = strcspn(h, "/?#:");
    char body[320];
    snprintf(body, sizeof body, "This link goes to %.*s.\n\n%.200s%s", (int)(hl < 120 ? hl : 120), h,
             url, strlen(url) > 200 ? "..." : "");
    ocg_modal_confirm_open(hwnd, OCG_CONF_LINK_OPEN, 0, "Open this link?", body, "Open link");
}

int ocg_transcript_selection_start(ocg_window *hwnd, int x, int y) {
    (void)hwnd;
    int r = ocg_transcript_msgrow_at(x, y);
    if (r < 0) { ocg_msgtext_has_sel_set(0); return 0; }
    uint32_t pos = hit_pos(r, x, y);
    ocg_msgtext_sel_f_mid_set(ocg_history_msgrows()[r].mid); ocg_msgtext_sel_a_mid_set(ocg_msgtext_sel_f_mid());
    ocg_msgtext_sel_f_pos_set(pos); ocg_msgtext_sel_a_pos_set(pos);
    ocg_msgtext_has_sel_set(1); ocg_msgtext_selecting_set(1); ocg_msgtext_hover_mid_set(0);
    SDL_CaptureMouse(true); ocg_field_focus_set(NULL);      /* take focus so Ctrl+C reaches us */
    return 1;
}

int ocg_transcript_selection_word(ocg_window *hwnd, int x, int y, int whole_message) {
    (void)hwnd;
    const oca_model *m = ocg_ui_model();
    const oca_channel *c;
    const oca_msg *msg;
    ocg_wch w[2048];
    int n, a, b, r = ocg_transcript_msgrow_at(x, y);
    if (r < 0 || !m || !ocg_ui_sel()) return 0;
    c = oca_model_channel((oca_model *)m, ocg_ui_sel());
    msg = ocg_ui_find_msg(c, ocg_history_msgrows()[r].mid);
    if (!msg || !ocg_msgtext_msg_has_body(msg)) return 0;
    const char *bt = ocg_msgtext_body_text(msg);
    n = ocg_ui_to_w(bt, w, 2048);
    if (n < 0) n = 0;
    ocg_mlay_ent *bl = ocg_msgtext_body_layout(msg, ocg_history_msgrows()[r].cw);
    int tk = -1;
    if (bl && bl->ntab) ocg_msgtext_mtab_up(bl, (float)y - ocg_history_msgrows()[r].by, &tk);
    if (whole_message) { a = 0; b = (int)strlen(bt); }
    else if (tk >= 0) {   /* a table's word is the table: it selects as one unit */
        a = (int)bl->tab[tk].rt.start;
        b = (int)(bl->tab[tk].rt.start + bl->tab[tk].rt.len);
    } else {
        /* The word is found in UTF-16 and selected in bytes, the unit every
         * other selection position is in (hit_pos). */
        static char tmp[2048 * 3 + 1];
        ocg_msgtext_word_bounds(w, n, ocg_ui_to_w_count(bt, (int)hit_pos(r, x, y)), &a, &b);
        a = ocg_ui_to_u8n(w, a, tmp, sizeof tmp);
        b = ocg_ui_to_u8n(w, b, tmp, sizeof tmp);
    }
    if (a >= b) return 0;
    ocg_msgtext_sel_f_mid_set(ocg_history_msgrows()[r].mid); ocg_msgtext_sel_a_mid_set(ocg_msgtext_sel_f_mid());
    ocg_msgtext_sel_a_pos_set((uint32_t)a); ocg_msgtext_sel_f_pos_set((uint32_t)b);
    ocg_msgtext_has_sel_set(1); ocg_msgtext_selecting_set(0); ocg_msgtext_hover_mid_set(0);
    ocg_field_focus_set(NULL);                        /* so Ctrl+C reaches us */
    return 1;
}

void ocg_transcript_selection_update(int x, int y) {
    if (!ocg_msgtext_selecting()) return;
    int r = msgrow_clamp(y);
    if (r < 0) return;
    ocg_msgtext_sel_f_mid_set(ocg_history_msgrows()[r].mid);
    ocg_msgtext_sel_f_pos_set(hit_pos(r, x, y));
}

void ocg_transcript_selection_end(void) {
    if (!ocg_msgtext_selecting()) return;
    ocg_msgtext_selecting_set(0);
    SDL_CaptureMouse(false);
    if (ocg_msgtext_sel_a_mid() == ocg_msgtext_sel_f_mid() && ocg_msgtext_sel_a_pos() == ocg_msgtext_sel_f_pos()) ocg_msgtext_has_sel_set(0);
}

void ocg_transcript_copy_selection(ocg_window *hwnd) {
    const oca_model *m = ocg_ui_model();
    if (!m || !ocg_msgtext_has_sel() || !ocg_ui_sel()) return;
    const oca_channel *c = oca_model_channel((oca_model *)m, ocg_ui_sel());
    if (!c) return;
    long ai = -1, fi = -1;
    for (size_t k = 0; k < c->n_msgs; k++) {
        if (c->msgs[k].message_id == ocg_msgtext_sel_a_mid()) ai = (long)k;
        if (c->msgs[k].message_id == ocg_msgtext_sel_f_mid()) fi = (long)k;
    }
    if (ai < 0 || fi < 0) return;
    long lo, hi; uint32_t lop, hip;
    if (ai < fi || (ai == fi && ocg_msgtext_sel_a_pos() <= ocg_msgtext_sel_f_pos())) { lo = ai; lop = ocg_msgtext_sel_a_pos(); hi = fi; hip = ocg_msgtext_sel_f_pos(); }
    else                                                     { lo = fi; lop = ocg_msgtext_sel_f_pos(); hi = ai; hip = ocg_msgtext_sel_a_pos(); }

    /* BYTES, as the positions are (hit_pos): slicing the UTF-16 form with
     * byte positions cut every selection after a non-ASCII character short,
     * and a table -- one unit of a selection, copied as its Markdown -- is
     * where "×" and emoji turn up. Each end is kept off a continuation byte. */
    /* Each message's part with its covered spoilers covered (ocg_msgtext_copy_covered). */
    char *u8 = NULL;
    size_t bl = 0;
    for (long gi = lo; gi <= hi; gi++) {
        const oca_msg *gm = &c->msgs[gi];
        const char *b = ocg_msgtext_body_text(gm);
        size_t n = strlen(b);
        size_t s = (gi == lo) ? lop : 0;
        size_t e = (gi == hi) ? hip : n;
        if (e > n) e = n;
        if (s > e) s = e;
        while (s > 0 && ((unsigned char)b[s] & 0xC0) == 0x80) s--;
        while (e < n && ((unsigned char)b[e] & 0xC0) == 0x80) e++;
        char *part = ocg_msgtext_copy_covered(gm->message_id, b, ocg_msgtext_body_lead(gm), s, e);
        if (!part) { free(u8); return; }
        size_t pl = strlen(part);
        char *g = realloc(u8, bl + pl + 3);
        if (!g) { free(part); free(u8); return; }
        u8 = g;
        if (gi > lo) { u8[bl++] = '\r'; u8[bl++] = '\n'; }
        memcpy(u8 + bl, part, pl);
        bl += pl;
        u8[bl] = '\0';
        free(part);
    }
    if (u8 && bl) ocg_ui_copy_to_clipboard(hwnd, u8);
    free(u8);
}

/* This component's state, as the other components reach it. */
uint64_t   ocg_transcript_sv_aid(void) { return g_sv_aid; }
int        ocg_transcript_sv_is_file(void) { return g_sv_is_file; }
char      *ocg_transcript_sv_title(void) { return g_sv_title; }
char      *ocg_transcript_sv_file(void) { return g_sv_file; }
int        ocg_transcript_sv_lang(void) { return g_sv_lang; }
uint64_t   ocg_transcript_sv_mid(void) { return g_sv_mid; }
int        ocg_transcript_sv_edited(void) { return g_sv_edited; }
char *ocg_transcript_src_text(void) { return g_src_text; }
void  ocg_transcript_src_text_set(char *text) { g_src_text = text; }
ocg_rectf ocg_transcript_src_rect(void) { return g_src_rect; }
char *ocg_transcript_confirm_url(void) { return g_confirm_url; }
