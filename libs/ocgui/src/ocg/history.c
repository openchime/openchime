/* Navigation history: back and forward through what the window showed. */

#include "ocg/history.h"
#include "ocg/crash.h"
#include "ocg/draw.h"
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

typedef struct { uint64_t cid, thread, mid; uint32_t seq; int view; } hist_place;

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
