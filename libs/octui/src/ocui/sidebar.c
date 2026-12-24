/*
 * OpenChime TUI — the sidebar's rows (sidebar.h).
 */

#include "ocui/sidebar.h"

#include <stdio.h>
#include <string.h>

enum { ROWS_MAX = 256 };

/* The unread of each section's conversations, with every section unfolded. */
static void unread_by_section(const oca_model *m, const oca_sidebar_opts *o, int sum[256]) {
    static oca_sidebar_opts open;
    static oca_sidebar_row rows[ROWS_MAX];
    open = *o;
    memset(open.collapsed, 0, sizeof open.collapsed);
    for (int i = 0; i < open.n_custom; i++) open.custom[i].collapsed = 0;
    open.folder_collapsed = 0;
    memset(sum, 0, 256 * sizeof *sum);
    size_t n = oca_model_sidebar(m, &open, rows, ROWS_MAX);
    for (size_t i = 0; i < n; i++)
        if (!rows[i].is_header) sum[rows[i].section] += rows[i].unread;
}

int ocui_sidebar_build(const oca_model *m, const oca_sidebar_opts *o, ocui_sb_row *out, int cap) {
    static oca_sidebar_row core[ROWS_MAX];
    int sum[256], k = 0;
    if (!m || !o || !out) return 0;
    unread_by_section(m, o, sum);
    size_t n = oca_model_sidebar(m, o, core, ROWS_MAX);
    for (size_t i = 0; i < n && k < cap; i++) {
        ocui_sb_row r;
        memset(&r, 0, sizeof r);
        r.group = core[i].section;
        if (core[i].is_header) {
            r.header = 1;
            r.unread = sum[r.group];
            snprintf(r.name, sizeof r.name, "%.*s", (int)sizeof r.name - 1, core[i].label);
            out[k++] = r;
            continue;
        }
        for (size_t j = 0; j < m->n_channels; j++)
            if (m->channels[j].channel_id == core[i].channel_id) {
                r.idx = j;
                out[k++] = r;
                break;
            }
    }
    return k;
}

void ocui_sidebar_header(const ocui_sb_row *r, const oca_sidebar_opts *o, int selected, char *out, size_t cap) {
    static const char *const SORT[3] = { "az", "recent", "unread" };
    static const char *const FILTER[3] = { "", " \xc2\xb7 unread", " \xc2\xb7 active" };
    const char *tri = oca_sb_collapsed_of(o, r->group) ? "\xe2\x96\xb8" : "\xe2\x96\xbe";   /* ▸ / ▾ */
    /* The workspace set the order of its pins and its folders: nothing to sort. */
    int theirs = r->group == OCA_SB_PINNED || oca_sb_folder_index(r->group) >= 0;
    if (selected && !theirs)
        snprintf(out, cap, "%s %s  [%s%s]", tri, r->name, SORT[oca_sb_sort_of(o, r->group) % 3], FILTER[oca_sb_filter_of(o, r->group) % 3]);
    else if (r->unread) snprintf(out, cap, "%s %s (%d)", tri, r->name, r->unread);
    else snprintf(out, cap, "%s %s", tri, r->name);
}
