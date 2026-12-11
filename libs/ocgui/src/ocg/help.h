/* The help articles (CLIENT.md, "Help"): written for the app and shipped with
 * it, from libs/ocgui/data/help/ by tools/build/help_table.sh, in their files'
 * order. An article's title is its file's `# ` line; its text is the rest, in
 * the message format (MARKDOWN.md), drawn by the message renderer. */
#ifndef OCG_HELP_H
#define OCG_HELP_H

#include <stddef.h>

typedef struct { const char *title, *body; } ocg_help_article;

/* The Help menu's and the palette's commands: the list (the palette in its help
 * mode), the tour again, and article i (OCG_HELP_CMD_ART0 + i). */
enum { OCG_HELP_CMD_LIST = 2760, OCG_HELP_CMD_TOUR = 2761, OCG_HELP_CMD_ART0 = 2770, OCG_HELP_CMD_ART_LAST = 2829 };

extern const ocg_help_article ocg_help_articles[];
extern const size_t ocg_help_n;

#endif /* OCG_HELP_H */
