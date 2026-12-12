/*
 * OpenChime TUI — the sidebar's rows, from the core's (oca_model_sidebar): which
 * sections there are, their names, order and folding are the core's, so this
 * client and the graphical one cannot disagree about what belongs where
 * (ARCH-74). Starred, the person's own sections, the workspace's pins and its
 * folders among them. Drawn by main.c.
 */

#ifndef OCUI_SIDEBAR_H
#define OCUI_SIDEBAR_H

#include <stddef.h>
#include <stdint.h>

#include "oca/model.h"

/* One visible row: a section's header, or a channel (`idx` into m->channels). */
typedef struct {
    uint8_t header;
    uint8_t group;                      /* the section, as the core numbers it */
    size_t  idx;
    int     unread;                     /* a header's: its conversations' unread, folded or not */
    char    name[OCA_SB_NAME_MAX + 1];  /* a header's */
} ocui_sb_row;

/* The rows, in order; how many, at most `cap`. */
int ocui_sidebar_build(const oca_model *m, const oca_sidebar_opts *o, ocui_sb_row *out, int cap);

/* A header's text: its fold mark and name, its sort and filter while it is
 * selected, else its unread count when it has one. */
void ocui_sidebar_header(const ocui_sb_row *r, const oca_sidebar_opts *o, int selected, char *out, size_t cap);

#endif /* OCUI_SIDEBAR_H */
