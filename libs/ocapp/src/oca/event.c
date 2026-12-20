#include "oca/event.h"

#include <stdlib.h>

oca_ev *oca_ev_new(int type) {
    oca_ev *e = calloc(1, sizeof *e);
    if (e) e->type = type;
    return e;
}
void oca_ev_free(oca_ev *e) {
    if (!e) return;
    free(e->mail_allow);
    for (uint16_t i = 0; e->bms && i < e->n_bms; i++) free(e->bms[i].address);
    free(e->bms);
    for (uint16_t i = 0; e->feeds && i < e->n_feeds; i++) free(e->feeds[i].url);
    free(e->feeds);
    free(e->app);
    free(e->app_cmds);
    free(e->blocks);
    free(e->app_errors);
    free(e->dels);
    free(e->links);
    free(e->grants);
    free(e->body);
    free(e->topic);
    free(e->draft_name);
    free(e->preview);
    free(e->call);
    free(e->call_hist);
    oca_call_page_view_free(e->call_page);
    free(e->group);
    free(e->poll);
    oca_todo_view_free(e->todo);
    free(e->ids);
    free(e->folders);
    free(e->suggest);
    free(e->starred);
    free(e->der);
    free(e->srvalert);
    free(e->usage);
    free(e->pfs);
    oca_versions_free(e->versions);
    free(e->rems);
    free(e->dfiles);
    free(e->lks);
    free(e);
}

void oca_versions_free(oca_versions *v) {
    if (!v) return;
    for (uint16_t i = 0; i < v->n; i++) free(v->body[i]);
    free(v);
}

void oca_call_page_view_free(oca_call_page_view *p) {
    if (!p) return;
    for (uint32_t i = 0; p->lines && i < p->n_lines; i++) free(p->lines[i].text);
    free(p->lines);
    free(p);
}

void oca_todo_view_free(oca_todo_view *t) {
    if (!t) return;
    for (uint16_t i = 0; i < t->cap && t->tasks; i++) { free(t->tasks[i].name); free(t->tasks[i].desc); }
    free(t->tasks);
    free(t->title);
    free(t);
}

oca_cmd *oca_cmd_new(int type) {
    oca_cmd *c = calloc(1, sizeof *c);
    if (c) c->type = type;
    return c;
}
void oca_cmd_free(oca_cmd *c) {
    if (!c) return;
    free(c->body);
    free(c->body2);
    free(c->body3);
    free(c->blob);
    free(c->blob2);
    for (int i = 0; i < c->n_paths; i++) { free(c->paths[i]); free(c->mem[i]); }
    for (int i = 0; i < (int)OCW_MAX_ATTACH; i++) free(c->alts[i]);
    free(c);
}
