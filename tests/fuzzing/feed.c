/* Harness: the RSS and Atom reader a channel's feeds are read with
 * (libs/openchimed/src/ocd/feed.c). Any input is read or refused; what is read
 * is bounded and terminated; the new items asked for are within the items. */

#include "fuzz.h"
#include "ocd/feed.h"

#include <string.h>

#define H "feed"

int oc_fuzz_feed(const uint8_t *data, size_t len) {
    static ocd_feed f;
    if (ocd_feed_parse((const char *)data, len, &f) != 0) return 0;
    if (f.n < 0 || f.n > OCD_FEED_MAX_ITEMS) OC_FUZZ_BROKEN(H, "an item count outside its range");
    if (!memchr(f.title, '\0', sizeof f.title)) OC_FUZZ_BROKEN(H, "a feed title not terminated");
    for (int i = 0; i < f.n; i++) {
        const ocd_feed_item *it = &f.items[i];
        if (!memchr(it->id, '\0', sizeof it->id) || !memchr(it->title, '\0', sizeof it->title) ||
            !memchr(it->link, '\0', sizeof it->link) || !memchr(it->summary, '\0', sizeof it->summary))
            OC_FUZZ_BROKEN(H, "an item's field not terminated");
        if (!it->id[0]) OC_FUZZ_BROKEN(H, "an item with no id");
        static char body[8192];
        size_t bl = ocd_feed_item_body(it, body, sizeof body);
        if (bl >= sizeof body || strlen(body) != bl) OC_FUZZ_BROKEN(H, "an item's message longer than said");
    }
    int n = -1, more = -1;
    ocd_feed_new_items(&f, f.n ? f.items[f.n - 1].id : NULL, &n, &more);
    if (n < 0 || more < 0 || n > OCD_FEED_POST_MAX || n + more > f.n) OC_FUZZ_BROKEN(H, "new items outside the feed");
    return 0;
}

/* The libFuzzer entry point: this harness, over one input. */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) { return oc_fuzz_feed(data, size); }
