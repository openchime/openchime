/* Files: the files sidebar and view, their filters and order. */

#include "ocg/files.h"
#include "ocg/activity.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/history.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/transcript.h"
#include "ocg/ui.h"

static void open_files_menu(int which);

static int g_file_filter;

static ocg_rectf g_file_filters[OCG_FF_KINDS];

static int g_file_scope;

static ocg_rectf g_file_scopes[OCG_FS_SCOPES];

static uint64_t g_file_chan;                 /* 0 = everywhere I can see */

static uint64_t g_files_from_next;   /* the person the next opening of the view is for (View files), 0 anyone */

static ocg_rectf g_file_from_clear;  /* the "Files from" chip, which clears it */

static int  g_file_sort;

static char g_file_q[OCG_FILES_FILE_Q_CAP];

static ocg_rectf g_file_type_btn;

static ocg_rectf g_file_sort_btn;

static ocg_rectf g_file_scope_btn;

static ocg_rectf g_file_up_btn;

static ocg_rectf g_file_more_btn;     /* "Load more", while the daemon says there are */

static ocg_gui_chan_count g_fchan[64];

static int g_n_fchan;

static ocg_rectf g_fchan_rows[65];         /* [0] is "All files" */
/* Recently deleted (REQ-052): its row at the column's foot, whether it is the
 * one shown, and each listed file's Restore. */
static ocg_rectf g_fdel_row;
static int       g_file_deleted;
static struct { ocg_rectf r; uint64_t id; } g_fdel_hits[64];
static int       g_n_fdel_hits;
static uint64_t  g_restored[32];   /* restored here: gone from the list at once, whatever a list in flight says */
static int       g_n_restored;

static int g_n_fchan_rows;

/* Which files to draw, in which order. Built per frame because every input to
 * it (the filters, the sort, the model) can change between frames; bounded by
 * the wire's own page size, so there is no growth to manage. */
static int g_forder[OCW_MAX_FILE_LIST];

static int g_n_forder;

static const oca_model *g_fsortm;

const char *const ocg_files_ff_label[OCG_FF_KINDS] = { "All", "Images", "Video", "Documents", "Other" };

const char *const ocg_files_fs_label[OCG_FS_SCOPES] = { "All", "Shared by you", "Shared with you" };

const char *const ocg_files_fsort_label[OCG_FSORT_SORTS] = { "Recently shared", "Name", "Largest" };

static ocg_filerows g_filerows[64];
/* The file whose details show in place of its uploader, size and date: who can
 * see it (REQ-143). 0 for none. */
static uint64_t g_details_id;

static int g_n_filerows;

static uint64_t g_hover_filerow;

/* My own file folders (REQ-143): the one open in place of a channel, its rows
 * in the left column, and the controls about them. */
static uint64_t  g_file_folder;
static ocg_rectf g_folder_rows[OCW_MAX_FOLDER_ROWS];
static uint64_t  g_folder_row_id[OCW_MAX_FOLDER_ROWS];
static int       g_n_folder_rows;
static ocg_rectf g_folder_new, g_folder_rename, g_folder_delete;
static uint32_t  g_folder_seen_seq;

static const oca_file_folder *folder_of(const oca_model *m, uint64_t id) {
    for (uint16_t i = 0; m && i < m->n_file_folders; i++) if (m->file_folders[i].id == id) return &m->file_folders[i];
    return NULL;
}

static unsigned kind_of(const oca_model *m, uint64_t id) {
    const oca_file_folder *f = id ? folder_of(m, id) : NULL;
    return f ? f->kind : OCW_FOLDER_KIND_OWN;
}

/* In a folder whose files are taken out from their rows: any but Recent, which
 * is what was opened. */
static int removable_here(void) {
    return g_file_folder && kind_of(ocg_ui_model(), g_file_folder) != OCW_FOLDER_KIND_RECENT;
}

void ocg_files_star_toggle(uint64_t attachment_id) {
    int on = !oca_model_file_starred(ocg_ui_model(), attachment_id);
    if (!ocg_ui_client() || !attachment_id) return;
    oca_client_file_star(ocg_ui_client(), attachment_id, on);
    ocg_feedback_confirm(on ? "Starred." : "No longer starred.");
}

/* A name asked for, for a new folder or a rename; 1 when one was given. */
static int folder_name_dialog(ocg_window *hwnd, const char *title, char *out, size_t cap, const char *now) {
    ocg_text_field f[1] = { { OCG_FF_TEXT, "Name", "Up to 64 characters. Only you see your folders.", "" } };
    snprintf(f[0].value, sizeof f[0].value, "%s", now ? now : "");
    if (!ocg_modal_form_dialog(hwnd, title, f, 1)) return 0;
    snprintf(out, cap, "%s", f[0].value);
    return out[0] != 0;
}

static void open_folder(uint64_t id) {
    g_file_folder = id;
    g_file_deleted = 0;
    g_file_chan = 0;
    g_folder_seen_seq = ocg_ui_model() ? ocg_ui_model()->folders_seq : 0;
    ocg_ui_filelist_from_view_set(1);
    if (ocg_ui_client()) oca_client_list_folder_files(ocg_ui_client(), id);
}

static void open_all_files(void) {
    g_file_folder = 0;
    g_file_deleted = 0;
    g_file_chan = 0;
    ocg_ui_filelist_from_view_set(1);
    if (ocg_ui_client()) oca_client_list_files(ocg_ui_client(), 0);
}

/* "Add to folder": my folders, and a new one. The file is the menu's target. */
static void open_folder_menu(uint64_t attachment_id, ocg_rectf at) {
    const oca_model *m = ocg_ui_model();
    ocg_menu_n_mi_set(0);
    OCG_MI_ITEM(OCG_FOLDER_CMD_STAR, oca_model_file_starred(m, attachment_id) ? "Unstar" : "Star");
    OCG_MI_SECTION("ADD TO FOLDER");
    for (uint16_t i = 0; m && i < m->n_file_folders; i++)
        if (m->file_folders[i].kind == OCW_FOLDER_KIND_OWN) OCG_MI_ITEM(OCG_FOLDER_CMD_ADD + i, m->file_folders[i].name);
    OCG_MI_ITEM(OCG_FOLDER_CMD_NEW, "New folder\xE2\x80\xA6");
    ocg_ui_menu_set(OCG_MENU_SECTION); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1); ocg_menu_w_set(220);
    ocg_menu_target_set(attachment_id); ocg_menu_target2_set(0);
    ocg_menu_x_set(at.right - 220 > 0 ? at.right - 220 : at.left);
    ocg_menu_y_set(at.bottom + 4);
    ocg_ui_invalidate();
}

void ocg_files_folder_cmd(ocg_window *hwnd, int cmd) {
    const oca_model *m = ocg_ui_model();
    if (!m || !ocg_ui_client()) return;
    if (cmd == OCG_FOLDER_CMD_NEW) {
        char nm[OCW_FOLDER_NAME_MAX + 1];
        if (folder_name_dialog(hwnd, "New folder", nm, sizeof nm, ""))
            oca_client_file_folder(ocg_ui_client(), OCW_FOLDER_CREATE, 0, nm, 0);
        return;
    }
    if (cmd == OCG_FOLDER_CMD_STAR) { ocg_files_star_toggle(ocg_menu_target()); return; }
    int k = cmd - OCG_FOLDER_CMD_ADD;
    if (k < 0 || k >= m->n_file_folders) return;
    oca_client_folder_item(ocg_ui_client(), OCW_FOLDER_ITEM_ADD, m->file_folders[k].id, ocg_menu_target());
    char said[120];
    snprintf(said, sizeof said, "Added to %s.", m->file_folders[k].name);
    ocg_feedback_confirm(said);
}

void ocg_files_folder_delete(uint64_t folder_id) {
    if (!folder_id || !ocg_ui_client()) return;
    oca_client_file_folder(ocg_ui_client(), OCW_FOLDER_DELETE, folder_id, "", 0);
    if (g_file_folder == folder_id) open_all_files();
}
void     ocg_files_from_next_set(uint64_t uid) { g_files_from_next = uid; }
uint64_t ocg_files_from_next_take(void) { uint64_t u = g_files_from_next; g_files_from_next = 0; return u; }

void ocg_files_view_sync(void) {
    if (ocg_ui_view() == OCG_VIEW_FILES || !ocg_ui_filelist_from_view()) return;
    ocg_ui_filelist_from_view_set(0);
    const oca_model *m = ocg_ui_model();
    if (m && m->filelist_open && ocg_ui_client()) oca_client_close_files(ocg_ui_client());
}

int ocg_files_click(ocg_window *hwnd, int x, int y) {
    /* "Load more" first: it sits under the rows and nothing else claims it. */
    if (ocg_draw_in_rect(g_file_more_btn, (float)x, (float)y)) {
        if (ocg_ui_client()) oca_client_list_files_more(ocg_ui_client());
        return 1;
    }
    for (int i = 0; i < OCG_FF_KINDS; i++)
        if (ocg_draw_in_rect(g_file_filters[i], (float)x, (float)y)) { g_file_filter = i; return 1; }
    for (int i = 0; i < OCG_FS_SCOPES; i++)
        if (ocg_draw_in_rect(g_file_scopes[i], (float)x, (float)y)) { g_file_scope = i; return 1; }
    /* Each button is a zero rect where it is not drawn, so these need no view
     * gate — ocg_draw_in_rect on an empty rect is false for every point. */
    if (ocg_draw_in_rect(g_file_type_btn,  (float)x, (float)y)) { open_files_menu(0); return 1; }
    if (ocg_draw_in_rect(g_file_sort_btn,  (float)x, (float)y)) { open_files_menu(1); return 1; }
    if (ocg_draw_in_rect(g_file_scope_btn, (float)x, (float)y)) { open_files_menu(2); return 1; }
    if (ocg_ui_view() == OCG_VIEW_FILES) {
        if (ocg_draw_in_rect(g_file_up_btn, (float)x, (float)y)) { ocg_ui_command(hwnd, 7); return 1; }
        /* My folders (REQ-143): a new one, one opened, the open one renamed or deleted. */
        if (ocg_draw_in_rect(g_folder_new, (float)x, (float)y)) { ocg_files_folder_cmd(hwnd, OCG_FOLDER_CMD_NEW); return 1; }
        for (int i = 0; i < g_n_folder_rows; i++)
            if (ocg_draw_in_rect(g_folder_rows[i], (float)x, (float)y)) { open_folder(g_folder_row_id[i]); return 1; }
        const oca_file_folder *of = folder_of(ocg_ui_model(), g_file_folder);
        if (of && ocg_draw_in_rect(g_folder_rename, (float)x, (float)y)) {
            char nm[OCW_FOLDER_NAME_MAX + 1];
            uint64_t id = of->id;
            if (folder_name_dialog(hwnd, "Rename folder", nm, sizeof nm, of->name))
                oca_client_file_folder(ocg_ui_client(), OCW_FOLDER_RENAME, id, nm, 0);
            return 1;
        }
        if (of && ocg_draw_in_rect(g_folder_delete, (float)x, (float)y)) {
            char body[200];
            snprintf(body, sizeof body, "Delete the folder \u201C%s\u201D? The files in it stay where they were shared.", of->name);
            ocg_modal_confirm_open(hwnd, OCG_CONF_FOLDER_DELETE, of->id, "Delete folder?", body, "Delete folder");
            return 1;
        }
        if (ocg_draw_in_rect(g_file_from_clear, (float)x, (float)y)) {   /* everyone's again */
            ocg_ui_filelist_from_view_set(1);
            if (ocg_ui_client()) oca_client_list_files(ocg_ui_client(), g_file_chan);
            return 1;
        }
        /* The left column. "All files" and a channel are the same kind of
         * click: both re-ask the daemon, which is why the count and the list
         * can never drift from each other. */
        if (ocg_draw_in_rect(g_fdel_row, (float)x, (float)y)) {
            g_file_deleted = 1;
            g_file_folder = 0;
            if (ocg_ui_client()) oca_client_list_deleted_files(ocg_ui_client());
            return 1;
        }
        if (g_file_deleted)
            for (int i = 0; i < g_n_fdel_hits; i++)
                if (ocg_draw_in_rect(g_fdel_hits[i].r, (float)x, (float)y)) {
                    oca_client_restore_file(ocg_ui_client(), g_fdel_hits[i].id);
                    g_restored[g_n_restored++ % 32] = g_fdel_hits[i].id;
                    ocg_feedback_confirm("Restored: posted again in its channel.");
                    return 1;
                }
        for (int i = 0; i < g_n_fchan_rows; i++)
            if (ocg_draw_in_rect(g_fchan_rows[i], (float)x, (float)y)) {
                uint64_t want = (i == 0) ? 0 : g_fchan[i - 1].id;
                if (g_file_deleted) { g_file_deleted = 0; g_file_chan = want + 1; }   /* asked again below */
                if (want != g_file_chan || g_file_folder) {
                    g_file_chan = want;
                    g_file_folder = 0;
                    ocg_ui_filelist_from_view_set(1);
                    /* Still one person's, when it is: a channel narrows them. */
                    const oca_model *cm = ocg_ui_model();
                    if (ocg_ui_client()) oca_client_list_files_from(ocg_ui_client(), want, cm ? cm->filelist_uploader : 0);
                }
                return 1;
            }
    }
    const oca_model *fm = ocg_ui_model();
    for (int i = 0; i < g_n_filerows && fm; i++) {
        if ((size_t)g_filerows[i].ix >= fm->n_files) continue;
        const oca_file_view *f = &fm->files[g_filerows[i].ix];
        if (ocg_draw_in_rect(g_filerows[i].add, (float)x, (float)y)) {
            if (removable_here() && ocg_ui_view() == OCG_VIEW_FILES)    /* in a folder: out of it */
                oca_client_folder_item(ocg_ui_client(), OCW_FOLDER_ITEM_REMOVE, g_file_folder, f->id);
            else
                open_folder_menu(f->id, g_filerows[i].add);
            return 1;
        }
        if (ocg_draw_in_rect(g_filerows[i].raw, (float)x, (float)y)) {
            oca_attachment at = { f->id, {0}, {0}, f->size, f->reclaimed, f->media_kind, f->duration_ms, 0, 0, 0, 0,
                                 {0}, {0}, {0}, 0 };
            snprintf(at.filename, sizeof at.filename, "%s", f->filename);
            snprintf(at.mime, sizeof at.mime, "%s", f->mime);
            ocg_transcript_file_view_open(hwnd, &at);
            ocg_ui_invalidate();
            return 1;
        }
        if (ocg_draw_in_rect(g_filerows[i].info, (float)x, (float)y)) {
            g_details_id = g_details_id == f->id ? 0 : f->id;
            if (g_details_id && ocg_ui_client()) oca_client_file_access(ocg_ui_client(), f->id);
            return 1;
        }
        if (ocg_draw_in_rect(g_filerows[i].dl, (float)x, (float)y)) {
            oca_attachment at = { f->id, {0}, {0}, f->size, f->reclaimed, f->media_kind, f->duration_ms, 0, 0, 0, 0,
                                 {0}, {0}, {0}, 0 };
            snprintf(at.filename, sizeof at.filename, "%s", f->filename);
            snprintf(at.mime, sizeof at.mime, "%s", f->mime);
            ocg_draw_download_attachment(hwnd, &at);
            return 1;
        }
        if (ocg_draw_in_rect(g_filerows[i].row, (float)x, (float)y)) {
            /* Jump to the message it was shared with — a file is a thing
             * somebody said something about. From the workspace view that means
             * changing channel first, which is the point of showing which one. */
            if (f->message_id) {
                /* Always leave the Files VIEW, even when the file is in the
                 * channel already selected: otherwise ocg_ui_select_tab closes the list
                 * we are standing in and leaves an empty page behind. */
                int from_view = (ocg_ui_view() == OCG_VIEW_FILES);
                if (f->channel_id && f->channel_id != ocg_ui_sel()) ocg_ui_select_channel(f->channel_id);
                if (from_view) { ocg_ui_view_set(OCG_VIEW_HOME); ocg_composer_layout_composer(hwnd); }
                ocg_history_jump_mid_set(f->message_id);
            ocg_history_jump_deadline_set(ocg_ui_now_ms() + 1500);
                ocg_history_hist_jump(ocg_ui_sel(), ocg_history_jump_mid());
                ocg_ui_select_tab(OCG_TAB_MESSAGES);
            }
            return 1;
        }
    }
    return 0;
}

/* The Files view's two dropdowns. Ticks mark the current choice, so the menu
 * states the filter rather than only setting it. Commands live at 900+, clear of
 * the switcher's 100+ and the sidebar sections' 200+. */
static void open_files_menu(int which) {
    ocg_menu_n_mi_set(0);
    char lbl[80];
    if (which == 0) {
        OCG_MI_SECTION("FILE TYPE");
        for (int i = 0; i < OCG_FF_KINDS; i++) {
            snprintf(lbl, sizeof lbl, "%s%s", g_file_filter == i ? "\xE2\x9C\x93 " : "    ",
                     ocg_files_ff_label[i]);
            OCG_MI_ITEM(900 + i, lbl);
        }
        ocg_menu_x_set(g_file_type_btn.left);
        ocg_menu_y_set(g_file_type_btn.bottom + 4);
    } else if (which == 1) {
        OCG_MI_SECTION("SORT BY");
        for (int i = 0; i < OCG_FSORT_SORTS; i++) {
            snprintf(lbl, sizeof lbl, "%s%s", g_file_sort == i ? "\xE2\x9C\x93 " : "    ",
                     ocg_files_fsort_label[i]);
            OCG_MI_ITEM(910 + i, lbl);
        }
        ocg_menu_x_set(g_file_sort_btn.left);
        ocg_menu_y_set(g_file_sort_btn.bottom + 4);
    } else {
        OCG_MI_SECTION("SHARED BY");
        for (int i = 0; i < OCG_FS_SCOPES; i++) {
            snprintf(lbl, sizeof lbl, "%s%s", g_file_scope == i ? "\xE2\x9C\x93 " : "    ",
                     i == OCG_FS_ALL ? "Anyone" : ocg_files_fs_label[i]);
            OCG_MI_ITEM(920 + i, lbl);
        }
        ocg_menu_x_set(g_file_scope_btn.left);
        ocg_menu_y_set(g_file_scope_btn.bottom + 4);
    }
    ocg_ui_menu_set(OCG_MENU_SECTION); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1); ocg_menu_w_set(200);
    /* Opened from a right-aligned button, so it would otherwise hang off the
     * pane; pull it back under its own right edge. */
    float rightof = which == 0 ? g_file_type_btn.right
                  : which == 1 ? g_file_sort_btn.right : g_file_scope_btn.right;
    if (ocg_menu_x() + ocg_menu_w() > rightof) ocg_menu_x_set(rightof - ocg_menu_w());
}

static int file_passes(const oca_model *m, const oca_file_view *f) {
    if (g_file_filter != OCG_FF_ALL && ocg_draw_file_kind(f->mime) != g_file_filter) return 0;
    if (g_file_scope == OCG_FS_MINE   && f->uploader_id != m->user_id) return 0;
    if (g_file_scope == OCG_FS_THEIRS && f->uploader_id == m->user_id) return 0;
    /* Belt and braces with the refetch: the model still holds the previous
     * channel's page for the frame between the click and the reply, and a list
     * that briefly shows the wrong channel's files is a bug the user sees. */
    if (g_file_chan && f->channel_id != g_file_chan) return 0;
    if (!ocg_ui_istrstr(f->filename, g_file_q)) return 0;
    return 1;
}

static int file_cmp(const void *pa, const void *pb) {
    const oca_file_view *a = &g_fsortm->files[*(const int *)pa];
    const oca_file_view *b = &g_fsortm->files[*(const int *)pb];
    if (g_file_sort == OCG_FSORT_NAME)    return SDL_strcasecmp(a->filename, b->filename);
    if (g_file_sort == OCG_FSORT_LARGEST) return a->size == b->size ? 0 : (a->size < b->size ? 1 : -1);
    return a->created_at == b->created_at ? 0 : (a->created_at < b->created_at ? 1 : -1);
}

static void files_build_order(const oca_model *m) {
    g_n_forder = 0;
    for (size_t i = 0; i < m->n_files && g_n_forder < (int)OCW_MAX_FILE_LIST; i++)
        if (file_passes(m, &m->files[i])) g_forder[g_n_forder++] = (int)i;
    /* RECENT is already the server's order; re-sorting it would only risk
     * disagreeing with the daemon about ties. */
    if (g_file_sort != OCG_FSORT_RECENT && g_n_forder > 1) {
        g_fsortm = m;
        qsort(g_forder, (size_t)g_n_forder, sizeof g_forder[0], file_cmp);
    }
}

/* The channel census behind the left column. Counted ONLY while we are showing
 * everything: once a channel is picked the model holds just that channel's
 * files, and recounting there would collapse the column to the one row you are
 * standing on — the list you navigate by would vanish as you used it. */
static void files_index(const oca_model *m) {
    /* the SERVER computes this now (one GROUP BY over attachments), so the
     * column is complete instead of "whatever channels appear in the newest 200
     * files". Nothing here counts any more — it just copies the census across. */
    g_n_fchan = 0;
    for (size_t i = 0; i < m->n_fchans && g_n_fchan < (int)(sizeof g_fchan / sizeof g_fchan[0]); i++) {
        g_fchan[g_n_fchan].id = m->fchans[i].channel_id;
        g_fchan[g_n_fchan].n  = (int)m->fchans[i].count;
        g_n_fchan++;
    }
}

/* The filter chips. Returns the y below them.
 *
 * `full` is the workspace Files view, which gets the search box and the two
 * dropdowns; a channel's Files TAB gets the plain chip row it always had. The
 * tab is 300px of a middle column that already has a search of its own, and
 * three filter surfaces stacked in it would be chrome outweighing content. */
static float draw_file_filters(ocg_gfx *rt, ocg_rectf body, int full) {
    float y = body.top + 8;

    /* Name search is the top bar's field, its text in g_file_q. */
    (void)full;

    for (int i = 0; i < OCG_FS_SCOPES; i++) g_file_scopes[i] = ocg_draw_rf(0, 0, 0, 0);
    for (int i = 0; i < OCG_FF_KINDS;  i++) g_file_filters[i] = ocg_draw_rf(0, 0, 0, 0);

    /* THE RUNS HAVE TO BE TOLD ABOUT EACH OTHER.
     *
     * The chips are laid left to right from the pane's left edge and the
     * dropdowns right to left from its right edge, and until now neither
     * measured the other. At 100% they happened to clear; from 125% up the
     * labels grew until the runs met and the row drew one on top of the other
     * -- "Shared by you" buried under "Types", a fragment of a third label
     * showing through the gap, and the click targets overlapping with them, so
     * pressing a filter could select the one underneath.
     *
     * The arrangement is a MEASUREMENT now, not a property of which pane this
     * is. Three tiers, each tried against the width actually available and the
     * first that fits taken: chips for the axis you switch most, then that axis
     * folded into a dropdown like the channel tab already does, then sort
     * dropped -- it is the axis with a sensible default and the least traffic,
     * so it is the right thing to lose last and the only thing to lose.
     *
     * Deciding by measurement rather than by pane is what stops this coming
     * back at a scale nobody tried: there is no width at which the row lays out
     * two runs into the same pixels, because it does not lay out a tier it has
     * not confirmed fits. */
    {
        const char *type_lbl = g_file_filter == OCG_FF_ALL ? "Types" : ocg_files_ff_label[g_file_filter];
        const char *scope_lbl = g_file_scope == OCG_FS_ALL ? "Anyone" : ocg_files_fs_label[g_file_scope];
        float avail = (body.right - 20) - (body.left + 20);
        float w_chips = 0;
        for (int i = 0; i < OCG_FS_SCOPES; i++)
            w_chips += ocg_draw_text_width(ocg_files_fs_label[i], ocg_draw_meta()) + 22 + 6;
        float w_type  = ocg_draw_drop_w(type_lbl),  w_sort = ocg_draw_drop_w(ocg_files_fsort_label[g_file_sort]);
        float w_scope = ocg_draw_drop_w(scope_lbl);
        /* A gap the two runs may not close: touching, they read as one control. */
        const float GAP = 16.0f;

        int tier;
        if (full && w_chips + GAP + w_type + 8 + w_sort <= avail)          tier = 0;
        else if (full && w_scope + 8 + w_type + 8 + w_sort <= avail)       tier = 1;
        else                                                              tier = 2;

        if (tier == 0) {
            /* Left: ownership, the axis you switch most often, so it stays one
             * click. Right: type and sort, folded into dropdowns — as four
             * always-visible chips, type cost the width the filename column
             * wanted to state an axis most users leave on "All". */
            float fx = body.left + 20;
            for (int i = 0; i < OCG_FS_SCOPES; i++) {
                g_file_scopes[i] = ocg_draw_chip(rt, fx, y, ocg_files_fs_label[i], g_file_scope == i,
                                        OCG_COL_ACCENT);
                fx = g_file_scopes[i].right + 6;
            }
            g_file_sort_btn  = ocg_draw_drop_btn(rt, body.right - 20, y,
                                        ocg_files_fsort_label[g_file_sort],
                                        g_file_sort != OCG_FSORT_RECENT);
            g_file_type_btn  = ocg_draw_drop_btn(rt, g_file_sort_btn.left - 8, y, type_lbl,
                                        g_file_filter != OCG_FF_ALL);
            g_file_scope_btn = ocg_draw_rf(0, 0, 0, 0);
        } else {
            /* The channel TAB is ~300px of a middle column, and the full view at
             * the largest scales is no wider in the sense that matters. Chips do
             * not fit: scope alone measures nearly the whole width, and drawing
             * both axes as chips overlapped them into an unreadable smear. Sort
             * survives the fold only while there is room for it AND only in the
             * full view, which is the one place it can be reached at all —
             * inside a channel, newest-first is the order people expect and the
             * list is short. */
            float rx = body.right - 20;
            if (tier == 1) {
                g_file_sort_btn = ocg_draw_drop_btn(rt, rx, y, ocg_files_fsort_label[g_file_sort],
                                           g_file_sort != OCG_FSORT_RECENT);
                rx = g_file_sort_btn.left - 8;
            } else {
                g_file_sort_btn = ocg_draw_rf(0, 0, 0, 0);
            }
            g_file_scope_btn = ocg_draw_drop_btn(rt, rx, y, scope_lbl, g_file_scope != OCG_FS_ALL);
            g_file_type_btn  = ocg_draw_drop_btn(rt, g_file_scope_btn.left - 8, y, type_lbl,
                                        g_file_filter != OCG_FF_ALL);
        }
    }
    return y + 32;
}

/* One list of files, used by both the channel's Files tab and the workspace-wide
 * Files view. `show_channel` adds which channel each file came from — essential
 * across channels, noise inside one. */
static void draw_file_rows(ocg_gfx *rt, const oca_model *m, ocg_rectf body,
                           float y, int show_channel, int in_view) {
    files_build_order(m);
    g_n_filerows = 0;
    /* Scrolling, through the offset five other panes already share. The
     * list used to stop at the pane edge and merely COUNT what it could not show,
     * which told you the rows existed and still refused to reach them. */
    float rowh = OCG_UIS(50.0f);
    ocg_rectf list = ocg_draw_rf(body.left, y, body.right, body.bottom);
    /* Under View raw's viewer the list is drawn at its top without taking the
     * one scroll offset the app keeps (ocg_draw_ovl_use): the viewer on top
     * needs it, and two lists using it in one frame reset each other. */
    int under_viewer = ocg_ui_sv_open();
    if (under_viewer) {
        ocg_gfx_clip_push(rt, ocg_draw_gr(list));
        y = list.top + 6;
    } else {
        ocg_draw_ovl_use(OCG_OVL_FILES);
        y = ocg_draw_ovl_begin(rt, list, (float)g_n_forder * rowh + 16);
    }
    for (int oi = 0; oi < g_n_forder; oi++) {
        size_t i = (size_t)g_forder[oi];
        const oca_file_view *f = &m->files[i];
        if (y + rowh < list.top) { y += rowh; continue; }   /* scrolled above */
        if (y > list.bottom) break;
        ocg_rectf row = ocg_draw_rf(body.left + 12, y, body.right - 12, y + 46);
        if (g_hover_filerow == f->id) ocg_draw_fill_round(rt, row, OCG_R_CONTROL, OCG_COL_HOVER);

        ocg_draw_file_badge(rt, f, ocg_draw_rf(row.left + 8, y + 8, row.left + 42, y + 38));
        /* The name and details stop short of the buttons: Download, Add to
         * folder in the Files view, and View raw when the file offers it. */
        float text_r = row.right - 100;
        if (in_view && !f->reclaimed)
            text_r -= ocg_draw_text_width(removable_here() ? "Remove" : "Add to folder", ocg_draw_meta()) + 32;
        if (ocg_transcript_file_viewable(f->mime, f->size, f->reclaimed))
            text_r -= ocg_draw_text_width("View raw", ocg_draw_meta()) + 26;
        ocg_draw_text(rt, f->filename, ocg_draw_ui(), ocg_draw_rf(row.left + 52, y + 4, text_r, y + 24),
                  f->reclaimed ? OCG_COL_FAINT : OCG_COL_TEXT);

        /* Uploader, size, date — and the channel when this list spans them. A
         * reclaimed row says so rather than offering a download that cannot
         * work (REQ-215/217). */
        const char *who = oca_model_user_name((oca_model *)m, f->uploader_id);
        char sub[256], when[24] = "", sz[32], chan[80] = "";
        if (f->created_at) {
            time_t t = (time_t)(f->created_at / 1000);
            struct tm tv;
            if (ocs_localtime_r(&t, &tv)) strftime(when, sizeof when, "%d %b", &tv);
        }
        if (f->size >= 1024 * 1024) snprintf(sz, sizeof sz, "%.1f MB", (double)f->size / (1024 * 1024));
        else if (f->size >= 1024)   snprintf(sz, sizeof sz, "%.0f KB", (double)f->size / 1024);
        else                        snprintf(sz, sizeof sz, "%llu B", (unsigned long long)f->size);
        if (show_channel) {
            const oca_channel *fc = oca_model_channel((oca_model *)m, f->channel_id);
            if (fc && fc->name && fc->name[0]) snprintf(chan, sizeof chan, "#%s \u00B7 ", fc->name);
        }
        snprintf(sub, sizeof sub, "%s%s \u00B7 %s \u00B7 %s%s", chan,
                 (who && who[0]) ? who : "someone", sz, when,
                 f->reclaimed ? "  \u00B7 no longer stored" : "");
        /* Its details: where it was shared and how many can see it (REQ-143). */
        int details = g_details_id == f->id && !f->reclaimed;
        if (details) {
            if (m->file_access_id != f->id) snprintf(sub, sizeof sub, "Loading\u2026");
            else if (m->file_access_kind == OCW_CHANNEL_KIND_DM)
                snprintf(sub, sizeof sub, "Shared in a direct message \u00B7 Visible to %u %s in conversations you can see",
                         (unsigned)m->file_access_members, m->file_access_members == 1 ? "person" : "people");
            else
                snprintf(sub, sizeof sub, "Shared in #%s \u00B7 Visible to %u %s in conversations you can see", m->file_access_name,
                         (unsigned)m->file_access_members, m->file_access_members == 1 ? "person" : "people");
        }
        ocg_rectf subr = ocg_draw_rf(row.left + 52, y + 24, text_r, y + 42);
        ocg_draw_text(rt, sub, ocg_draw_meta(), subr, details ? OCG_COL_MUTED : OCG_COL_FAINT);
        if (details) {
            char aid[48];
            snprintf(aid, sizeof aid, "file.row.%llu.access", (unsigned long long)f->id);
            ocg_draw_control(aid, sub, subr);
        }

        if (!f->reclaimed) {
            ocg_rectf dl = ocg_draw_rf(row.right - 86, y + 12, row.right - 12, y + 34);
            ocg_draw_stroke_round(rt, dl, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            ocg_draw_meta()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, "Download", ocg_draw_meta(), dl, OCG_COL_MUTED);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
            /* Into one of my folders, or in a folder, out of it (REQ-143): in the Files view. */
            ocg_rectf add = ocg_draw_rf(0, 0, 0, 0);
            if (in_view) {
                const char *al = removable_here() ? "Remove" : "Add to folder";
                float aw = ocg_draw_text_width(al, ocg_draw_meta()) + 24;
                add = ocg_draw_rf(dl.left - 8 - aw, dl.top, dl.left - 8, dl.bottom);
                ocg_draw_stroke_round(rt, add, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
                ocg_draw_meta()->align = ST_ALIGN_CENTER;
                ocg_draw_text(rt, al, ocg_draw_meta(), add, OCG_COL_MUTED);
                ocg_draw_meta()->align = ST_ALIGN_LEFT;
                char aid[48], an[200];
                snprintf(aid, sizeof aid, "file.row.%llu.folder", (unsigned long long)f->id);
                if (removable_here()) snprintf(an, sizeof an, "Remove %s from this folder", f->filename[0] ? f->filename : "file");
                else               snprintf(an, sizeof an, "Add %s to a folder", f->filename[0] ? f->filename : "file");
                ocg_draw_control(aid, an, add);
            }
            /* View raw, before them, on a text file small enough to hold. */
            ocg_rectf raw = ocg_draw_rf(0, 0, 0, 0);
            if (ocg_transcript_file_viewable(f->mime, f->size, f->reclaimed)) {
                float rw = ocg_draw_text_width("View raw", ocg_draw_meta()) + 20;
                float rr = add.right > add.left ? add.left : dl.left;
                raw = ocg_draw_rf(rr - 6 - rw, dl.top, rr - 6, dl.bottom);
                ocg_draw_stroke_round(rt, raw, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
                ocg_draw_meta()->align = ST_ALIGN_CENTER;
                ocg_draw_text(rt, "View raw", ocg_draw_meta(), raw, OCG_COL_MUTED);
                ocg_draw_meta()->align = ST_ALIGN_LEFT;
                char raid[48], ran[200];
                snprintf(raid, sizeof raid, "file.row.%llu.raw", (unsigned long long)f->id);
                snprintf(ran, sizeof ran, "View %s raw", f->filename[0] ? f->filename : "file");
                ocg_draw_control(raid, ran, raw);
            }
            /* Details: who can see it (REQ-143). */
            const char *il = details ? "Hide details" : "Details";
            float iw = ocg_draw_text_width(il, ocg_draw_meta()) + 24;
            float ir = (raw.right > raw.left ? raw.left : add.right > add.left ? add.left : dl.left) - 8;
            ocg_rectf info = ocg_draw_rf(ir - iw, dl.top, ir, dl.bottom);
            ocg_draw_stroke_round(rt, info, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            ocg_draw_meta()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, il, ocg_draw_meta(), info, OCG_COL_MUTED);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
            {
                char iid[48], in[200];
                snprintf(iid, sizeof iid, "file.row.%llu.details", (unsigned long long)f->id);
                snprintf(in, sizeof in, "%s of %s", il, f->filename[0] ? f->filename : "file");
                ocg_draw_control(iid, in, info);
            }
            if (g_n_filerows < (int)(sizeof g_filerows / sizeof g_filerows[0])) {
                g_filerows[g_n_filerows].row = row;
                g_filerows[g_n_filerows].dl  = dl;
                g_filerows[g_n_filerows].raw = raw;
                g_filerows[g_n_filerows].ix  = (int)i;
                g_filerows[g_n_filerows].add = add;
                g_filerows[g_n_filerows].info = info;
                g_n_filerows++;
            }
            char aid[48], an[200];   /* as a control (REQ-290) */
            snprintf(aid, sizeof aid, "file.row.%llu.download", (unsigned long long)f->id);
            snprintf(an, sizeof an, "Download %s", f->filename[0] ? f->filename : "file");
            ocg_draw_control(aid, an, dl);
        }
        y += rowh;
    }
    if (under_viewer) ocg_gfx_clip_pop(rt);
    else ocg_draw_ovl_end(rt, list);
    if (!g_n_forder && m->n_files) {
        char none[160];
        if (g_file_q[0]) snprintf(none, sizeof none, "No file here is named like “%s”.", g_file_q);
        else            snprintf(none, sizeof none, "Nothing of that type here.");
        ocg_draw_text(rt, none, ocg_draw_meta(),
                  ocg_draw_rf(body.left + 20, y + 6, body.right - 20, y + 26), OCG_COL_FAINT);
    }
    /* The "%d more — narrow the filters" line is gone: it existed only
     * because the list could not scroll, and a count of unreachable rows is a worse
     * answer than a scrollbar. The 200-row SERVER cap below is different — that one
     * is a real limit and still has to be said. */
    /* The daemon answers a page at a time and says when more remain (REQ-143):
     * a button that asks for them, where the apology for an unreachable tail
     * used to be. While a page is on its way it says so and refuses a second
     * press, since the request in flight is the one that answers it. */
    g_file_more_btn = ocg_draw_rf(0, 0, 0, 0);
    if (m->files_more && y < body.bottom) {
        const char *lbl = m->filelist_loading ? "Loading\u2026" : "Load more";
        float bw = ocg_draw_text_width(lbl, ocg_draw_ui()) + OCG_UIS(32), bh = OCG_UIS(30);
        ocg_rectf b = ocg_draw_rf(body.left + 20, y + 8, body.left + 20 + bw, y + 8 + bh);
        int hot = !m->filelist_loading && ocg_draw_in_rect(b, (float)ocg_draw_mouse_x(), (float)ocg_draw_mouse_y()) && !ocg_ui_pointer_blocked();
        ocg_draw_fill_round(rt, b, OCG_R_CONTROL, hot ? OCG_COL_HOVER : OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_ui()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, lbl, ocg_draw_ui(), ocg_draw_rf(b.left, b.top + OCG_UIS(4), b.right, b.bottom),
                  m->filelist_loading ? OCG_COL_MUTED : OCG_COL_TEXT);
        ocg_draw_ui()->align = ST_ALIGN_LEFT;
        if (!m->filelist_loading) g_file_more_btn = b;
    }
}

void ocg_files_draw_filelist(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    ocg_rectf body = reg;
    g_n_filerows = 0;
    if (m->filelist_loading) { ocg_draw_overlay_empty(rt, body, "Loading\u2026"); return; }
    if (m->n_files == 0) {
        ocg_draw_overlay_empty(rt, body, "No files shared in this channel yet.");
        return;
    }
    float y = draw_file_filters(rt, body, 0);
    draw_file_rows(rt, m, body, y, 0, 0);
}

/* "MY FOLDERS" (REQ-143), under "All files": New folder, then each with its count. */
static float draw_folder_rows(ocg_gfx *rt, const oca_model *m, float y, float h) {
    g_n_folder_rows = 0;
    ocg_draw_text(rt, "MY FOLDERS", ocg_draw_meta(), ocg_draw_rf(OCG_RAIL_W + 16, y, OCG_RAIL_W + OCG_SIDEBAR_W - 40, y + 20),
              OCG_COL_FAINT);
    g_folder_new = ocg_draw_rf(OCG_RAIL_W + OCG_SIDEBAR_W - 34, y - 2, OCG_RAIL_W + OCG_SIDEBAR_W - 12, y + 20);
    if (ocg_draw_in_rect(g_folder_new, ocg_draw_mouse_x(), ocg_draw_mouse_y()))
        ocg_draw_fill_round(rt, g_folder_new, OCG_R_CONTROL, OCG_COL_HOVER);
    ocg_draw_lucide(rt, OCP_ICON_PLUS, ocg_draw_rf(g_folder_new.left + 4, g_folder_new.top + 4, g_folder_new.right - 4, g_folder_new.bottom - 4),
                    OCG_COL_MUTED);
    ocg_draw_control("files.folder.new", "New folder", g_folder_new);
    y += 22;
    for (uint16_t i = 0; i < m->n_file_folders && y < h - 80; i++) {
        const oca_file_folder *f = &m->file_folders[i];
        ocg_rectf r = ocg_draw_rf(OCG_RAIL_W + 8, y, OCG_RAIL_W + OCG_SIDEBAR_W - 8, y + 28);
        int on = g_file_folder == f->id;
        if (on) ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_SELECT);
        if (f->kind == OCW_FOLDER_KIND_STARRED)
            ocg_draw_text(rt, "\xE2\x98\x85", ocg_draw_ui(), ocg_draw_rf(r.left + 9, y + 3, r.left + 30, y + 25), on ? OCG_COL_TEXT : OCG_COL_MUTED);
        else ocg_draw_lucide(rt, f->kind == OCW_FOLDER_KIND_RECENT ? OCP_ICON_ACTIVITY : OCP_ICON_BOOKMARK, ocg_draw_rf(r.left + 10, y + 7, r.left + 24, y + 21), on ? OCG_COL_TEXT : OCG_COL_MUTED);
        ocg_draw_text(rt, f->name, ocg_draw_ui(), ocg_draw_rf(r.left + 32, y + 3, r.right - 44, y + 25), on ? OCG_COL_TEXT : OCG_COL_MUTED);
        char cnt[16]; snprintf(cnt, sizeof cnt, "%u", (unsigned)f->count);
        ocg_draw_meta()->align = ST_ALIGN_RIGHT;
        ocg_draw_text(rt, cnt, ocg_draw_meta(), ocg_draw_rf(r.right - 40, y + 5, r.right - 10, y + 25), OCG_COL_FAINT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        char aid[48], an[120];
        snprintf(aid, sizeof aid, "files.folder.%llu", (unsigned long long)f->id);
        snprintf(an, sizeof an, "%s, %u file%s", f->name, (unsigned)f->count, f->count == 1 ? "" : "s");
        ocg_draw_control(aid, an, r);
        g_folder_rows[g_n_folder_rows] = r;
        g_folder_row_id[g_n_folder_rows++] = f->id;
        y = r.bottom + 2;
    }
    int own = 0;
    for (uint16_t i = 0; i < m->n_file_folders; i++) own += m->file_folders[i].kind == OCW_FOLDER_KIND_OWN;
    if (!own) {
        ocg_draw_text(rt, "Keep files together in folders only you see.", ocg_draw_meta_w(),
                      ocg_draw_rf(OCG_RAIL_W + 16, y, OCG_RAIL_W + OCG_SIDEBAR_W - 12, y + 40), OCG_COL_FAINT);
        y += 40;
    }
    return y + 8;
}

void ocg_files_draw_chan_column(ocg_gfx *rt, const oca_model *m, float h,
                             const char *title, const char *all_label, int all_icon,
                             const ocg_gui_chan_count *census, int n_census,
                             uint64_t sel, ocg_rectf *rows, int *n_rows,
                             const char *empty_hint, const char *foot, int folders)
{
    ocg_draw_sidebar_surface(rt, h);
    ocg_draw_text(rt, title, ocg_draw_display(), ocg_draw_rf(OCG_RAIL_W + 16, 0, OCG_RAIL_W + OCG_SIDEBAR_W - 12, OCG_EMOJI_HEADER_H),
              OCG_COL_TEXT);
    *n_rows = 0;
    float y = OCG_EMOJI_HEADER_H + 6;
    {
        ocg_rectf r = ocg_draw_rf(OCG_RAIL_W + 8, y, OCG_RAIL_W + OCG_SIDEBAR_W - 8, y + 30);
        if (!sel) ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_SELECT);
        ocg_draw_lucide(rt, all_icon, ocg_draw_rf(r.left + 8, y + 7, r.left + 24, y + 23),
                    sel ? OCG_COL_MUTED : OCG_COL_TEXT);
        ocg_draw_text(rt, all_label, ocg_draw_ui(), ocg_draw_rf(r.left + 32, y + 4, r.right - 8, y + 26),
                  sel ? OCG_COL_MUTED : OCG_COL_TEXT);
        rows[(*n_rows)++] = r;
        y = r.bottom + 8;
    }
    if (folders) y = draw_folder_rows(rt, m, y, h);
    else { g_n_folder_rows = 0; g_folder_new = ocg_draw_rf(0, 0, 0, 0); }
    ocg_draw_text(rt, "CHANNELS", ocg_draw_meta(), ocg_draw_rf(OCG_RAIL_W + 16, y, OCG_RAIL_W + OCG_SIDEBAR_W - 12, y + 20),
              OCG_COL_FAINT);
    y += 22;
    for (int i = 0; i < n_census && y < h - 40 && *n_rows < 65; i++) {
        const oca_channel *c = oca_model_channel((oca_model *)m, census[i].id);
        char label[96];
        if (c && c->kind == OCW_CHANNEL_KIND_DM) {
            const char *pn = oca_model_user_name((oca_model *)m, c->peer_id);
            snprintf(label, sizeof label, "@ %s", (pn && pn[0]) ? pn : "dm");
        } else {
            snprintf(label, sizeof label, "#%s", (c && c->name[0]) ? c->name : "channel");
        }
        ocg_rectf r = ocg_draw_rf(OCG_RAIL_W + 8, y, OCG_RAIL_W + OCG_SIDEBAR_W - 8, y + 28);
        int on = (sel == census[i].id);
        if (on) ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_SELECT);
        ocg_draw_text(rt, label, ocg_draw_ui(), ocg_draw_rf(r.left + 12, y + 3, r.right - 44, y + 25),
                  on ? OCG_COL_TEXT : OCG_COL_MUTED);
        char cnt[16]; snprintf(cnt, sizeof cnt, "%d", census[i].n);
        ocg_draw_meta()->align = ST_ALIGN_RIGHT;
        ocg_draw_text(rt, cnt, ocg_draw_meta(), ocg_draw_rf(r.right - 40, y + 5, r.right - 10, y + 25), OCG_COL_FAINT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        rows[(*n_rows)++] = r;
        y = r.bottom + 2;
    }
    if (!n_census)
        /* WRAPPING: meta does not, so this sentence was cut mid-word at the
         * sidebar's edge — "once something i". */
        ocg_draw_text(rt, empty_hint, ocg_draw_meta_w(),
                  ocg_draw_rf(OCG_RAIL_W + 16, y + 2, OCG_RAIL_W + OCG_SIDEBAR_W - 12, y + 76), OCG_COL_FAINT);
    else if (foot)
        ocg_draw_text(rt, foot, ocg_draw_meta(), ocg_draw_rf(OCG_RAIL_W + 16, h - 26, OCG_RAIL_W + OCG_SIDEBAR_W - 12, h - 6),
                  OCG_COL_FAINT);
}

void ocg_files_draw_files_sidebar(ocg_gfx *rt, const oca_model *m, float h) {
    files_index(m);
    ocg_files_draw_chan_column(rt, m, h, "Files", "All files", OCP_ICON_FILE,
                     g_fchan, g_n_fchan, g_file_deleted || g_file_folder ? UINT64_MAX : g_file_chan,   /* neither, in a folder or Recently deleted */
                     g_fchan_rows, &g_n_fchan_rows,
                     "Channels appear here once something is shared in them.",
                     NULL, 1);   /* the census is exact now, so no caveat to state */
    /* Recently deleted (REQ-052), at the foot: files a delete took away,
     * while they can still be posted again. */
    g_fdel_row = ocg_draw_rf(OCG_RAIL_W + 8, h - 40, OCG_RAIL_W + OCG_SIDEBAR_W - 8, h - 10);
    if (g_file_deleted) ocg_draw_fill_round(rt, g_fdel_row, OCG_R_CONTROL, OCG_COL_SELECT);
    ocg_draw_lucide(rt, OCP_ICON_UNDO, ocg_draw_rf(g_fdel_row.left + 8, g_fdel_row.top + 7, g_fdel_row.left + 24, g_fdel_row.top + 23),
                    g_file_deleted ? OCG_COL_TEXT : OCG_COL_MUTED);
    ocg_draw_text(rt, "Recently deleted", ocg_draw_ui(), ocg_draw_rf(g_fdel_row.left + 32, g_fdel_row.top + 4, g_fdel_row.right - 8, g_fdel_row.bottom - 4),
                  g_file_deleted ? OCG_COL_TEXT : OCG_COL_MUTED);
    ocg_draw_control("files.deleted", "Recently deleted", g_fdel_row);
}

/* Recently deleted's list: each file with where it was, when and by whom it
 * was deleted, and Restore. */
static void draw_deleted(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    g_n_fdel_hits = 0;
    /* The file list's own buttons are not drawn here: their places are not theirs. */
    g_file_type_btn = g_file_sort_btn = g_file_scope_btn = ocg_draw_rf(0, 0, 0, 0);
    for (int i = 0; i < OCG_FF_KINDS; i++) g_file_filters[i] = ocg_draw_rf(0, 0, 0, 0);
    for (int i = 0; i < OCG_FS_SCOPES; i++) g_file_scopes[i] = ocg_draw_rf(0, 0, 0, 0);
    if (!m->n_dfiles) {
        ocg_draw_overlay_empty(rt, body, "Nothing to restore. A file stays here for a while after the message it was in is deleted.");
        return;
    }
    float y = body.top + 8, rowh = OCG_UIS(52);
    for (uint16_t i = 0; i < m->n_dfiles && y + rowh <= body.bottom; i++) {
        const oca_deleted_file *f = &m->dfiles[i];
        int gone = 0;
        for (int k = 0; k < g_n_restored && k < 32; k++) gone |= g_restored[k] == f->id;
        if (gone) continue;
        ocg_rectf row = ocg_draw_rf(body.left + 16, y, body.right - 16, y + rowh - 6);
        ocg_draw_lucide(rt, OCP_ICON_FILE, ocg_draw_rf(row.left + 4, y + 8, row.left + 22, y + 26), OCG_COL_MUTED);
        ocg_draw_text(rt, f->name, ocg_draw_ui(), ocg_draw_rf(row.left + 32, y + 4, row.right - 120, y + 24), OCG_COL_TEXT);
        const oca_channel *c = oca_model_channel((oca_model *)m, f->channel_id);
        const char *who = oca_model_user_name((oca_model *)m, f->deleted_by);
        char when[24], meta[300], size[32];
        ocg_ui_rel_time(f->deleted_at, when, sizeof when);
        if (f->size >= 1048576) snprintf(size, sizeof size, "%.1f MB", (double)f->size / 1048576.0);
        else snprintf(size, sizeof size, "%llu KB", (unsigned long long)((f->size + 1023) / 1024));
        snprintf(meta, sizeof meta, "%s \u00B7 %s%s \u00B7 deleted %s by %s", size,
                 c && c->kind != OCW_CHANNEL_KIND_DM ? "#" : "", c && c->name ? c->name : "a conversation",
                 when, who && who[0] ? who : "someone");
        ocg_draw_text(rt, meta, ocg_draw_meta(), ocg_draw_rf(row.left + 32, y + 24, row.right - 120, y + 44), OCG_COL_FAINT);
        ocg_rectf rb = ocg_draw_rf(row.right - 100, y + 10, row.right - 8, y + 36);
        ocg_draw_stroke_round(rt, rb, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "Restore", ocg_draw_meta(), rb, OCG_COL_TEXT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        char aid[48], nm[320];
        snprintf(aid, sizeof aid, "files.restore.%llu", (unsigned long long)f->id);
        snprintf(nm, sizeof nm, "Restore %s", f->name);
        ocg_draw_control(aid, nm, rb);
        if (g_n_fdel_hits < (int)(sizeof g_fdel_hits / sizeof g_fdel_hits[0])) {
            g_fdel_hits[g_n_fdel_hits].r = rb; g_fdel_hits[g_n_fdel_hits].id = f->id; g_n_fdel_hits++;
        }
        y += rowh;
    }
}

void ocg_files_draw_files_view(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    ocg_draw_fill(rt, ocg_draw_rf(reg.left, reg.top, reg.right, reg.top + OCG_EMOJI_HEADER_H), OCG_COL_HEADER);
    char title[96] = "All files";
    /* An open folder: gone (deleted elsewhere), back to all files; changed, its
     * files asked for again, since what is in it is what changed. */
    const oca_file_folder *of = g_file_folder ? folder_of(m, g_file_folder) : NULL;
    if (g_file_folder && m->folders_seq != g_folder_seen_seq) {
        g_folder_seen_seq = m->folders_seq;
        if (!of) open_all_files();
        else if (ocg_ui_client()) oca_client_list_folder_files(ocg_ui_client(), g_file_folder);
    }
    g_folder_rename = g_folder_delete = ocg_draw_rf(0, 0, 0, 0);
    if (g_file_deleted) {
        snprintf(title, sizeof title, "Recently deleted");
    } else if (of) {
        snprintf(title, sizeof title, "%s", of->name);
    } else if (g_file_chan) {
        const oca_channel *c = oca_model_channel((oca_model *)m, g_file_chan);
        snprintf(title, sizeof title, "Files in #%s", (c && c->name[0]) ? c->name : "channel");
    }
    g_file_from_clear = ocg_draw_rf(0, 0, 0, 0);
    if (m->filelist_uploader) {
        /* One person's: said, with a chip that goes back to everyone's. */
        const char *who = oca_model_user_name(m, m->filelist_uploader);
        snprintf(title, sizeof title, "Files from %s", (who && who[0]) ? who : "someone");
        float tw = ocg_draw_text_width(title, ocg_draw_display());
        float cw = ocg_draw_text_width("Everyone's \xC3\x97", ocg_draw_meta()) + 20;
        float cx = reg.left + 20 + tw + 14;
        if (cx + cw > reg.right - 130) cx = reg.right - 130 - cw;
        g_file_from_clear = ocg_draw_rf(cx, reg.top + 16, cx + cw, reg.top + 40);
        ocg_draw_chip_r(rt, g_file_from_clear, "Everyone's \xC3\x97", 0);
        ocg_draw_control("files.from.clear", "Show everyone's files", g_file_from_clear);
    }
    ocg_draw_text(rt, title, ocg_draw_display(), ocg_draw_rf(reg.left + 20, reg.top,
                  g_file_from_clear.right > 0 ? g_file_from_clear.left - 8 : reg.right - 130, reg.top + OCG_EMOJI_HEADER_H),
              OCG_COL_TEXT);
    /* Slack's "+ New" is an upload for us, and this is the one screen where that
     * is the obvious next thing to do. */
    g_file_up_btn = ocg_draw_rf(reg.right - 116, reg.top + 14, reg.right - 20, reg.top + 42);
    ocg_draw_fill_round(rt, g_file_up_btn, OCG_R_CONTROL, OCG_COL_ACCENT);
    ocg_draw_meta()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, "Upload", ocg_draw_meta(), g_file_up_btn, OCG_COL_ON_ACCENT);
    if (of && of->kind == OCW_FOLDER_KIND_OWN) {   /* the open folder's own two */
        const char *lb[2] = { "Rename", "Delete folder" };
        ocg_rectf *out[2] = { &g_folder_rename, &g_folder_delete };
        static const char *const aid[2] = { "files.folder.rename", "files.folder.delete" };
        float x = g_file_up_btn.left - 10;
        for (int k = 0; k < 2; k++) {
            float bw = ocg_draw_text_width(lb[k], ocg_draw_meta()) + 28;
            ocg_rectf b = ocg_draw_rf(x - bw, g_file_up_btn.top, x, g_file_up_btn.bottom);
            if (ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_HOVER);
            ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            ocg_draw_text(rt, lb[k], ocg_draw_meta(), b, k ? OCG_COL_DANGER : OCG_COL_MUTED);
            ocg_draw_control(aid[k], lb[k], b);
            *out[k] = b;
            x = b.left - 8;
        }
    }
    ocg_draw_meta()->align = ST_ALIGN_LEFT;
    ocg_draw_fill(rt, ocg_draw_rf(reg.left, reg.top + OCG_EMOJI_HEADER_H - 1, reg.right, reg.top + OCG_EMOJI_HEADER_H), OCG_COL_BORDER);
    ocg_rectf body = ocg_draw_rf(reg.left, reg.top + OCG_EMOJI_HEADER_H, reg.right, reg.bottom);

    g_n_filerows = 0;
    if (g_file_deleted) { draw_deleted(rt, m, body); return; }
    if (m->filelist_loading) { ocg_draw_overlay_empty(rt, body, "Loading\u2026"); return; }
    /* The filter row is drawn even with nothing to show: it is how you get BACK
     * from a filter that matched nothing, and hiding it strands the user. */
    float y = draw_file_filters(rt, body, 1);
    if (m->n_files == 0) {
        ocg_draw_overlay_empty(rt, ocg_draw_rf(body.left, y, body.right, body.bottom),
                      of && of->kind == OCW_FOLDER_KIND_STARRED ? "Nothing starred yet. Star a file from its Add to folder button."
                      : of && of->kind == OCW_FOLDER_KIND_RECENT ? "Nothing opened yet."
                      : of ? "Nothing in this folder yet. Add a file to it from its Add to folder button."
                      : g_file_chan ? "Nothing shared in this channel yet."
                                    : "No files shared anywhere you can see yet.");
        g_n_forder = 0;
        return;
    }
    draw_file_rows(rt, m, body, y, !g_file_chan, 1);
}

/* This component's state, as the other components reach it. */
int  ocg_files_file_filter(void) { return g_file_filter; }
void ocg_files_file_filter_set(int kind) { g_file_filter = kind; }
void ocg_files_file_scope_set(int scope) { g_file_scope = scope; }
const ocg_rectf *ocg_files_file_scopes(void) { return g_file_scopes; }
void ocg_files_file_chan_set(uint64_t cid) { g_file_chan = cid; g_file_folder = 0; }
int  ocg_files_file_sort(void) { return g_file_sort; }
void ocg_files_file_sort_set(int sort) { g_file_sort = sort; }
char *ocg_files_file_q(void) { return g_file_q; }
ocg_rectf ocg_files_file_type_btn(void) { return g_file_type_btn; }
ocg_rectf ocg_files_file_sort_btn(void) { return g_file_sort_btn; }
ocg_rectf ocg_files_file_up_btn(void) { return g_file_up_btn; }
ocg_rectf ocg_files_file_more_btn(void) { return g_file_more_btn; }
const ocg_gui_chan_count *ocg_files_fchan(void) { return g_fchan; }
const ocg_rectf *ocg_files_fchan_rows(void) { return g_fchan_rows; }
int ocg_files_n_fchan_rows(void) { return g_n_fchan_rows; }
const ocg_filerows *ocg_files_filerows(void) { return g_filerows; }
int ocg_files_n_filerows(void) { return g_n_filerows; }
uint64_t ocg_files_hover_filerow(void) { return g_hover_filerow; }
void     ocg_files_hover_filerow_set(uint64_t id) { g_hover_filerow = id; }
