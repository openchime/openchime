/* The composer: the upload tray (REQ-140). */

#include "ocg/composer.h"
#include "ocg/composer.priv.h"
#include "ocg/bars.h"
#include "ocg/crash.h"
#include "ocg/dms.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/history.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/feedback.h"
#include "ocg/ui.h"

/* ---- the upload tray (REQ-140) ----
 * A file you pick, drop or paste waits here as a chip until Send, which posts it
 * with whatever you typed as ONE message (oca_client_post_files). Nothing moves
 * before Send: removing a chip costs nothing, and the message goes to the
 * conversation you send it in rather than the one you were in when you chose the
 * file. After Send each chip carries its file's progress, read by tag from the
 * model every frame, and leaves once the message is out. A failure or a cancel
 * puts the files back as they were, and the text with them.
 *
 * New message has a tray too, though no conversation until its send has one:
 * its files wait under conversation 0, and from Send until the conversation is
 * there under FTRAY_HELD, then FTRAY_HELD with that conversation's id, where no
 * pane shows them and nobody else's send takes them. */
#define FTRAY_HELD (1ull << 63)
#define FTRAY_H       OCG_UIS(60.0f)     /* the chip row at the top of the box */
#define FTRAY_NOTE_H  OCG_UIS(20.0f)     /* the reminder to describe an image, under it */

#define FTRAY_CHIP_W  OCG_UIS(220.0f)    /* at most; they narrow to fit before any is hidden */

#define FTRAY_CHIP_MIN OCG_UIS(150.0f)

#define FTRAY_CHIP_H  OCG_UIS(46.0f)

#define FTRAY_DONE_MS 700            /* a finished chip lingers this long, green */

/* A post's text, kept until it lands so a failure or a cancel can give it back. */
typedef struct { oca_client *cl; uint64_t tag, cid, root; char *text; } ftray_posts;

#define ACT_AT(k) ocg_draw_rf(rx + pitch * (float)(k), cy, rx + pitch * (float)(k) + sq, cy + sq)

static uint64_t g_also_for;       /* the thread it was ticked in */

static ocg_rectf    g_also_btn;

static ocg_rectf    g_preview_btn;

static int         g_send_hover = 0;

/* Every conversation's files, each conversation's waiting ones up to what one
 * message carries: the limit is a message's, so it counts the files this
 * conversation's next message would carry, not those waiting elsewhere. */
enum { OCG_FTRAY_CAP = OCG_FTRAY_MAX * 8 };
static ocg_ftray_chip g_ftray[OCG_FTRAY_CAP];
static int ftray_waiting_n(void);

static int       g_n_ftray;

static int       g_ftray_more;       /* chips past the box's width, summarised */

static float     g_ftray_laid;       /* the tray height the composer was last fitted to */

static ftray_posts g_ftray_posts[OCG_FTRAY_MAX];

static int       g_n_ftray_posts;

static uint64_t g_ooo_note_sel;

static uint64_t g_ooo_note_at;

/* The draft as it would be sent (ocg_composer_ed_md_all: each table card its Markdown),
 * laid out and drawn by the transcript's own renderer, as a message from you. */
static void preview_draw(ocg_gfx *rt, ocg_rectf box) {
    ocg_composer_ed_box_set(box);
    const oca_model *m = ocg_ui_model();
    char *b = ocg_composer_ed_md_all();
    static oca_msg msg;
    memset(&msg, 0, sizeof msg);
    msg.message_id = ~0ull;                 /* no message has it: its own cache slot */
    msg.author_id = m ? m->user_id : 0;
    msg.body = b;
    ocg_gfx_clip_push(rt, ocg_draw_gr(box));
    if (!b || !b[0]) {
        ocg_draw_text(rt, "Nothing to preview yet.", ocg_draw_meta(), box, OCG_COL_FAINT);
    } else {
        float cw = box.right - box.left;
        ocg_mlay_ent *e = ocg_msgtext_body_layout(&msg, cw);
        if (e) {
            ocg_msgtext_body_draw(rt, &msg, e, box.left, box.top, cw, box.right);
        }
    }
    ocg_gfx_clip_pop(rt);
    msg.body = NULL;
    free(b);
}

/* The conversation a file added now is for: the one on screen, or 0 in New
 * message. */
static int ftray_newmsg(void) { return ocg_ui_view() == OCG_VIEW_NEWMSG; }
static uint64_t ftray_cid(void) { return ftray_newmsg() ? 0 : ocg_ui_sel(); }

/* Whether no file can be added here, said where there is something to say. */
static int ftray_refused(void) {
    if (!ocg_ui_client() || (!ftray_newmsg() && !ocg_ui_sel())) return 1;
    if (ftray_newmsg() && !ocg_composer_tgt_n_chosen()) {
        ocg_composer_hint("Choose who this is for first. Then you can attach a file.", 0);
        return 1;
    }
    /* Every way a file comes in (attach, drop, paste) ends here: none goes into
     * an encrypted DM (PRIVATE-DM.md), one New message would open included. */
    if (ftray_newmsg() ? ocg_composer_nm_e2e_on() : ocg_ui_conv_is_e2e()) {
        ocg_composer_hint("Files cannot be sent in an encrypted conversation.", 1);
        return 1;
    }
    return 0;
}

void ocg_composer_upload_file(ocg_window *hwnd) {
    ocg_crash_crumb("upload_file");
    if (ftray_refused()) return;
    static char files[32 * 1024];
    int n = ocg_plat_pick_files(hwnd->sdl, NULL, 1, files, sizeof files);
    const char *p = files;
    for (int i = 0; i < n; i++, p += strlen(p) + 1) ocg_composer_ftray_add(hwnd, p);
}

int ocg_composer_ready(void) {
    const oca_model *cm = ocg_ui_model();
    const oca_channel *cc = cm && ocg_ui_sel() ? oca_model_channel((oca_model *)cm, ocg_ui_sel()) : NULL;
    if (cc && cc->archived) return 0;
    if (cc && cc->kind == OCW_CHANNEL_KIND && !oca_model_may_post(cm, cc->channel_id)) return 0;   /* its managers' and admins' */
    return ocg_composer_ed_len() > 0 || (!ocg_composer_edit_msg() && ocg_composer_ftray_waiting());
}

/* Uploads on their way fill the taskbar button, so a long one can be watched
 * from another window; none clears it. */
static void ftray_taskbar(ocg_window *hwnd, uint64_t done, uint64_t total) {
    /* Told when it changes, not every frame: the platform's taskbar is a call
     * into the shell each time (ITaskbarList3 on Windows). */
    static uint64_t last_done = UINT64_MAX, last_total = UINT64_MAX;
    if (done == last_done && total == last_total) return;
    last_done = done; last_total = total;
    ocg_plat_progress(hwnd->sdl, done, total);
}

int ocg_composer_ftray_here(const ocg_ftray_chip *c) {
    return c->cl == ocg_ui_client() && c->cid == ftray_cid() && (ftray_newmsg() || ocg_ui_sel());
}

int ocg_composer_ftray_waiting(void) {
    for (int i = 0; i < g_n_ftray; i++) if (ocg_composer_ftray_here(&g_ftray[i]) && !g_ftray[i].tag) return 1;
    return 0;
}

/* The files the next message here would carry: this conversation's chips not
 * yet sent (those sending or just sent belong to a message already posted). */
static int ftray_waiting_n(void) {
    int n = 0;
    for (int i = 0; i < g_n_ftray; i++) if (ocg_composer_ftray_here(&g_ftray[i]) && !g_ftray[i].tag) n++;
    return n;
}

static int ftray_count(void) {
    int n = 0;
    for (int i = 0; i < g_n_ftray; i++) if (ocg_composer_ftray_here(&g_ftray[i])) n++;
    return n;
}

static const char *ftray_mime(const char *name);
static void ftray_changed(ocg_window *hwnd);
static ocg_rectf g_ftray_note_r;   /* where the reminder was last drawn */
ocg_rectf ocg_composer_ftray_reminder_rect(void) { return g_ftray_note_r; }

int ocg_composer_ftray_is_image(const ocg_ftray_chip *c) {
    return strncmp(ftray_mime(c->name), "image/", 6) == 0;
}

/* An image here waiting to be sent with no description, while the reminder is on. */
const char *ocg_composer_ftray_reminder(void) {
    if (!ocg_ui_pref_alt_remind()) return NULL;
    for (int i = 0; i < g_n_ftray; i++) {
        const ocg_ftray_chip *c = &g_ftray[i];
        if (ocg_composer_ftray_here(c) && !c->tag && !c->alt[0] && ocg_composer_ftray_is_image(c))
            return "Images without a description are invisible to screen-reader users";
    }
    return NULL;
}

static float ftray_h(void) { return ftray_count() ? FTRAY_H + (ocg_composer_ftray_reminder() ? FTRAY_NOTE_H : 0.0f) : 0.0f; }

float ocg_composer_tray(void) { return ftray_newmsg() ? 0.0f : ftray_h(); }
float ocg_composer_nm_tray(void) { return ftray_newmsg() ? ftray_h() : 0.0f; }

/* At most OCW_ALT_TEXT_MAX bytes, cut where a character starts. */
static void alt_copy(char *dst, size_t cap, const char *src) {
    size_t n = strlen(src);
    if (n > OCW_ALT_TEXT_MAX) {
        n = OCW_ALT_TEXT_MAX;
        while (n && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

void ocg_composer_ftray_describe(ocg_window *hwnd, int i) {
    if (i < 0 || i >= g_n_ftray) return;
    ocg_ftray_chip *c = &g_ftray[i];
    if (!ocg_composer_ftray_here(c) || c->tag || !ocg_composer_ftray_is_image(c)) return;
    ocg_text_field f[1];
    memset(f, 0, sizeof f);
    f[0].kind = OCG_FF_MULTILINE;
    f[0].label = "Description";
    f[0].hint = "What someone who cannot see the image needs to know. Up to 1,000 characters.";
    snprintf(f[0].value, sizeof f[0].value, "%s", c->alt);
    if (!ocg_modal_form_dialog(hwnd, "Describe this image", f, 1)) return;
    /* The dialog may have let the tray change under it. */
    if (i >= g_n_ftray || &g_ftray[i] != c || c->tag) return;
    alt_copy(c->alt, sizeof c->alt, f[0].value);
    ftray_changed(hwnd);
}

/* What the badge needs to know, from the name: a local file has no declared type. */
static const char *ftray_mime(const char *name) {
    const char *e = strrchr(name, '.');
    if (!e) return "";
    if (!SDL_strcasecmp(e, ".png")) return "image/png";
    if (!SDL_strcasecmp(e, ".jpg") || !SDL_strcasecmp(e, ".jpeg")) return "image/jpeg";
    if (!SDL_strcasecmp(e, ".gif")) return "image/gif";
    if (!SDL_strcasecmp(e, ".bmp")) return "image/bmp";
    if (!SDL_strcasecmp(e, ".webp")) return "image/webp";
    if (!SDL_strcasecmp(e, ".mp4") || !SDL_strcasecmp(e, ".webm") || !SDL_strcasecmp(e, ".mov")) return "video/mp4";
    return "";
}

static void ftray_changed(ocg_window *hwnd) {
    if (ocg_composer_tray() != g_ftray_laid) { g_ftray_laid = ocg_composer_tray(); ocg_composer_refit(hwnd); ocg_composer_layout_composer(hwnd); }
    ocg_ui_invalidate();
}

void ocg_composer_ftray_add(ocg_window *hwnd, const char *path) {
    if (!path || !path[0] || ftray_refused()) return;
    if (ftray_waiting_n() >= OCG_FTRAY_MAX || g_n_ftray == OCG_FTRAY_CAP) {
        char t[80];
        snprintf(t, sizeof t, "A message can carry %u files at most.", (unsigned)OCG_FTRAY_MAX);
        ocg_composer_hint(t, 1);
        return;
    }
    struct stat fa;
    if (stat(path, &fa) != 0 || (fa.st_mode & S_IFMT) == S_IFDIR) {
        ocg_composer_hint("That is not a file that can be attached.", 1);
        return;
    }
    uint64_t size = (uint64_t)fa.st_size;
    const char *base = path;
    for (const char *p = path; *p; p++) if (*p == '/' || *p == '\\') base = p + 1;
    if (size > OCW_MAX_ATTACHMENT_SIZE) {
        char t[200], lim[32];
        ocg_ui_human_bytes(OCW_MAX_ATTACHMENT_SIZE, lim, sizeof lim);
        snprintf(t, sizeof t, "%.120s is larger than a message can carry (%s).", base, lim);
        ocg_composer_hint(t, 1);
        return;
    }
    ocg_ftray_chip *c = &g_ftray[g_n_ftray];
    memset(c, 0, sizeof *c);
    snprintf(c->path, sizeof c->path, "%s", path);
    snprintf(c->name, sizeof c->name, "%s", base);
    c->size = size;
    c->cl = ocg_ui_client();
    c->cid = ftray_cid();
    /* An image shows itself. Read once, decoded into the same cache the
     * transcript's thumbnails use, under a key no attachment id can take. */
    if (ocg_draw_mime_is_image(ftray_mime(base)) && size && size <= 8u * 1024u * 1024u) {
        static uint64_t seq;
        FILE *f = fopen(path, "rb");
        uint8_t *d = f ? malloc((size_t)size) : NULL;
        if (d && fread(d, 1, (size_t)size, f) == size) {
            c->thumb = (1ull << 62) | ++seq;
            ocg_draw_thumb_decode(c->thumb, d, (size_t)size);
        }
        free(d);
        if (f) fclose(f);
    }
    g_n_ftray++;
    ftray_changed(hwnd);
}

void ocg_composer_ftray_add_mem(ocg_window *hwnd, const char *name, uint8_t *data, size_t len) {
    if (!data || !len || ftray_refused()) { free(data); return; }
    if (ftray_waiting_n() >= OCG_FTRAY_MAX || g_n_ftray == OCG_FTRAY_CAP) {
        char t[80];
        snprintf(t, sizeof t, "A message can carry %u files at most.", (unsigned)OCG_FTRAY_MAX);
        ocg_composer_hint(t, 1);
        free(data);
        return;
    }
    if (len > OCW_MAX_ATTACHMENT_SIZE) {
        ocg_composer_hint("That image is larger than a message can carry.", 1);
        free(data);
        return;
    }
    ocg_ftray_chip *c = &g_ftray[g_n_ftray];
    memset(c, 0, sizeof *c);
    snprintf(c->name, sizeof c->name, "%s", name);
    c->size = len;
    c->mem = data;
    c->cl = ocg_ui_client();
    c->cid = ftray_cid();
    if (ocg_draw_mime_is_image(ftray_mime(c->name)) && len <= 8u * 1024u * 1024u) {
        static uint64_t seq;
        c->thumb = (1ull << 61) | ++seq;
        ocg_draw_thumb_decode(c->thumb, data, len);
    }
    g_n_ftray++;
    ftray_changed(hwnd);
}

static void ftray_drop(int i) {
    if (i < 0 || i >= g_n_ftray) return;
    free(g_ftray[i].mem);
    memmove(&g_ftray[i], &g_ftray[i + 1], (size_t)(g_n_ftray - i - 1) * sizeof g_ftray[0]);
    g_n_ftray--;
}

static int ftray_post_ix(oca_client *cl, uint64_t tag) {
    for (int i = 0; i < g_n_ftray_posts; i++)
        if (g_ftray_posts[i].cl == cl && g_ftray_posts[i].tag == tag) return i;
    return -1;
}

static void ftray_post_forget(int i) {
    if (i < 0) return;
    free(g_ftray_posts[i].text);
    memmove(&g_ftray_posts[i], &g_ftray_posts[i + 1], (size_t)(g_n_ftray_posts - i - 1) * sizeof g_ftray_posts[0]);
    g_n_ftray_posts--;
}

void ocg_composer_text_back(ocg_window *hwnd, oca_client *cl, uint64_t cid, uint64_t root, const char *t) {
    if (!t || !t[0]) return;
    const oca_model *m = oca_client_model(cl);
    if (cl == ocg_ui_client() && m && !ftray_newmsg() && ocg_composer_ed_len() == 0 &&
        (root ? m->thread_open && m->thread_channel == cid && m->thread_parent == root : !m->thread_open && cid == ocg_ui_sel())) {
        ocg_composer_ed_set_md(t);
        ocg_composer_ed_changed(hwnd);
    } else if (m) {
        const char *had = oca_model_draft(m, cid, root);
        if (!had || !had[0]) {
            oca_client_set_draft(cl, cid, root, t);
            oca_model_draft_local((oca_model *)m, cid, root, t);
        }
    }
}

/* The files waiting under `from`, posted to `cid` (into thread `root`) with
 * `text`: 1 if it went. */
static int ftray_post(uint64_t from, uint64_t cid, uint64_t root, const char *text, int also) {
    if (!ocg_ui_client() || g_n_ftray_posts == OCG_FTRAY_MAX) return 0;
    oca_post_item items[OCG_FTRAY_MAX];
    int ix[OCG_FTRAY_MAX], n = 0;
    memset(items, 0, sizeof items);
    for (int i = 0; i < g_n_ftray; i++) {
        ocg_ftray_chip *c = &g_ftray[i];
        if (c->cl != ocg_ui_client() || c->cid != from || c->tag) continue;
        ix[n] = i;
        if (c->mem) { items[n].data = c->mem; items[n].len = (size_t)c->size; items[n].name = c->name; }
        else items[n].path = c->path;
        items[n].alt = c->alt[0] ? c->alt : NULL;
        n++;
    }
    if (!n) return 0;
    uint64_t tag = oca_client_post_items(ocg_ui_client(), cid, root, items, (size_t)n, text, also);
    if (!tag) { ocg_feedback_failed("Those files could not be sent."); return 0; }
    for (int k = 0; k < n; k++) {
        ocg_ftray_chip *c = &g_ftray[ix[k]];
        c->tag = tag; c->ix = (uint8_t)k; c->failed = 0; c->shown = 0; c->done_at = 0;
        if (from & FTRAY_HELD) c->cid = cid;      /* shown there on its way, or back there if it fails */
    }
    g_ftray_posts[g_n_ftray_posts].cl = ocg_ui_client();
    g_ftray_posts[g_n_ftray_posts].tag = tag;
    g_ftray_posts[g_n_ftray_posts].cid = cid;
    g_ftray_posts[g_n_ftray_posts].root = root;
    g_ftray_posts[g_n_ftray_posts].text = strdup(text ? text : "");
    g_n_ftray_posts++;
    return 1;
}

int ocg_composer_ftray_post(const char *text) {
    const oca_model *m = ocg_ui_model();
    if (!ocg_ui_sel() || !m) return 0;
    uint64_t root = m->thread_open ? m->thread_parent : 0;
    return ftray_post(ocg_ui_sel(), m->thread_open ? m->thread_channel : ocg_ui_sel(), root, text, root ? ocg_composer_also_chan() : 0);
}

static int ftray_move(uint64_t from, uint64_t to) {
    int n = 0;
    for (int i = 0; i < g_n_ftray; i++)
        if (g_ftray[i].cid == from && !g_ftray[i].tag) { g_ftray[i].cid = to; n++; }
    return n;
}

void ocg_composer_ftray_nm_hold(uint64_t cid) {
    if (ftray_move(0, FTRAY_HELD | cid)) ocg_ui_invalidate();
}
void ocg_composer_ftray_nm_opened(uint64_t cid) { ftray_move(FTRAY_HELD, FTRAY_HELD | cid); }
void ocg_composer_ftray_nm_back(uint64_t held, uint64_t to) {
    if (ftray_move(FTRAY_HELD | held, to)) ocg_composer_layout_composer(ocg_bars_main());
}

int ocg_composer_ftray_nm_post(uint64_t cid, const char *text) {
    int n = 0;
    for (int i = 0; i < g_n_ftray; i++) if (g_ftray[i].cl == ocg_ui_client() && g_ftray[i].cid == (FTRAY_HELD | cid)) n++;
    if (!n) return 0;
    if (!ftray_post(FTRAY_HELD | cid, cid, 0, text, 0)) {
        ftray_move(FTRAY_HELD | cid, cid);           /* waiting in that conversation, and the words with them */
        ocg_composer_text_back(ocg_bars_main(), ocg_ui_client(), cid, 0, text);
    }
    return 1;
}

/* A post that did not go: its files wait again, the one it stopped at marked,
 * and its text comes back (ocg_composer_text_back). */
static void ftray_unpost(ocg_window *hwnd, oca_client *cl, uint64_t tag, int failed_ix) {
    for (int i = 0; i < g_n_ftray; i++)
        if (g_ftray[i].cl == cl && g_ftray[i].tag == tag) {
            g_ftray[i].failed = failed_ix >= 0 && g_ftray[i].ix == failed_ix;
            g_ftray[i].tag = 0; g_ftray[i].shown = 0; g_ftray[i].done_at = 0;
        }
    int p = ftray_post_ix(cl, tag);
    if (p < 0) return;
    ocg_composer_text_back(hwnd, cl, g_ftray_posts[p].cid, g_ftray_posts[p].root, g_ftray_posts[p].text);
    ftray_post_forget(p);
}

/* Whether the message this chip's post makes is written, and its answer waited for: the daemon may have it already,
 * so there is no taking it back. The state then says a file past the last (post_written, oca/net.c). */
static int ftray_written(const ocg_ftray_chip *c) {
    const oca_xfer_state *st = c->tag ? oca_model_xfer(oca_client_model(c->cl), c->tag) : NULL;
    if (!st || st->phase) return 0;
    for (int i = 0; i < g_n_ftray; i++)
        if (g_ftray[i].cl == c->cl && g_ftray[i].tag == c->tag && g_ftray[i].ix >= st->file) return 0;
    return 1;
}

void ocg_composer_ftray_remove(ocg_window *hwnd, int i) {
    if (i < 0 || i >= g_n_ftray || ftray_written(&g_ftray[i])) return;
    uint64_t tag = g_ftray[i].tag;
    oca_client *cl = g_ftray[i].cl;
    if (tag && !g_ftray[i].done_at) {
        oca_client_cancel_transfer(cl, tag);
        ftray_drop(i);
        ftray_unpost(hwnd, cl, tag, -1);
    } else if (!tag) {
        ftray_drop(i);
    }
    ftray_changed(hwnd);
}

int ocg_composer_ftray_state(const oca_model *m, const ocg_ftray_chip *c, float *frac) {
    const oca_xfer_state *st = oca_model_xfer(m, c->tag);
    *frac = 0;
    if (!st) return 0;
    if (st->phase == 1) { *frac = 1; return 2; }
    if (c->ix < st->file) { *frac = 1; return 1; }
    if (c->ix > st->file) return 0;
    if (st->total) *frac = (float)((double)st->done / (double)st->total);
    return 1;
}

void ocg_composer_ftray_tick(ocg_window *hwnd) {
    int moving = 0;
    uint64_t now = ocg_ui_now_ms();
#ifdef OC_HARNESS
    const int reduced = 1;   /* a bar eases a step a frame; a driven client's frames are as many as its driver's waits took */
#else
    const int reduced = ocg_ui_motion_reduced();
#endif
    /* What failed first, since giving a post back changes the chips. */
    for (int i = 0; i < g_n_ftray; i++) {
        ocg_ftray_chip *c = &g_ftray[i];
        if (!c->tag || c->done_at) continue;
        const oca_xfer_state *st = oca_model_xfer(oca_client_model(c->cl), c->tag);
        if (st && st->phase == 2) { ftray_unpost(hwnd, c->cl, c->tag, st->file); i = -1; moving = 1; }
    }
    uint64_t sum_done = 0, sum_total = 0;
    for (int i = 0; i < g_n_ftray; i++) {
        ocg_ftray_chip *c = &g_ftray[i];
        if (!c->tag) continue;
        float target;
        if (ocg_composer_ftray_state(oca_client_model(c->cl), c, &target) == 2 && !c->done_at) c->done_at = now;
        c->shown = ocg_motion_ease(c->shown, target, reduced);   /* at once when reduced */
        sum_total += c->size;
        sum_done += (uint64_t)((double)c->size * (double)target);
        moving = 1;
    }
    for (int i = 0; i < g_n_ftray;) {
        if (g_ftray[i].done_at && now - g_ftray[i].done_at > FTRAY_DONE_MS) {
            ftray_post_forget(ftray_post_ix(g_ftray[i].cl, g_ftray[i].tag));
            ftray_drop(i);
            moving = 1;
        } else i++;
    }
    ftray_taskbar(hwnd, sum_done, sum_total);
    if (ocg_composer_tray() != g_ftray_laid) { g_ftray_laid = ocg_composer_tray(); ocg_composer_refit(hwnd); ocg_composer_layout_composer(hwnd); moving = 1; }
    if (moving) ocg_ui_invalidate();
}

void ocg_composer_ftray_forget(oca_client *cl) {
    for (int i = 0; i < g_n_ftray;) if (g_ftray[i].cl == cl) ftray_drop(i); else i++;
    for (int i = 0; i < g_n_ftray_posts;) if (g_ftray_posts[i].cl == cl) ftray_post_forget(i); else i++;
}

/* `s` shortened with an ellipsis to fit `w`. */
static void ftray_fit(const char *s, ocg_fmtw *fmt, float w, char *out, size_t cap) {
    snprintf(out, cap, "%s", s);
    if (ocg_draw_text_width(out, fmt) <= w) return;
    size_t n = strlen(out);
    while (n > 0) {
        do n--; while (n > 0 && ((unsigned char)out[n] & 0xC0) == 0x80);
        if (n + 4 > cap) continue;
        memcpy(out + n, "\xE2\x80\xA6", 4);
        if (ocg_draw_text_width(out, fmt) <= w) return;
    }
}

void ocg_composer_ftray_draw(ocg_gfx *rt, float bx0, float by0, float bx1) {
    const oca_model *m = ocg_ui_model();
    uint64_t now = ocg_ui_now_ms();
    const int reduced = ocg_ui_motion_reduced();   /* nothing here moves (REQ-269) */
    float x = bx0 + OCG_COMPOSER_PAD, y = by0 + (FTRAY_H - FTRAY_CHIP_H) / 2 + OCG_UIS(2);
    float right = bx1 - OCG_COMPOSER_PAD, gap = OCG_UIS(8);
    int shown = 0, total = 0, here = ftray_count();
    float cw = here ? (right - x - gap * (float)(here - 1)) / (float)here : FTRAY_CHIP_W;
    if (cw > FTRAY_CHIP_W) cw = FTRAY_CHIP_W;
    if (cw < FTRAY_CHIP_MIN) cw = FTRAY_CHIP_MIN;
    for (int i = 0; i < g_n_ftray; i++) {
        ocg_ftray_chip *c = &g_ftray[i];
        c->r = c->x = c->a = ocg_draw_rf(0, 0, 0, 0);
        if (!ocg_composer_ftray_here(c)) continue;
        total++;
        /* Room for this chip, and for the "+N" pill if any are left after it. */
        float need = cw + (total < here ? OCG_UIS(52) : 0);
        if (x + need > right + 0.5f && shown) continue;
        shown++;
        ocg_rectf r = ocg_draw_rf(x, y, x + cw, y + FTRAY_CHIP_H);
        if (r.right > right) r.right = right;
        c->r = r;
        x = r.right + gap;
        float frac = 0;
        int st = c->tag && m ? ocg_composer_ftray_state(m, c, &frac) : -1;   /* -1 waiting for Send */
        int done = c->done_at != 0;
        ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_BASE);
        ocg_draw_stroke_round(rt, r, OCG_R_CONTROL, c->failed ? OCG_COL_DANGER : done ? OCG_COL_ONLINE : OCG_COL_BORDER,
                     c->failed || done ? 1.5f : 1.0f);

        /* The picture, or the type badge the Files view uses. */
        float pic = FTRAY_CHIP_H - OCG_UIS(12);
        ocg_rectf pr = ocg_draw_rf(r.left + OCG_UIS(6), r.top + OCG_UIS(6), r.left + OCG_UIS(6) + pic, r.top + OCG_UIS(6) + pic);
        unsigned iw = 0, ih = 0;
        ocg_gfx_tex *tex = c->thumb ? ocg_draw_thumb_get(rt, c->thumb, &iw, &ih) : NULL;
        if (tex) {
            ocg_gfx_tex_draw(rt, tex, ocg_draw_gr(pr), OCG_R_CONTROL, 1.0f);
            ocg_draw_stroke_round(rt, pr, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        } else {
            ocg_draw_file_badge_named(rt, c->name, ftray_mime(c->name), 0, 0, pr);
        }
        if (done) {
            /* A green disc with a tick, over the picture. */
            float cx = (pr.left + pr.right) / 2, cy = (pr.top + pr.bottom) / 2, rr = pic * 0.32f;
            float a = reduced ? 1.0f : (float)(now - c->done_at) / 150.0f; if (a > 1) a = 1;
            ocg_gfx_ellipse(rt, cx, cy, rr, rr, OCG_COL_ONLINE, a);
            ocg_gfx_line(rt, cx - rr * 0.45f, cy + rr * 0.02f, cx - rr * 0.1f, cy + rr * 0.38f, 2.0f, 0xFFFFFF, a);
            ocg_gfx_line(rt, cx - rr * 0.1f, cy + rr * 0.38f, cx + rr * 0.5f, cy - rr * 0.35f, 2.0f, 0xFFFFFF, a);
        }

        /* Name, and what is happening to it. */
        float tx = pr.right + OCG_UIS(8), tr = r.right - OCG_UIS(26);
        char line[160];
        ftray_fit(c->name, ocg_draw_meta(), tr - tx, line, sizeof line);
        ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(tx, r.top + OCG_UIS(5), tr, r.top + OCG_UIS(22)), OCG_COL_TEXT);
        char sz[32], sub[96];
        ocg_ui_human_bytes(c->size, sz, sizeof sz);
        uint32_t subc = OCG_COL_MUTED;
        if (c->failed)       { snprintf(sub, sizeof sub, "Not sent \xC2\xB7 Send to try again"); subc = OCG_COL_DANGER; }
        else if (done)       snprintf(sub, sizeof sub, "Sent");
        else if (st == 0)    snprintf(sub, sizeof sub, "Waiting\xE2\x80\xA6");
        else if (st == 1 && frac >= 1.0f) snprintf(sub, sizeof sub, "Uploaded \xC2\xB7 %s", sz);
        else if (st == 1) {
            char dn[32];
            ocg_ui_human_bytes((uint64_t)((double)c->size * frac), dn, sizeof dn);
            snprintf(sub, sizeof sub, "%d%% \xC2\xB7 %s of %s", (int)(frac * 100.0f + 0.5f), dn, sz);
        } else snprintf(sub, sizeof sub, "%s", sz);
        if (st == -1 && !c->failed && ocg_composer_ftray_is_image(c)) {
            /* An image waiting for Send: its description, to add or edit. */
            snprintf(sub, sizeof sub, "%s", c->alt[0] ? "Edit description" : "Add description");
            subc = OCG_COL_ACCENT;
        }
        ftray_fit(sub, ocg_draw_meta(), r.right - OCG_UIS(8) - tx, line, sizeof line);
        ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(tx, r.top + OCG_UIS(21), r.right - OCG_UIS(8), r.top + OCG_UIS(38)), subc);
        if (subc == OCG_COL_ACCENT) {
            float lw = ocg_draw_text_width(line, ocg_draw_meta());
            c->a = ocg_draw_rf(tx, r.top + OCG_UIS(21), tx + lw, r.top + OCG_UIS(38));
        }

        /* The bar: a pill that eases toward the real figure, with a soft light
         * sweeping along what is filled while the file is moving. With motion
         * reduced the bar shows the figure at once, the waiting track holds one
         * strength, and there is no light. */
        if (c->tag) {
            ocg_rectf track = ocg_draw_rf(tx, r.bottom - OCG_UIS(8), r.right - OCG_UIS(10), r.bottom - OCG_UIS(4));
            float rad = (track.bottom - track.top) / 2;
            ocg_draw_fill_round_a(rt, track, rad, OCG_COL_BORDER, st == 0 ? ocg_motion_pulse(now, reduced) : 1.0f);
            float fw = (track.right - track.left) * c->shown;
            if (fw > rad * 2 || (fw > 0 && done)) {
                ocg_rectf fill_r = ocg_draw_rf(track.left, track.top, track.left + (fw > rad * 2 ? fw : rad * 2), track.bottom);
                ocg_draw_fill_round(rt, fill_r, rad, done ? OCG_COL_ONLINE : OCG_COL_ACCENT);
                if (st == 1 && !done && !reduced) {
                    float span = fill_r.right - fill_r.left, sw = OCG_UIS(28);
                    float ph = (float)(now % 1200) / 1200.0f;
                    float sx = fill_r.left - sw + (span + sw) * ph;
                    ocg_gfx_clip_push(rt, ocg_draw_gr(fill_r));
                    ocg_gfx_fill_round(rt, ocg_draw_gr(ocg_draw_rf(sx, fill_r.top, sx + sw, fill_r.bottom)), rad, 0xFFFFFF, 0.35f);
                    ocg_gfx_clip_pop(rt);
                }
            }
        }

        /* × : remove, or cancel the post it is in. Nothing to press once its message has gone. */
        if (!done && !ftray_written(c)) {
            float xs = OCG_UIS(18);
            ocg_rectf xb = ocg_draw_rf(r.right - xs - OCG_UIS(4), r.top + OCG_UIS(4), r.right - OCG_UIS(4), r.top + OCG_UIS(4) + xs);
            c->x = xb;
            int hov = !ocg_ui_pointer_blocked() && ocg_draw_in_rect(xb, (float)ocg_draw_mouse_x(), (float)ocg_draw_mouse_y());
            if (hov) ocg_draw_fill_round(rt, xb, xs / 2, OCG_COL_HOVER);
            float cx = (xb.left + xb.right) / 2, cy = (xb.top + xb.bottom) / 2, d = xs * 0.2f;
            uint32_t ink = hov ? OCG_COL_TEXT : OCG_COL_MUTED;
            ocg_gfx_line(rt, cx - d, cy - d, cx + d, cy + d, 1.6f, ink, 1.0f);
            ocg_gfx_line(rt, cx - d, cy + d, cx + d, cy - d, 1.6f, ink, 1.0f);
        }
    }
    const char *note = ocg_composer_ftray_reminder();
    g_ftray_note_r = ocg_draw_rf(0, 0, 0, 0);
    if (note) {
        g_ftray_note_r = ocg_draw_rf(bx0 + OCG_COMPOSER_PAD, by0 + FTRAY_H - OCG_UIS(2), bx1 - OCG_COMPOSER_PAD, by0 + FTRAY_H + FTRAY_NOTE_H);
        ocg_draw_text(rt, note, ocg_draw_meta(), g_ftray_note_r, OCG_COL_MUTED);
    }
    g_ftray_more = total - shown;
    if (g_ftray_more > 0) {
        char more[16];
        snprintf(more, sizeof more, "+%d", g_ftray_more);
        ocg_rectf mr = ocg_draw_rf(x, y + (FTRAY_CHIP_H - OCG_UIS(24)) / 2, x + OCG_UIS(44), y + (FTRAY_CHIP_H + OCG_UIS(24)) / 2);
        ocg_draw_fill_round(rt, mr, OCG_UIS(12), OCG_COL_HOVER);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, more, ocg_draw_meta(), ocg_draw_rf(mr.left, mr.top + OCG_UIS(3), mr.right, mr.bottom), OCG_COL_MUTED);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
    }
}

void ocg_composer_ooo_note_refresh(void) {
    uint64_t now = (uint64_t)ocg_ui_app_time() * 1000u;
    if (!ocg_composer_ooo_note_dirty && g_ooo_note_sel == ocg_ui_sel() && now - g_ooo_note_at < 1000) return;
    ocg_composer_ooo_note_dirty = 0; g_ooo_note_sel = ocg_ui_sel(); g_ooo_note_at = now;
    ocg_composer_ooo_note[0] = '\0';
    const oca_model *m = ocg_ui_model();
    if (!m) return;
    int newmsg = ocg_ui_view() == OCG_VIEW_NEWMSG;
    if (!newmsg && !ocg_ui_sel()) return;
    char *draft = ocg_composer_ed_md_all();
    /* A new message: whoever it is to, from its chips, before anyone it
     * mentions; a conversation: its other person, or someone mentioned. */
    const oca_member *u = newmsg ? ocg_composer_tgt_ooo_member(m, now) : NULL;
    if (!u) u = oca_model_ooo_for_compose(m, newmsg ? 0 : ocg_ui_sel(), draft ? draft : "", now);
    free(draft);
    if (!u) return;
    char lbl[96];
    oca_model_ooo_label(u, lbl, sizeof lbl);
    const char *until = strstr(lbl, "until ");
    snprintf(ocg_composer_ooo_note, sizeof ocg_composer_ooo_note, "%s is out of office %s.%s%s",
             u->label[0] ? u->label : u->name, until ? until : "", u->ooo_message[0] ? " " : "", u->ooo_message);
}

int ocg_composer_ftray_click(ocg_window *hwnd, float x, float y) {
    for (int i = 0; i < g_n_ftray; i++)
        if (ocg_composer_ftray_here(&g_ftray[i]) && ocg_draw_in_rect(g_ftray[i].x, x, y)) { ocg_composer_ftray_remove(hwnd, i); return 1; }
    for (int i = 0; i < g_n_ftray; i++)
        if (ocg_composer_ftray_here(&g_ftray[i]) && ocg_draw_in_rect(g_ftray[i].a, x, y)) { ocg_composer_ftray_describe(hwnd, i); return 1; }
    for (int i = 0; i < g_n_ftray; i++)
        if (ocg_composer_ftray_here(&g_ftray[i]) && ocg_draw_in_rect(g_ftray[i].r, x, y)) return 1;   /* the chip is not a hole */
    return 0;
}

/* Preview, or Edit while previewing: in the formatting row, or without one in
 * the action row. */
static void preview_btn_draw(ocg_gfx *rt, const char *label) {
    int hot = ocg_draw_in_rect(g_preview_btn, ocg_draw_mouse_x(), ocg_draw_mouse_y());
    if (ocg_draw_preview()) ocg_draw_fill_round(rt, g_preview_btn, OCG_R_CONTROL, OCG_COL_ACCENT);
    else if (hot)  ocg_draw_fill_round(rt, g_preview_btn, OCG_R_CONTROL, OCG_COL_HOVER);
    ocg_draw_meta()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, label, ocg_draw_meta(), g_preview_btn,
              ocg_draw_preview() ? OCG_COL_ON_ACCENT : hot ? OCG_COL_TEXT : OCG_COL_MUTED);
    ocg_draw_meta()->align = ST_ALIGN_LEFT;
}

void ocg_composer_also_label(const oca_model *m, char *out, size_t cap) {
    const oca_channel *c = oca_model_channel((oca_model *)m, m->thread_channel);
    if (c && c->kind != OCW_CHANNEL_KIND_DM && c->name && c->name[0]) snprintf(out, cap, "Also send to #%s", c->name);
    else snprintf(out, cap, "Also send to this conversation");
}

void ocg_composer_draw_composer(ocg_gfx *rt, float x0, float w, float h) {
    float top = h - ocg_emoji_composer_h();
    ocg_draw_fill(rt, ocg_draw_rf(x0, top, x0 + w, h), OCG_COL_BASE);

    /* A bordered, rounded input container the composer lives inside (Slack-style),
     * so the ocg_field reads as a real control rather than a naked line of text. */
    float bx0 = x0 + 20, bx1 = x0 + w - 20;
    ocg_rectf cbox, cfield; float cy_act;
    ocg_composer_geom(bx0, bx1, h, &cbox, &cfield, &cy_act);
    float by0 = cbox.top, by1 = cbox.bottom;
    ocg_draw_fill_round(rt, ocg_draw_rf(bx0, by0, bx1, by1), OCG_R_CONTROL, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, ocg_draw_rf(bx0, by0, bx1, by1), OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);

    if (ocg_composer_tray() > 0) ocg_composer_ftray_draw(rt, bx0, by0, bx1);
    /* A preview belongs to the conversation it was opened in. */
    if (ocg_draw_preview() && ocg_composer_preview_ch != ocg_ui_sel()) ocg_draw_preview_set(0);
    g_preview_btn = ocg_draw_rf(0, 0, 0, 0);
    if (ocg_composer_toolbar_on()) {
        /* Preview, or Edit while previewing, at the toolbar's right end. The
         * formatting buttons act on the field, so while it is hidden they are
         * not offered. */
        const char *pl = ocg_draw_preview() ? "Edit" : "Preview";
        float pw = ocg_draw_text_width(pl, ocg_draw_meta()) + 20, sq = OCG_COMPOSER_BTN;
        float py = by0 + ocg_composer_tray() + (OCG_COMPOSER_TB - sq) / 2;
        g_preview_btn = ocg_draw_rf(bx1 - OCG_COMPOSER_PAD - pw, py, bx1 - OCG_COMPOSER_PAD, py + sq);
        preview_btn_draw(rt, pl);
        if (ocg_draw_preview()) { for (int i = 0; i < OCG_FMT_COUNT; i++) ocg_composer_fmt_btn()[i] = ocg_draw_rf(0, 0, 0, 0); ocg_composer_fmt_hover_set(-1); }
        else ocg_composer_draw_fmt_toolbar(rt, bx0, by0 + ocg_composer_tray(), g_preview_btn.left - 8);
    }
    else { for (int i = 0; i < OCG_FMT_COUNT; i++) ocg_composer_fmt_btn()[i] = ocg_draw_rf(0, 0, 0, 0); ocg_composer_fmt_hover_set(-1); }

    /* The ACTION ROW, along the bottom of the box under the text — Slack's
     * arrangement. The ocg_field above it is the full width of the box. */
    float sq = OCG_COMPOSER_BTN;
    float cy = cy_act;

    /* The same start and pitch as the formatting row above (ocg_composer_row_x). */
    float rx = ocg_composer_row_x(bx0), pitch = OCG_COMPOSER_PITCH;
    ocg_composer_attach_btn_set(ACT_AT(0));

    /* A monochrome line icon, not a colour glyph: this is chrome, and it sat
     * next to a grey "+" and a grey paper plane as the only coloured control in
     * the whole shell. Colour is for content — messages, reactions, and the
     * glyphs you pick in the picker. */
    /* Record a video message (REQ-162), beside attach: shown only where there is
     * a camera, since a button that can only fail is worse than none. */
    int vcam = ocg_ui_have_camera();
    ocg_composer_video_btn_set(vcam ? ACT_AT(1) : ocg_draw_rf(0, 0, 0, 0));
    /* Record an audio clip (REQ-273) beside it, where there is a microphone. */
    int vmic = ocg_ui_have_mic();
    ocg_composer_audio_btn_set(vmic ? ACT_AT(1 + vcam) : ocg_draw_rf(0, 0, 0, 0));
    int vk = (vcam ? 1 : 0) + (vmic ? 1 : 0);
    ocg_composer_emoji_btn_set(ACT_AT(1 + vk));

    /* Mention. The '@' trigger already worked when typed; ARCH-82 says the GUI
     * is affordance-driven, so it needs to be visible too.
     *
     * The left cluster yields to Send rather than growing under it: on a narrow
     * window at a large scale the three of them plus the send button are wider
     * than the box, and @ ended up beneath Send — caught as
     * composer.mention+composer.send. Send is the one that must always
     * be there, so the optional icons drop off from the right. */
    float left_limit = bx1 - OCG_COMPOSER_GUTTER - sq - OCG_UIS(30);
    /* With no formatting row (plain text), Preview sits just before Send, and
     * the left cluster yields to it as it does to Send. */
    if (!ocg_composer_toolbar_on()) {
        const char *pl = ocg_draw_preview() ? "Edit" : "Preview";
        float pw = ocg_draw_text_width(pl, ocg_draw_meta()) + 20;
        if (left_limit - pw - OCG_UIS(4) > ocg_composer_row_x(bx0)) {
            g_preview_btn = ocg_draw_rf(left_limit - pw, cy, left_limit, cy + sq);
            preview_btn_draw(rt, pl);
            left_limit -= pw + OCG_UIS(4);
        }
    }
    /* "Also send to #channel" while the box replies in a thread (REQ-062),
     * just before Send, as Preview is; the left icons yield to it. */
    g_also_btn = ocg_draw_rf(0, 0, 0, 0);
    {
        const oca_model *am = ocg_ui_model();
        if (am && am->thread_open) {
            if (g_also_for != am->thread_parent) { ocg_composer_also_chan_set(0); g_also_for = am->thread_parent; }
            char al[160];
            ocg_composer_also_label(am, al, sizeof al);
            float box = OCG_UIS(14.0f), aw = box + OCG_UIS(6.0f) + ocg_draw_text_width(al, ocg_draw_meta()) + OCG_UIS(8.0f);
            if (left_limit - aw - OCG_UIS(4) > ocg_composer_row_x(bx0) + OCG_COMPOSER_PITCH) {
                g_also_btn = ocg_draw_rf(left_limit - aw, cy, left_limit, cy + sq);
                int hot = ocg_draw_in_rect(g_also_btn, ocg_draw_mouse_x(), ocg_draw_mouse_y()) && !ocg_ui_pointer_blocked();
                if (hot) ocg_draw_fill_round(rt, g_also_btn, OCG_R_CONTROL, OCG_COL_HOVER);
                float bx = g_also_btn.left + OCG_UIS(4.0f), byy = cy + (sq - box) / 2;
                ocg_rectf chk = ocg_draw_rf(bx, byy, bx + box, byy + box);
                if (ocg_composer_also_chan()) {
                    ocg_draw_fill_round(rt, chk, OCG_R_CONTROL, OCG_COL_ACCENT);
                    ocg_draw_meta()->align = ST_ALIGN_CENTER;
                    ocg_draw_text(rt, "\u2713", ocg_draw_meta(), chk, OCG_COL_ON_ACCENT);
                    ocg_draw_meta()->align = ST_ALIGN_LEFT;
                } else {
                    ocg_draw_stroke_round(rt, chk, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
                }
                ocg_draw_text(rt, al, ocg_draw_meta(), ocg_draw_rf(chk.right + OCG_UIS(6.0f), cy, g_also_btn.right, cy + sq), OCG_COL_MUTED);
                left_limit -= aw + OCG_UIS(4);
            }
        } else {
            ocg_composer_also_chan_set(0); g_also_for = 0;
        }
    }
    ocg_composer_at_btn_set(ACT_AT(2 + vk));
    if (ocg_composer_at_btn().right > left_limit) ocg_composer_at_btn_set(ocg_draw_rf(0, 0, 0, 0));
    /* Voice input after @, and only where the daemon offers it: a button that can
     * only be refused is worse than none. Free talk also needs somewhere it may
     * post. They drop off before @ does, being further right. */
    /* Insert a time (MARKDOWN.md §1c) after @: a time written so each reader
     * sees it in their own zone. */
    ocg_composer_time_btn_set(ACT_AT(3 + vk));
    ocg_composer_mic_btn_set(ocg_draw_rf(0, 0, 0, 0)); ocg_composer_freetalk_btn_set(ocg_draw_rf(0, 0, 0, 0));
    if (ocg_composer_dict_offered()) {
        ocg_composer_mic_btn_set(ACT_AT(4 + vk));
        if (ocg_composer_dict_free_offered()) ocg_composer_freetalk_btn_set(ACT_AT(5 + vk));
    }
    /* An encrypted DM takes no file, no video and no voice input (the server
     * would hear it): emoji and @ only. */
    if (ocg_ui_conv_is_e2e()) {
        ocg_composer_attach_btn_set(ocg_draw_rf(0, 0, 0, 0)); ocg_composer_video_btn_set(ocg_draw_rf(0, 0, 0, 0));
        ocg_composer_audio_btn_set(ocg_draw_rf(0, 0, 0, 0));
        ocg_composer_mic_btn_set(ocg_draw_rf(0, 0, 0, 0)); ocg_composer_freetalk_btn_set(ocg_draw_rf(0, 0, 0, 0));
        ocg_composer_emoji_btn_set(ACT_AT(0));
        ocg_composer_at_btn_set(ACT_AT(1));
        ocg_composer_time_btn_set(ACT_AT(2));
        if (ocg_composer_at_btn().right > left_limit) ocg_composer_at_btn_set(ocg_draw_rf(0, 0, 0, 0));
    }
#undef ACT_AT
    if (ocg_composer_time_btn().right > left_limit) ocg_composer_time_btn_set(ocg_draw_rf(0, 0, 0, 0));
    if (ocg_composer_freetalk_btn().right > left_limit) ocg_composer_freetalk_btn_set(ocg_draw_rf(0, 0, 0, 0));
    if (ocg_composer_mic_btn().right > left_limit) ocg_composer_mic_btn_set(ocg_draw_rf(0, 0, 0, 0));
    if (ocg_composer_audio_btn().right > left_limit) ocg_composer_audio_btn_set(ocg_draw_rf(0, 0, 0, 0));
    if (ocg_composer_video_btn().right > left_limit) ocg_composer_video_btn_set(ocg_draw_rf(0, 0, 0, 0));
    if (ocg_composer_attach_btn().right > left_limit) ocg_composer_attach_btn_set(ocg_draw_rf(0, 0, 0, 0));
    if (ocg_composer_emoji_btn().right > left_limit) ocg_composer_emoji_btn_set(ocg_draw_rf(0, 0, 0, 0));
    /* Hover, as every other button in the shell has: the plate under the icon
     * the pointer is on, before the icons are drawn over it. */
    if (!ocg_ui_pointer_blocked()) {
        const ocg_rectf *cb[] = { ocg_composer_attach_btn_ref(), ocg_composer_video_btn_ref(), ocg_composer_emoji_btn_ref(), ocg_composer_at_btn_ref(),
                              ocg_composer_mic_btn_ref(), ocg_composer_freetalk_btn_ref(), ocg_composer_audio_btn_ref() };
        for (int i = 0; i < 7; i++)
            if (cb[i]->right > cb[i]->left && ocg_draw_in_rect(*cb[i], (float)ocg_draw_mouse_x(), (float)ocg_draw_mouse_y()))
                ocg_draw_fill_round(rt, *cb[i], OCG_R_CONTROL, OCG_COL_HOVER);
    }
    if (ocg_composer_video_btn().right > ocg_composer_video_btn().left)
        ocg_draw_lucide(rt, OCP_ICON_VIDEO, ocg_composer_glyph(ocg_composer_video_btn()), OCG_COL_MUTED);
    if (ocg_composer_audio_btn().right > ocg_composer_audio_btn().left)
        ocg_draw_lucide(rt, OCP_ICON_VOICEMAIL, ocg_composer_glyph(ocg_composer_audio_btn()), OCG_COL_MUTED);
    if (ocg_composer_attach_btn().right > ocg_composer_attach_btn().left)
        ocg_draw_lucide(rt, OCP_ICON_PLUS, ocg_composer_glyph(ocg_composer_attach_btn()), OCG_COL_MUTED);
    /* A monochrome line icon, not a colour glyph: this is chrome, and it sat next
     * to a grey "+" and a grey paper plane as the only coloured control in the
     * whole shell. Colour is for content. */
    if (ocg_composer_emoji_btn().right > ocg_composer_emoji_btn().left)
        ocg_draw_lucide(rt, OCP_ICON_SMILE, ocg_composer_glyph(ocg_composer_emoji_btn()), OCG_COL_MUTED);
    if (ocg_composer_at_btn().right > ocg_composer_at_btn().left)
        ocg_draw_lucide(rt, OCP_ICON_AT, ocg_composer_glyph(ocg_composer_at_btn()), OCG_COL_MUTED);
    if (ocg_composer_time_btn().right > ocg_composer_time_btn().left) {
        if (ocg_draw_in_rect(ocg_composer_time_btn(), ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round(rt, ocg_composer_time_btn(), OCG_R_CONTROL, OCG_COL_HOVER);
        ocg_draw_lucide(rt, OCP_ICON_CALENDAR, ocg_composer_glyph(ocg_composer_time_btn()), OCG_COL_MUTED);
    }
    {
        uint8_t dm = ocg_composer_dict() ? ocvo_dictate_mode(ocg_composer_dict()) : 0xFF;
        ocg_composer_dict_draw_btn(rt, ocg_composer_mic_btn(), OCP_ICON_MIC, dm == OCW_STT_MODE_PTT, OCG_COL_DANGER);
        ocg_composer_dict_draw_btn(rt, ocg_composer_freetalk_btn(), OCP_ICON_FREETALK, dm == OCW_STT_MODE_FREE, OCG_COL_ACCENT);
    }

    /* THE FIELD. Between the left buttons and Send, at the rect
     * ocg_composer_layout_composer computed — the same rect ed_hit tests against, so what you
     * click is what you see. */
    if (cfield.right > cfield.left) { if (ocg_draw_preview()) preview_draw(rt, cfield); else ocg_composer_ed_draw(rt, cfield); }
    ocg_composer_cmp_hint_anchor = cbox;
    ocg_composer_cmp_hint_below = 0;                  /* the conversation's composer is at the bottom */
    ocg_composer_hint_draw(rt);
    ocg_composer_dmconv_draw(rt);
    ocg_composer_ephemeral_draw(rt);

    /* Send on the right — accent when there is something to send. A paper
     * plane rather than an up-arrow, which read as "scroll" more than "send". */
    /* An archived channel is read-only (REQ-035). The daemon refuses the send
     * regardless; this is so you can see why before you type it. */
    int has_text = ocg_composer_ready();
    /* Send later (REQ-224). The queue, the sweep and the Scheduled tab were all
     * built and NOTHING could create a row: the feature was unreachable from
     * the product. A chevron beside Send, where Slack puts it.
     *
     * A SPLIT BUTTON, not a chevron floating in the padding. The
     * first version drew a bare "\u25BE" glyph in the gap to the left of the
     * send square: it had no body, no edge and no hover, so it read as a
     * stray mark rather than a control, and nothing said it belonged to Send.
     * Now the two share one rounded body with a hairline between them —
     * Windows' own split-button shape, and Slack's. */
    /* BESIDE the field, not over it: placed inside its rect at first, where the
     * composer's own mouse-down swallowed every click on it. */
    /* The dropdown half is ALWAYS THERE — drawn disabled when there is nothing
     * to schedule, not withheld. Two earlier shapes were wrong for the same
     * reason in opposite directions: appearing with the first character moved
     * Send 22 DIP left, out from under the pointer reaching for it; reserving
     * the space but painting nothing kept the geometry still but left the
     * feature invisible until you typed — and being unfindable is the defect
     * this control was added to fix. A greyed half says both "this exists" and
     * "not yet", which is what a disabled control is for. */
    /* THE CLUSTER FITS INSIDE THE BOX, or it shrinks. It never grows out of it.
     *
     * gx0 was `gx1 - sq - chev` and nothing checked it against the box's own
     * left edge. On a very narrow main column — DPI and zoom and text size all
     * stacked, so the rail and sidebar take almost the whole window — the two
     * halves are wider than the composer, and gx0 landed LEFT of bx0: the
     * control drawn outside the container that owns it, and far enough left to
     * reach into the sidebar and collide with the Drafts shelf row. Two
     * hit-boxes then claimed the same pixels, so a click meant for Send could
     * land on the shelf instead.
     *
     * Shrinking is the only move left. The optional left icons already drop off
     * for this reason and Send cannot: it is the one control that must always be
     * there, so when there is nothing else to give it gives its own size. */
    /* Send later is not for an encrypted DM: the server would hold its text. */
    int no_sched = ocg_ui_conv_is_e2e();
    float ssq = sq, chev = no_sched ? 0 : OCG_UIS(22);   /* the dropdown half */
    float gx1 = bx1 - OCG_COMPOSER_GUTTER;
    float inner = gx1 - (bx0 + OCG_COMPOSER_GUTTER);
    if (inner < 0) inner = 0;
    if (ssq + chev > inner) {
        float k = inner / (ssq + chev);
        ssq *= k; chev *= k;
    }
    float gx0 = gx1 - ssq - chev;
    ocg_rectf body = ocg_draw_rf(gx0, cy, gx1, cy + ssq);
    ocg_composer_send_btn_set(ocg_draw_rf(gx0, cy, gx0 + ssq, cy + ssq));
    ocg_composer_sched_btn_set(ocg_draw_rf(gx0 + ssq, cy, gx1, cy + ssq));
    ocg_draw_fill_round(rt, body, OCG_R_CONTROL, has_text ? OCG_COL_ACCENT : OCG_COL_INPUT);
    if (!has_text) ocg_draw_stroke_round(rt, body, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    if (has_text) {
        /* Hover lights ONE half, which is the whole point of a split button:
         * you can see which of the two actions the click will take before you
         * take it. White over the accent rather than a second fill, so the
         * corners stay the body's. Nothing lights while disabled — a hover
         * response is a promise the click cannot keep. */
        ocg_rectf hov = g_send_hover == 1 ? ocg_composer_send_btn()
                        : g_send_hover == 2 ? ocg_composer_sched_btn() : ocg_draw_rf(0, 0, 0, 0);
        if (hov.right > hov.left) {
            /* Clipped to the body so the highlight cannot round the seam or
             * bleed past the outer edge. */
            ocg_gfx_clip_push(rt, ocg_draw_gr(hov));
            ocg_gfx_fill_round(rt, ocg_draw_gr(body), OCG_R_CONTROL, 0xFFFFFF, 0.16f);
            ocg_gfx_clip_pop(rt);
        }
    }
    {
        /* The seam. Inset top and bottom: a full-height rule cuts the body in
         * two, a short one divides it. On the accent it is white at a third;
         * disabled it is the same border the body is outlined in, or it would
         * be the one bright mark on a grey control. */
        ocg_rectf seam = ocg_draw_rf(gx0 + sq - 0.5f, cy + 5, gx0 + sq + 0.5f, cy + sq - 5);
        if (no_sched)      ocg_composer_sched_btn_set(ocg_draw_rf(0, 0, 0, 0));
        else if (has_text) ocg_gfx_fill(rt, ocg_draw_gr(seam), OCG_COL_ON_ACCENT, 0.35f);
        else               ocg_draw_fill(rt, seam, OCG_COL_BORDER);
        /* Two strokes, not the "\u25BE" glyph: the glyph is a solid triangle
         * that sits off the optical centre of its em box, and next to a line
         * icon it reads as a different family. */
        /* Lit with named drafts to load (REQ-223), with nothing to send. */
        uint32_t cc2 = has_text ? OCG_COL_ON_ACCENT : ocg_composer_named_here() ? OCG_COL_MUTED : OCG_COL_FAINT;
        float ccx = (ocg_composer_sched_btn().left + ocg_composer_sched_btn().right) / 2 + 0.5f;
        float ccy = (cy + cy + sq) / 2, d = 3.2f;
        if (!no_sched) {
            ocg_gfx_line(rt, ccx - d, ccy - d / 2, ccx, ccy + d / 2, 1.6f, cc2, 1.0f);
            ocg_gfx_line(rt, ccx, ccy + d / 2, ccx + d, ccy - d / 2, 1.6f, cc2, 1.0f);
        }
    }
    /* Proportional, not a raw 8: against a shrunken square a fixed inset
     * eventually inverts the icon's own rect. */
    ocg_draw_lucide(rt, OCP_ICON_SEND, ocg_composer_glyph(ocg_composer_send_btn()), has_text ? OCG_COL_ON_ACCENT : OCG_COL_FAINT);
    /* LAST, over everything in the box: the action row's tooltip. */
    ocg_composer_draw_act_tip(rt, OCG_ACT_ATTACH, OCG_ACT_SCHEDULE, bx0, bx1);
}

/* This component's state, as the other components reach it. */
ocg_rectf ocg_composer_also_btn(void) { return g_also_btn; }
ocg_rectf ocg_composer_preview_btn(void) { return g_preview_btn; }
int ocg_composer_send_hover(void) { return g_send_hover; }
void ocg_composer_send_hover_set(int v) { g_send_hover = v; }
ocg_ftray_chip *ocg_composer_ftray(void) { return g_ftray; }
int ocg_composer_n_ftray(void) { return g_n_ftray; }
