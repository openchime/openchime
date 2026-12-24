/* Summaries: the summary pane and float, asking for one, and a custom date
 * range (REQ-310). */
#ifndef OCG_SUMMARY_H
#define OCG_SUMMARY_H

#include "ocg/ui.h"
#include "ocg/bars.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/field.h"
#include "ocg/history.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/feedback.h"

/* The card's rows, top to bottom: a label and a ocg_field over each month, the
 * month titles with the arrows beside them, the weekday initials, the days,
 * and one line that says what is picked (or what is wrong with it). The grid
 * is as tall as the taller month on view, not always six rows. */
#define OCG_SR_LABEL_H   OCG_UIS(20.0f)

#define OCG_SR_FIELD_H   OCG_UIS(38.0f)

#define OCG_SR_GAP_H     OCG_UIS(20.0f)

#define OCG_SR_TITLE_H   OCG_UIS(28.0f)

#define OCG_SR_WDAY_H    OCG_UIS(22.0f)

#define OCG_SR_LINE_H    OCG_UIS(24.0f)

/* The summary pane (REQ-310), laid out as Slack's: "Summary of #channel", the
 * dates, and on the right how many messages and who posted (each named on
 * hover); then each topic -- its title, what happened, and under "More details"
 * its details, each citing its messages as [n]. A topic's chevron shows and
 * hides its details. Hovering an [n] shows the message (ocg_summary_draw_summary_float);
 * clicking it goes there in the transcript beside the pane. While the daemon
 * makes it: what it is summarizing, where the request stands, and placeholder
 * lines. Scrolls, clipped to itself, like the About pane. */
enum { OCG_SH_TOGGLE = 1, OCG_SH_CITE, OCG_SH_RETRY, OCG_SH_NOTIFY, OCG_SH_CANCEL };

typedef struct { ocg_rectf r; int kind, topic, num; uint64_t mid; } ocg_sumhits;

/* ---- the custom range a summary is of (REQ-310) ------------------------------
 *
 * "Summarize custom date range", as Slack's: Start and End fields that take a
 * typed date, and two months side by side to pick from -- the first click the
 * first day, the second the last. Days after today are faint and take no
 * click; Summarize stays grey until both days are picked. */
oca_sumcal *ocg_summary_sr_cal(void);
uint64_t  ocg_summary_sr_cid(void);
const ocg_rectf *ocg_summary_sr_erect(void);       /* 2 of them */
ocg_rectf ocg_summary_sr_prev(void);
ocg_rectf ocg_summary_sr_next(void);
const ocg_calday *ocg_summary_sr_days(void);       /* ocg_summary_n_sr_days() of them */
int       ocg_summary_n_sr_days(void);
const ocg_sumhits *ocg_summary_sumhits(void);      /* ocg_summary_n_sumhits() of them */
int   ocg_summary_n_sumhits(void);
void  ocg_summary_n_sumhits_set(int n);
float ocg_summary_sum_scroll(void);
void  ocg_summary_sum_scroll_set(float y);
float ocg_summary_sum_max(void);
ocg_rectf ocg_summary_sum_count_r(void);
ocg_rectf ocg_summary_sum_people_r(void);

/* The Summarize menu, under `a` and right-aligned to it: one span a row; the
 * last opens the custom range. About conversation `cid`. */
void ocg_summary_sum_menu_open(ocg_rectf a, uint64_t cid);
/* A row of the Summarize menu: a span, or the custom range's card. */
void ocg_summary_sum_menu_run(ocg_window *hwnd, int cmd);
float ocg_summary_sumrange_body_h(void);
void ocg_summary_draw_sumrange(ocg_gfx *rt, ocg_rectf body);
/* A click on the card. Returns 1 for any click inside it. */
int ocg_summary_sumrange_click(ocg_window *hwnd, int x, int y);
int ocg_summary_sum_closed(const oca_model *m, size_t t);
/* The conversation a summary is of: "#name", or "@name" for a DM. */
void ocg_summary_conv_where(const oca_model *m, uint64_t cid, char *out, size_t cap);
void ocg_summary_draw_summary_pane(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);
/* Over the pane, after it: the name of what the pointer rests on -- the
 * message count, the posters, a chevron -- and a citation's message, as
 * Slack's hover card shows it: who, where, the first lines, when. */
void ocg_summary_draw_summary_float(ocg_gfx *rt, const oca_model *m, float W, float H);
/* What a click on the pane's hit `i` does, the same from the mouse and from an
 * automation invoke. */
void ocg_summary_hit_run(ocg_window *hwnd, int i);
/* Ask for a summary of `cid` over `scope` (REQ-310), and open the pane beside
 * the conversation so its citations can be gone to. */
void ocg_summary_thread_start(ocg_window *hwnd, uint64_t cid, uint64_t root);
void ocg_summary_summarize_start(ocg_window *hwnd, uint64_t cid, uint8_t scope, uint64_t rs, uint64_t re);
/* A text file's summary (OCW_SUM_FILE), in the pane, titled with its name. */
void ocg_summary_summarize_file(ocg_window *hwnd, uint64_t cid, uint64_t aid, const char *name);
/* Open a summary notice (REQ-310): in its conversation, the summary as it was
 * made, in the pane beside it. */
void ocg_summary_open_notice(ocg_window *hwnd, uint64_t id, uint64_t cid, uint8_t scope);

#endif /* OCG_SUMMARY_H */
