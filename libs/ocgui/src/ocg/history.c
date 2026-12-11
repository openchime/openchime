/* Navigation history: back and forward through what the window showed. */

#include "ocg/history.h"
#include "ocg/crash.h"
#include "ocg/draw.h"
#include "ocg/menu.h"
#include "ocg/ui.h"

/* ---- navigation history: back and forward -----------------------------------
 *
 * Following a link, a search hit or an Activity row used to be one-way: there
 * was no getting back to where you were reading. This is the browser's answer.
 * A PLACE is a conversation, the thread open in it if any, and where in it you
 * were -- the message at the top of the transcript, or 0 for the newest. A
 * message id rather than a pixel offset, so it survives a resize, a new text
 * size and messages arriving underneath.
 *
 * Recorded by watching rather than by calling from every path: ocg_history_hist_track runs
 * each tick and pushes whenever the conversation or the open thread is not the
 * current entry's, so the sidebar, the palette, a toast, a permalink and Alt+Up
 * all record without each having to remember to. Jumps within one conversation
 * change neither, so the paths that jump say so (ocg_history_hist_jump). While an entry is
 * current its position is kept fresh, so leaving it remembers where you left.
 *
 * In the browser each entry is also a history entry (ocg_plat_nav_push), and the
 * browser's own Back and Forward come back here by sequence number. */
#define HIST_MAX 100

typedef struct { uint64_t cid, thread, mid; uint32_t seq; int view; uint64_t at; } hist_place;   /* at: last current, ms */

static float    g_scroll;           /* px scrolled up from the bottom of the transcript */

static ocg_msgrow g_msgrows[OCG_HISTORY_MSGROWS_MAX];

static ocg_rectf g_msglist_reg;

static int   g_msglist_drawn;

static uint64_t g_msglist_cid;   /* the conversation those rows are from */

static int g_n_msgrows;

static hist_place g_hist[HIST_MAX];

static int        g_hist_n;

static int        g_hist_pos = -1;

static uint32_t   g_hist_seq;

/* A restore in flight: the thread it opens arrives a beat later, and until it
 * does the place looks different from the entry -- which must not be recorded
 * as somewhere new. */
static int        g_hist_restoring;

static uint64_t   g_hist_restore_until;

static uint64_t  g_jump_mid;            /* message to scroll to, 0 = none */

static int       g_jump_quiet;

static uint64_t  g_jump_fetched;        /* the id we already fetched around, so we ask once */

static uint64_t g_jump_deadline;       /* ocg_ui_now_ms() by which it must appear */

static int hist_here(hist_place *p) {
    const oca_model *m = ocg_ui_model();
    if (!m || !ocg_ui_client() || !ocg_ui_sel() || !ocg_ui_transcript_shell()) return 0;
    memset(p, 0, sizeof *p);
    p->cid = ocg_ui_sel();
    p->thread = (m->thread_open && m->thread_channel == ocg_ui_sel()) ? m->thread_parent : 0;
    p->view = ocg_ui_view();
    return 1;
}

static int hist_same(const hist_place *a, const hist_place *b) {
    return a->cid == b->cid && a->thread == b->thread && a->view == b->view;
}

static void hist_push(hist_place p) {
    if (g_hist_pos < g_hist_n - 1) g_hist_n = g_hist_pos + 1;   /* somewhere new: no forward */
    if (g_hist_n == HIST_MAX) {
        memmove(g_hist, g_hist + 1, (HIST_MAX - 1) * sizeof g_hist[0]);
        g_hist_n--;
    }
    p.seq = ++g_hist_seq;
    p.at = ocg_ui_now_ms();
    g_hist[g_hist_n++] = p;
    g_hist_pos = g_hist_n - 1;
    ocg_plat_nav_push(p.seq, g_hist_n == 1);
}

/* The message at the top of the transcript as last drawn, or 0 at the newest. */
static uint64_t hist_top_mid(void) {
    if (g_scroll <= 0.5f) return 0;
    for (int i = 0; i < g_n_msgrows; i++)
        if (g_msgrows[i].bot > g_msglist_reg.top + 1) return g_msgrows[i].mid;
    return 0;
}

void ocg_history_hist_track(void) {
    hist_place h;
    if (!hist_here(&h)) return;
    hist_place *cur = g_hist_pos >= 0 ? &g_hist[g_hist_pos] : NULL;
    int same = cur && hist_same(cur, &h);
    if (g_hist_restoring) {
        if (same || ocg_ui_now_ms() > g_hist_restore_until) g_hist_restoring = 0;
        return;
    }
    if (!same) { hist_push(h); return; }
    cur->at = ocg_ui_now_ms();   /* still here: "how long ago" counts from when you left */
    /* Fresh while current, from rows drawn for THIS conversation, and not while
     * a jump is still on its way to where it is going. */
    if (!g_jump_mid && g_msglist_drawn && g_msglist_cid == h.cid) cur->mid = hist_top_mid();
}

void ocg_history_hist_jump(uint64_t cid, uint64_t mid) {
    g_jump_quiet = 0;
    hist_place h;
    if (!mid || !hist_here(&h) || h.cid != cid) return;
    h.mid = mid;
    hist_place *cur = g_hist_pos >= 0 ? &g_hist[g_hist_pos] : NULL;
    if (cur && hist_same(cur, &h) && cur->mid == mid) return;
    hist_push(h);
}

static void hist_restore(int idx) {
    if (idx < 0 || idx >= g_hist_n || !ocg_ui_client()) return;
    const oca_model *m = ocg_ui_model();
    hist_place p = g_hist[idx];
    if (!m || !oca_model_channel((oca_model *)m, p.cid)) return;   /* left or gone */
    g_hist_pos = idx;
    g_hist_restoring = 1;
    g_hist_restore_until = ocg_ui_now_ms() + 3000;
    ocg_crash_crumb("hist_restore %d %llu", idx, (unsigned long long)p.cid);
    ocg_ui_close_overlays();              /* closes an open thread, too */
    ocg_ui_view_set(p.view);
    if (ocg_ui_sel() != p.cid) ocg_ui_select_channel(p.cid);
    if (p.thread) oca_client_open_thread(ocg_ui_client(), p.cid, p.thread);
    g_jump_fetched = 0;
    if (p.mid) {
        g_jump_mid = p.mid;
        g_jump_quiet = 1;
        g_jump_deadline = ocg_ui_now_ms() + 4000;
    } else {
        g_jump_mid = 0;
        g_jump_quiet = 0;
        g_scroll = 0;
    }
    ocg_ui_invalidate();
}

int ocg_history_hist_can(int d) {
    int to = g_hist_pos + d;
    return g_hist_pos >= 0 && to >= 0 && to < g_hist_n;
}

void ocg_history_hist_go(int d) {
    if (!ocg_history_hist_can(d)) return;
    /* The browser owns its history: ask it to move, and its popstate comes back
     * through ocg_history_hist_goto_seq. A desktop moves at once. */
    if (ocg_plat_nav_go(d)) return;
    hist_restore(g_hist_pos + d);
}

void ocg_history_hist_goto_seq(uint32_t seq) {
    for (int i = 0; i < g_hist_n; i++)
        if (g_hist[i].seq == seq) { if (i != g_hist_pos) hist_restore(i); return; }
}

/* ---- Recent places: History, and Ctrl+Shift+Y ------------------------------
 * The same history, read newest first: each place once, at its newest visit,
 * the current one and any you left or that is gone left out. A row goes there
 * as Back would, through hist_restore, and the history stays whole. */
#define RECENT_MAX 15
static int g_recent_idx[RECENT_MAX];   /* the menu's rows, as indexes into g_hist */

static int place_listable(const oca_model *m, const hist_place *p) {
    return p->cid && oca_model_channel((oca_model *)m, p->cid) != NULL;
}

int ocg_history_recent(int *idx, int max) {
    const oca_model *m = ocg_ui_model();
    int n = 0;
    if (!m) return 0;
    for (int i = g_hist_n - 1; i >= 0 && n < max; i--) {
        if (i == g_hist_pos) continue;
        const hist_place *p = &g_hist[i];
        if (!place_listable(m, p)) continue;
        if (g_hist_pos >= 0 && hist_same(p, &g_hist[g_hist_pos])) continue;   /* where you are */
        int seen = 0;
        for (int k = 0; k < n && !seen; k++) seen = hist_same(&g_hist[idx[k]], p);
        if (!seen) idx[n++] = i;
    }
    return n;
}

static void ago_text(uint64_t then, char *out, size_t cap) {
    uint64_t now = ocg_ui_now_ms(), d = now > then ? (now - then) / 1000 : 0;
    if (d < 60)          snprintf(out, cap, "now");
    else if (d < 3600)   snprintf(out, cap, "%llu min", (unsigned long long)(d / 60));
    else if (d < 86400)  snprintf(out, cap, "%llu h", (unsigned long long)(d / 3600));
    else                 snprintf(out, cap, "%llu d", (unsigned long long)(d / 86400));
}

void ocg_history_recent_menu_open(float x, float y) {
    const oca_model *m = ocg_ui_model();
    if (!m) return;
    int n = ocg_history_recent(g_recent_idx, RECENT_MAX);
    ocg_menu_n_mi_set(0);
    static char labels[RECENT_MAX][160];
    for (int k = 0; k < n; k++) {
        const hist_place *p = &g_hist[g_recent_idx[k]];
        const oca_channel *c = oca_model_channel((oca_model *)m, p->cid);
        char where[128], ago[24];
        ocg_ui_channel_label(m, c, where, sizeof where);
        ago_text(p->at, ago, sizeof ago);
        if (p->thread) snprintf(labels[k], sizeof labels[k], "Thread in %s \xC2\xB7 %s", where, ago);
        else           snprintf(labels[k], sizeof labels[k], "%s \xC2\xB7 %s", where, ago);
        OCG_MI_ITEM(OCG_HISTORY_CMD_BASE + k, labels[k]);
    }
    if (!n) OCG_MI_ITEM(0, "Nowhere else yet");
    ocg_ui_menu_set(OCG_MENU_HISTORY); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1);
    ocg_menu_target_set(0); ocg_menu_target2_set(0);
    ocg_menu_w_set(OCG_UIS(300));
    ocg_menu_x_set(x); ocg_menu_y_set(y);
    ocg_ui_invalidate();
}

static float g_list_btn_x;
void ocg_history_list_btn_x_set(float x) { g_list_btn_x = x; }
void ocg_history_recent_menu_open_at_button(void) { ocg_history_recent_menu_open(g_list_btn_x, 4); }

void ocg_history_recent_menu_run(int cmd) {
    int k = cmd - OCG_HISTORY_CMD_BASE;
    if (k < 0 || k >= RECENT_MAX) return;
    int idx = g_recent_idx[k];
    if (idx < 0 || idx >= g_hist_n || idx == g_hist_pos) return;
    /* As Back: the browser moves its own history, a desktop restores at once. */
    if (ocg_plat_nav_go(idx - g_hist_pos)) return;
    hist_restore(idx);
}

void ocg_history_hist_reset(void) {
    g_hist_n = 0; g_hist_pos = -1; g_hist_restoring = 0;
}

/* This component's state, as the other components reach it. */
float  ocg_history_scroll(void) { return g_scroll; }
void   ocg_history_scroll_set(float y) { g_scroll = y; }
float *ocg_history_scroll_ref(void) { return &g_scroll; }
ocg_msgrow *ocg_history_msgrows(void) { return g_msgrows; }
ocg_rectf ocg_history_msglist_reg(void) { return g_msglist_reg; }
void      ocg_history_msglist_reg_set(ocg_rectf reg) { g_msglist_reg = reg; }
int  ocg_history_msglist_drawn(void) { return g_msglist_drawn; }
void ocg_history_msglist_drawn_set(int drawn) { g_msglist_drawn = drawn; }
void ocg_history_msglist_cid_set(uint64_t cid) { g_msglist_cid = cid; }
int  ocg_history_n_msgrows(void) { return g_n_msgrows; }
void ocg_history_n_msgrows_set(int n) { g_n_msgrows = n; }
int *ocg_history_n_msgrows_ref(void) { return &g_n_msgrows; }
uint64_t ocg_history_jump_mid(void) { return g_jump_mid; }
void     ocg_history_jump_mid_set(uint64_t mid) { g_jump_mid = mid; }
int  ocg_history_jump_quiet(void) { return g_jump_quiet; }
void ocg_history_jump_quiet_set(int quiet) { g_jump_quiet = quiet; }
uint64_t ocg_history_jump_fetched(void) { return g_jump_fetched; }
void     ocg_history_jump_fetched_set(uint64_t mid) { g_jump_fetched = mid; }
uint64_t ocg_history_jump_deadline(void) { return g_jump_deadline; }
void     ocg_history_jump_deadline_set(uint64_t at_ms) { g_jump_deadline = at_ms; }
