/* Files: the files sidebar and view, their filters and order. */
#ifndef OCG_FILES_H
#define OCG_FILES_H

#include "ocg/ui.h"
#include "ocg/activity.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/history.h"
#include "ocg/menu.h"

/* add: "Add to folder", or in a folder "Remove" (REQ-143); raw: View raw;
 * info: "Details", who can see the file; each zero where not drawn. */
typedef struct { ocg_rectf row, dl, raw; int ix; ocg_rectf add, info; } ocg_filerows;

/* Scope is a separate axis from type — Slack splits them the same way, because
 * "spreadsheets" and "things I shared" are different questions. */
enum { OCG_FS_ALL = 0, OCG_FS_MINE, OCG_FS_THEIRS, OCG_FS_SCOPES };

/* One row of a channel column: which channel, and how many of the thing. Distinct
 * from the core's oca_chan_count (which the server fills for Files) because
 * the Later census is still computed client-side from the saved list. */
typedef struct { uint64_t id; int n; } ocg_gui_chan_count;

/* Sort and the name filter are client-side over that page, which is honest:
 * they reorder and narrow what was returned, they do not re-query. */
enum { OCG_FSORT_RECENT = 0, OCG_FSORT_NAME, OCG_FSORT_LARGEST, OCG_FSORT_SORTS };

int  ocg_files_file_filter(void);
void ocg_files_file_filter_set(int kind);
void ocg_files_file_scope_set(int scope);
const ocg_rectf *ocg_files_file_scopes(void);     /* OCG_FS_SCOPES of them */
/* The Files view's left column. Slack separates the three filter axes
 * by POSITION — collection on the left, ownership top-left, type and sort
 * top-right — because they are different questions and stacking them in one
 * chip row makes the user read all of them to find the one they want.
 *
 * Ours answers "which channel" on the left, because that is the axis our data
 * really has: Slack's Canvases and Lists do not exist here, and its Starred
 * holds messages, not files. It is also the only one the SERVER can narrow —
 * LIST_FILES already takes a channel id (ocd/dbwriter.c), so picking a
 * channel is an exact refetch rather than a slice of the page we hold. */
void ocg_files_file_chan_set(uint64_t cid);
int  ocg_files_file_sort(void);
void ocg_files_file_sort_set(int sort);
#define OCG_FILES_FILE_Q_CAP 64
char *ocg_files_file_q(void);                      /* OCG_FILES_FILE_Q_CAP bytes */
ocg_rectf ocg_files_file_type_btn(void);
ocg_rectf ocg_files_file_sort_btn(void);
ocg_rectf ocg_files_file_up_btn(void);
ocg_rectf ocg_files_file_more_btn(void);
/* The channel census, built only while showing everything — see files_index. */
const ocg_gui_chan_count *ocg_files_fchan(void);  /* 64 of them */
const ocg_rectf *ocg_files_fchan_rows(void);      /* ocg_files_n_fchan_rows() of them */
int ocg_files_n_fchan_rows(void);
extern const char *const ocg_files_ff_label[OCG_FF_KINDS];
/* Slack's wording, because these say exactly what they mean and we had a vaguer
 * set ("Everyone") saying the same thing. */
extern const char *const ocg_files_fs_label[OCG_FS_SCOPES];
extern const char *const ocg_files_fsort_label[OCG_FSORT_SORTS];
const ocg_filerows *ocg_files_filerows(void);     /* ocg_files_n_filerows() of them */
int ocg_files_n_filerows(void);
uint64_t ocg_files_hover_filerow(void);
void     ocg_files_hover_filerow_set(uint64_t id);

/* Returns 1 if the click hit a control/row (so the caller won't start a text
 * selection), 0 if it fell through to the transcript. */

/* Called every tick: release the shared file list when we are no longer the
 * Files view. One guard beats remembering at every exit. */
void ocg_files_view_sync(void);
/* Clicks on the file list — shared by the channel's Files tab and the
 * workspace-wide Files view, which draw the same rows from the same model. */
int ocg_files_click(ocg_window *hwnd, int x, int y);
/* View files: the person the next opening of the Files view lists, and taking
 * it (once) as the view opens. */
void     ocg_files_from_next_set(uint64_t uid);
uint64_t ocg_files_from_next_take(void);
void ocg_files_draw_filelist(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);
/* The Files view's left column: "All files", then the channels that have any,
 * each with its count. */
/* The channel column shared by the Files and Later views.
 *
 * One function for both, because they are the same widget with a different list
 * behind them, and two copies would drift the first time one of them changed. The
 * caller supplies the census (which channels, with counts) and the current
 * selection; this draws and records the rows.
 *
 * `all_label` differs on purpose: "All files" reads naturally, "All channels" is
 * what a list of saved messages is filtered BY. */
void ocg_files_draw_chan_column(ocg_gfx *rt, const oca_model *m, float h,
                             const char *title, const char *all_label, int all_icon,
                             const ocg_gui_chan_count *census, int n_census,
                             uint64_t sel, ocg_rectf *rows, int *n_rows,
                             const char *empty_hint, const char *foot, int folders);
/* My file folders (REQ-143): a command from the "Add to folder" menu
 * (OCG_FOLDER_CMD_*), and a folder's deletion confirmed. */
#define OCG_FOLDER_CMD_ADD 3700   /* + the folder's index, below OCW_MAX_FOLDER_ROWS */
#define OCG_FOLDER_CMD_NEW 3799
#define OCG_FOLDER_CMD_STAR 3798  /* the file into Starred, or out of it */
void ocg_files_folder_cmd(ocg_window *hwnd, int cmd);
/* A file starred, or not: whichever it is not now, said. */
void ocg_files_star_toggle(uint64_t attachment_id);
void ocg_files_folder_delete(uint64_t folder_id);
void ocg_files_draw_files_sidebar(ocg_gfx *rt, const oca_model *m, float h);
/* The workspace-wide Files view (rail). The same list with `channel_id 0`, which
 * the daemon already answers as "every channel I can read" — so this view cost a
 * fetch and a header, not a protocol change. Picking a channel in the left
 * column re-asks with that id, which is exact. */
void ocg_files_draw_files_view(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);

#endif /* OCG_FILES_H */
