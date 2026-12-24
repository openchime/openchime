/* The directory's filters and sorts (directory.h). */

#include "oca/directory.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* Does `hay` contain `needle`, ignoring ASCII case? An empty needle always. */
static int has(const char *hay, const char *needle) {
    if (!needle || !needle[0]) return 1;
    if (!hay) return 0;
    size_t n = strlen(needle);
    for (const char *p = hay; *p; p++) if (!strncasecmp(p, needle, n)) return 1;
    return 0;
}

static const oca_model *g_m;   /* the model a sort compares in (qsort has no context) */
static int g_sort;

static int cmp_people(const void *a, const void *b) {
    const oca_member *x = &g_m->users[*(const size_t *)a], *y = &g_m->users[*(const size_t *)b];
    if (g_sort == OCA_DIR_BY_ACTIVE && x->last_seen != y->last_seen) return x->last_seen > y->last_seen ? -1 : 1;
    int c = strcasecmp(x->name, y->name);
    return c ? c : (x->user_id < y->user_id ? -1 : x->user_id > y->user_id);
}

size_t oca_dir_filter_people(const oca_model *m, const oca_dir_people *f, size_t *out, size_t cap) {
    size_t n = 0;
    for (size_t i = 0; m && f && i < m->n_users && n < cap; i++) {
        const oca_member *u = &m->users[i];
        if (u->agent) continue;
        if (f->role >= 0 && u->role != (uint8_t)f->role) continue;
        if (f->state == OCA_DIR_ACTIVE && u->disabled) continue;
        if (f->state == OCA_DIR_DEACTIVATED && !u->disabled) continue;
        if (!has(u->title, f->title)) continue;
        if (f->tz && f->tz[0] && strcasecmp(u->timezone, f->tz)) continue;
        if (!has(u->name, f->q) && !has(u->full_name, f->q) && !has(u->title, f->q) && !has(u->status_text, f->q)) continue;
        out[n++] = i;
    }
    g_m = m; g_sort = f ? f->sort : 0;
    if (n > 1) qsort(out, n, sizeof *out, cmp_people);
    return n;
}

static int cmp_channels(const void *a, const void *b) {
    const oca_channel *x = oca_model_channel((oca_model *)g_m, *(const uint64_t *)a);
    const oca_channel *y = oca_model_channel((oca_model *)g_m, *(const uint64_t *)b);
    if (g_sort == OCA_DIR_BY_MEMBERS && x->member_count != y->member_count) return x->member_count > y->member_count ? -1 : 1;
    if (g_sort == OCA_DIR_BY_ACTIVE && x->last_message_at != y->last_message_at)
        return x->last_message_at > y->last_message_at ? -1 : 1;
    int c = strcasecmp(x->name ? x->name : "", y->name ? y->name : "");
    return c ? c : (x->channel_id < y->channel_id ? -1 : x->channel_id > y->channel_id);
}

size_t oca_dir_filter_channels(const oca_model *m, const oca_dir_channels *f, uint64_t *out, size_t cap) {
    size_t n = 0;
    for (size_t i = 0; m && f && i < m->n_channels && n < cap; i++) {
        const oca_channel *c = &m->channels[i];
        if (c->kind != OCW_CHANNEL_KIND || c->call_id || c->forgotten || !c->name) continue;
        if (f->vis == OCA_DIR_PUBLIC && !c->is_public) continue;
        if (f->vis == OCA_DIR_PRIVATE && (c->is_public || !c->joined)) continue;
        if (f->member == OCA_DIR_MEMBER && !c->joined) continue;
        if (f->member == OCA_DIR_NOT_MEMBER && c->joined) continue;
        if (f->archived == OCA_DIR_LIVE && c->archived) continue;
        if (f->archived == OCA_DIR_ARCHIVED && !c->archived) continue;
        if (!has(c->name, f->q)) continue;
        out[n++] = c->channel_id;
    }
    g_m = m; g_sort = f ? f->sort : 0;
    if (n > 1) qsort(out, n, sizeof *out, cmp_channels);
    return n;
}

static int cmp_groups(const void *a, const void *b) {
    const oca_group_view *x = g_m->groups[*(const size_t *)a], *y = g_m->groups[*(const size_t *)b];
    if (g_sort == OCA_DIR_BY_MEMBERS && x->n_members != y->n_members) return x->n_members > y->n_members ? -1 : 1;
    int c = strcasecmp(x->name, y->name);
    return c ? c : (x->id < y->id ? -1 : x->id > y->id);
}

size_t oca_dir_filter_groups(const oca_model *m, const char *q, int sort, size_t *out, size_t cap) {
    size_t n = 0;
    for (size_t i = 0; m && i < m->n_groups && n < cap; i++) {
        const oca_group_view *g = m->groups[i];
        if (!g) continue;
        if (!has(g->name, q) && !has(g->handle, q)) continue;
        out[n++] = i;
    }
    g_m = m; g_sort = sort;
    if (n > 1) qsort(out, n, sizeof *out, cmp_groups);
    return n;
}
