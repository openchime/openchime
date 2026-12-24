/* HTML as plain Markdown text: what a mail with no plain part says. */
#ifndef OCT_HTML_H
#define OCT_HTML_H

#include <stddef.h>

/* `html` (UTF-8, `n` bytes) read as text, heap; NULL out of memory. Paragraphs and
 * line breaks stay, a list's items start "- ", bold and italic are marked, a link
 * keeps its address, quotes are lines starting "> ", and everything that is not
 * content -- the head, styles, scripts, comments -- is gone. Never fails on
 * markup that is wrong. */
char *oct_html_text(const char *html, size_t n);

#endif /* OCT_HTML_H */
