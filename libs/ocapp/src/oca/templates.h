/*
 * Channel templates (docs/details/CLIENT.md): what a new channel can start
 * with -- its topic, its description, a message pinned in it, bookmarks, and
 * who may post -- as data. A client that offers them fills its form from one
 * and, once the channel is made, sets the rest with the requests it has.
 */
#ifndef OCA_TEMPLATES_H
#define OCA_TEMPLATES_H

#include <stddef.h>

#define OCA_TEMPLATE_BOOKMARKS_MAX 4

typedef struct { const char *title, *address; } oca_template_bookmark;

typedef struct {
    const char *name;          /* as the form offers it */
    const char *topic;         /* OCW_MAX_TOPIC at most */
    const char *description;   /* OCW_MAX_DESCRIPTION at most */
    const char *pinned;        /* the message posted and pinned, Markdown */
    oca_template_bookmark bookmarks[OCA_TEMPLATE_BOOKMARKS_MAX];
    int         n_bookmarks;
    int         managers_post; /* only managers and admins may post */
} oca_channel_template;

/* The `i`th, from 0; NULL past the last. Blank is none of them. */
const oca_channel_template *oca_channel_template_at(size_t i);

#endif /* OCA_TEMPLATES_H */
