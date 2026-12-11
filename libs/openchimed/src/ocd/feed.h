/* A channel's RSS 2.0 and Atom 1.0 feeds (REQ-403): what a fetched feed says,
 * and which of its items are new since the last one posted.
 *
 * The reader is a small XML scanner of its own, not an XML library: it reads
 * elements, attributes, text and CDATA, and never expands an entity beyond the
 * five XML defines and numeric references, so a DOCTYPE's entities cannot grow
 * a document or reach a file. Only unprefixed elements are read (an Atom
 * document's own namespace is its default); `<atom:link>`, `<content:encoded>`
 * and the like are passed over. Every output is bounded, and a document deeper
 * than OCD_FEED_MAX_DEPTH or not RSS 2.0 or Atom is refused. */
#ifndef OCD_FEED_H
#define OCD_FEED_H

#include <stddef.h>
#include <stdint.h>

#include "ocw/protocol.h"   /* OCW_FEED_URL_MAX, OCW_FEED_TITLE_MAX */

#define OCD_FEED_MAX_ITEMS   64     /* items read from one document; the rest are passed over */
#define OCD_FEED_MAX_DEPTH   32
#define OCD_FEED_ID_MAX      512
#define OCD_FEED_SUMMARY_MAX 300    /* characters of an item's summary, as plain text */
#define OCD_FEED_POST_MAX    5      /* items posted from one poll; the rest are counted */

typedef struct {
    char id[OCD_FEED_ID_MAX];                 /* guid or id, else the link, else the title */
    char title[OCW_FEED_TITLE_MAX + 1];
    char link[OCW_FEED_URL_MAX + 1];
    char summary[OCD_FEED_SUMMARY_MAX * 4 + 4]; /* plain text, at most OCD_FEED_SUMMARY_MAX characters */
} ocd_feed_item;

typedef struct {
    int  atom;                                /* 1 Atom, 0 RSS */
    char title[OCW_FEED_TITLE_MAX + 1];
    int  n;                                   /* items, in document order */
    ocd_feed_item items[OCD_FEED_MAX_ITEMS];
} ocd_feed;

/* Read `len` bytes of a feed into `out` (large: allocate it). 0, or -1 when it
 * is not an RSS 2.0 or Atom document this reads. */
int ocd_feed_parse(const char *xml, size_t len, ocd_feed *out);

/* Which items to post, the newest first in the document as feeds put them:
 * those before the item whose id is `last_id`. With no `last_id` (the first
 * poll) only the newest. With a `last_id` the feed no longer has, all of them.
 * At most OCD_FEED_POST_MAX are posted: the `*n` newest, starting at index 0,
 * and `*more` counts the new ones left out. */
void ocd_feed_new_items(const ocd_feed *f, const char *last_id, int *n, int *more);

/* `in` (`len` bytes of HTML or text, entities already decoded once) as plain
 * text into `out`: tags dropped, entities decoded, white space collapsed, cut
 * to `max_chars` characters on a UTF-8 boundary with "…" when cut. */
void ocd_feed_plain(const char *in, size_t len, char *out, size_t cap, size_t max_chars);

/* An item as one message: its title, its link on a line of its own, then its
 * summary, if any. Into `out`; its length. */
size_t ocd_feed_item_body(const ocd_feed_item *it, char *out, size_t cap);

#endif /* OCD_FEED_H */
