/* A channel's feeds (REQ-403): the RSS and Atom reader, which items are new,
 * and how an item reads as a message (libs/openchimed/src/ocd/feed.c). */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "check.h"
#include "ocd/feed.h"
#include "ocd/feed_worker.h"

static ocd_feed *parse(const char *xml) {
    ocd_feed *f = calloc(1, sizeof *f);
    if (f && ocd_feed_parse(xml, strlen(xml), f) != 0) { free(f); return NULL; }
    return f;
}

/* RSS 2.0: the channel's title; each item's title, link, guid and description,
 * in document order; HTML in a description as plain text; CDATA kept as it
 * is; prefixed elements (atom:link, content:encoded) passed over. */
static void test_rss(void) {
    const char *xml =
        "\xEF\xBB\xBF<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!-- a comment -->\n"
        "<rss version=\"2.0\" xmlns:atom=\"http://www.w3.org/2005/Atom\" xmlns:content=\"http://purl.org/rss/1.0/modules/content/\">\n"
        " <channel>\n"
        "  <title>Example &amp; Co news</title>\n"
        "  <atom:link href=\"https://news.example.test/rss\" rel=\"self\"/>\n"
        "  <link>https://news.example.test/</link>\n"
        "  <item>\n"
        "   <title>Second &lt;post&gt;</title>\n"
        "   <link>https://news.example.test/2</link>\n"
        "   <guid isPermaLink=\"false\">post-2</guid>\n"
        "   <description><![CDATA[<p>The <b>second</b> one &amp; more.</p>]]></description>\n"
        "   <content:encoded>not this</content:encoded>\n"
        "  </item>\n"
        "  <item>\n"
        "   <title>First</title>\n"
        "   <link>  https://news.example.test/1  </link>\n"
        "   <description>&lt;p&gt;Escaped &amp;amp; HTML&lt;/p&gt;</description>\n"
        "  </item>\n"
        " </channel>\n"
        "</rss>\n";
    ocd_feed *f = parse(xml);
    CHECK(f != NULL);
    if (!f) return;
    CHECK(!f->atom && !strcmp(f->title, "Example & Co news"));
    CHECK(f->n == 2);
    CHECK(!strcmp(f->items[0].title, "Second <post>") && !strcmp(f->items[0].link, "https://news.example.test/2") &&
          !strcmp(f->items[0].id, "post-2") && !strcmp(f->items[0].summary, "The second one & more."));
    /* No guid: known by its link, trimmed; escaped HTML is text. */
    CHECK(!strcmp(f->items[1].id, "https://news.example.test/1") && !strcmp(f->items[1].link, "https://news.example.test/1") &&
          !strcmp(f->items[1].summary, "Escaped & HTML"));
    free(f);
}

/* Atom 1.0: the feed's title; each entry's title, id, alternate link (not its
 * self or enclosure link) and summary, or its content without one. */
static void test_atom(void) {
    const char *xml =
        "<feed xmlns=\"http://www.w3.org/2005/Atom\">\n"
        " <title type=\"text\">Team blog</title>\n"
        " <link href=\"https://blog.example.test/\"/>\n"
        " <entry>\n"
        "  <title>Launch day</title>\n"
        "  <id>tag:blog.example.test,2026:3</id>\n"
        "  <link rel=\"self\" href=\"https://blog.example.test/3.atom\"/>\n"
        "  <link rel=\"alternate\" href=\"https://blog.example.test/3?a=1&amp;b=2\"/>\n"
        "  <summary>We shipped &#x2014; finally &#8230;</summary>\n"
        " </entry>\n"
        " <entry>\n"
        "  <title>Older</title>\n"
        "  <id>tag:blog.example.test,2026:2</id>\n"
        "  <link href=\"https://blog.example.test/2\"/>\n"
        "  <content type=\"xhtml\"><div xmlns=\"http://www.w3.org/1999/xhtml\"><p>In <em>full</em>.</p></div></content>\n"
        " </entry>\n"
        "</feed>";
    ocd_feed *f = parse(xml);
    CHECK(f != NULL);
    if (!f) return;
    CHECK(f->atom && !strcmp(f->title, "Team blog") && f->n == 2);
    CHECK(!strcmp(f->items[0].id, "tag:blog.example.test,2026:3") &&
          !strcmp(f->items[0].link, "https://blog.example.test/3?a=1&b=2") &&
          !strcmp(f->items[0].summary, "We shipped \xE2\x80\x94 finally \xE2\x80\xA6"));
    CHECK(!strcmp(f->items[1].link, "https://blog.example.test/2") && !strcmp(f->items[1].summary, "In full."));
    free(f);
}

/* What is not a feed, or is a bad one: refused, or read as far as it goes,
 * never more. A DOCTYPE's entities are never expanded. */
static void test_malformed(void) {
    CHECK(parse("") == NULL);
    CHECK(parse("<html><body>not a feed</body></html>") == NULL);
    CHECK(parse("just text") == NULL);
    {   /* Tags with no name, of every kind. */
        ocd_feed *f = parse("<rss></><channel></ ><title>T</title><item><//><guid>g</guid></item></channel></rss>");
        CHECK(f != NULL);
        free(f);
    }
    {   /* Deeper than the reader goes. */
        char deep[4096] = "<rss>";
        for (int i = 0; i < 40; i++) strcat(deep, "<a>");
        CHECK(parse(deep) == NULL);
    }
    {   /* Cut short: what was read stands. */
        ocd_feed *f = parse("<rss><channel><title>Cut</title><item><title>A</title><guid>a</guid></item><item><title>B");
        CHECK(f && f->n == 1 && !strcmp(f->items[0].id, "a") && !strcmp(f->title, "Cut"));
        free(f);
    }
    {   /* An entity a DOCTYPE defines stays as written. */
        ocd_feed *f = parse("<!DOCTYPE rss [<!ENTITY big \"aaaaaaaaaa\"> <!ENTITY x SYSTEM \"file:///etc/passwd\">]>"
                            "<rss><channel><title>&big;&x;</title><item><title>t &x;</title><guid>g</guid></item></channel></rss>");
        CHECK(f && !strcmp(f->title, "&big;&x;") && f->n == 1 && !strcmp(f->items[0].title, "t &x;"));
        free(f);
    }
    {   /* An item with nothing to know it by is passed over; bad UTF-8 is a question mark;
         * a numeric reference to no character is dropped. */
        ocd_feed *f = parse("<rss><channel><item><description>no id</description></item>"
                            "<item><title>bad \xFF byte &#0;&#xD800;</title></item></channel></rss>");
        CHECK(f && f->n == 1 && !strcmp(f->items[0].title, "bad ? byte"));
        free(f);
    }
    {   /* More items than are read: the first OCD_FEED_MAX_ITEMS. */
        size_t cap = 200 * 64;
        char *xml = malloc(cap);
        if (xml) {
            size_t o = (size_t)snprintf(xml, cap, "<rss><channel>");
            for (int i = 0; i < OCD_FEED_MAX_ITEMS + 10; i++)
                o += (size_t)snprintf(xml + o, cap - o, "<item><guid>%d</guid></item>", i);
            snprintf(xml + o, cap - o, "</channel></rss>");
            ocd_feed *f = parse(xml);
            CHECK(f && f->n == OCD_FEED_MAX_ITEMS && !strcmp(f->items[OCD_FEED_MAX_ITEMS - 1].id, "63"));
            free(f);
            free(xml);
        }
    }
}

/* Which items are new: the first poll, the newest only; then those before
 * the last one posted, at most five, the rest counted; one the feed no
 * longer has, all of them; none new, none. */
static void test_new_items(void) {
    ocd_feed *f = calloc(1, sizeof *f);
    if (!f) return;
    f->n = 9;
    for (int i = 0; i < 9; i++) snprintf(f->items[i].id, sizeof f->items[i].id, "id-%d", 9 - i);   /* newest first */
    int n = -1, more = -1;
    ocd_feed_new_items(f, NULL, &n, &more);
    CHECK(n == 1 && more == 0);
    ocd_feed_new_items(f, "", &n, &more);
    CHECK(n == 1 && more == 0);
    ocd_feed_new_items(f, "id-9", &n, &more);
    CHECK(n == 0 && more == 0);
    ocd_feed_new_items(f, "id-7", &n, &more);
    CHECK(n == 2 && more == 0);
    ocd_feed_new_items(f, "id-1", &n, &more);
    CHECK(n == 5 && more == 3);
    ocd_feed_new_items(f, "gone", &n, &more);
    CHECK(n == 5 && more == 4);
    f->n = 0;
    ocd_feed_new_items(f, NULL, &n, &more);
    CHECK(n == 0 && more == 0);
    free(f);
}

/* Plain text: tags are word breaks, white space one space, cut to its
 * characters on a boundary with an ellipsis; and an item as a message. */
static void test_plain_and_body(void) {
    char out[64];
    ocd_feed_plain("<p>a</p><p>b</p>\n\n  c", 22, out, sizeof out, 100);
    CHECK(!strcmp(out, "a b c"));
    ocd_feed_plain("caf\xC3\xA9 au lait", 14, out, sizeof out, 4);
    CHECK(!strcmp(out, "caf\xC3\xA9\xE2\x80\xA6"));
    ocd_feed_plain("abcdefghij", 10, out, 6, 100);           /* the buffer, not the count, is the limit */
    CHECK(strlen(out) <= 5 && strstr(out, "\xE2\x80\xA6") != NULL);
    ocd_feed_item it;
    memset(&it, 0, sizeof it);
    snprintf(it.title, sizeof it.title, "Launch day");
    snprintf(it.link, sizeof it.link, "https://blog.example.test/3");
    snprintf(it.summary, sizeof it.summary, "We shipped.");
    char body[512];
    size_t bl = ocd_feed_item_body(&it, body, sizeof body);
    CHECK(bl == strlen(body) && !strcmp(body, "Launch day\nhttps://blog.example.test/3\n\nWe shipped."));
    it.summary[0] = '\0'; it.link[0] = '\0'; it.title[0] = '\0';
    ocd_feed_item_body(&it, body, sizeof body);
    CHECK(!strcmp(body, "(untitled)"));
}

/* A feed as the worker last saw it. */
static ocd_feed_due due(const char *last_item, const char *etag, const char *lm) {
    ocd_feed_due d;
    memset(&d, 0, sizeof d);
    d.feed_id = 4;
    snprintf(d.url, sizeof d.url, "https://news.example.test/rss.xml");
    snprintf(d.last_item, sizeof d.last_item, "%s", last_item);
    snprintf(d.etag, sizeof d.etag, "%s", etag);
    snprintf(d.last_modified, sizeof d.last_modified, "%s", lm);
    return d;
}

/* An answer of `status` with `body` (copied). */
static ocd_public_resp answer(int status, const char *body, int truncated) {
    ocd_public_resp r;
    memset(&r, 0, sizeof r);
    r.status = status;
    r.truncated = truncated;
    snprintf(r.etag, sizeof r.etag, "\"v2\"");
    snprintf(r.last_modified, sizeof r.last_modified, "Thu, 10 Dec 2026 09:00:00 GMT");
    if (body) { r.body = strdup(body); r.len = strlen(body); }
    return r;
}

/* An RSS document of `n` items, id-n the newest, first. */
static char *rss_of(int n) {
    size_t cap = 256 + (size_t)n * 160;
    char *x = malloc(cap);
    if (!x) return NULL;
    size_t o = (size_t)snprintf(x, cap, "<rss version=\"2.0\"><channel><title>Example news</title>");
    for (int i = n; i >= 1; i--)
        o += (size_t)snprintf(x + o, cap - o, "<item><title>Post %d</title><link>https://news.example.test/%d</link>"
                                              "<guid>id-%d</guid><description>Body %d</description></item>", i, i, i, i);
    snprintf(x + o, cap - o, "</channel></rss>");
    return x;
}

/* Asking again: the validators the last answer gave, each when there is one;
 * one with a line break in it is never sent, so it cannot add a header. */
static void test_request_headers(void) {
    char out[512];
    ocd_feed_due d = due("", "\"v1\"", "Wed, 09 Dec 2026 09:00:00 GMT");
    ocd_feed_request_headers(&d, out, sizeof out);
    CHECK(!strcmp(out, "If-None-Match: \"v1\"\r\nIf-Modified-Since: Wed, 09 Dec 2026 09:00:00 GMT\r\n"));
    d = due("", "", "");
    ocd_feed_request_headers(&d, out, sizeof out);
    CHECK(out[0] == '\0');
    d = due("", "\"v1\"\r\nX-Evil: 1", "Wed, 09 Dec 2026 09:00:00 GMT");
    ocd_feed_request_headers(&d, out, sizeof out);
    CHECK(!strcmp(out, "If-Modified-Since: Wed, 09 Dec 2026 09:00:00 GMT\r\n"));
}

/* What a fetch comes to: the first poll posts only the newest item; later,
 * only the items since the last one, oldest first, at most five and the rest
 * counted; a 304 is unchanged; no answer, an error status, a body over the cap
 * or one that is no feed has failed. */
static void test_store_job(void) {
    char *x3 = rss_of(3), *x9 = rss_of(9);
    CHECK(x3 && x9);
    if (!x3 || !x9) { free(x3); free(x9); return; }
    ocd_feed_due d = due("", "", "");
    ocd_public_resp r = answer(200, x3, 0);
    ocd_job *j = ocd_feed_store_job(&d, 1, &r);
    CHECK(j && j->type == OCD_JOB_FEED_STORE && j->feed_id == 4 && j->feed_outcome == OCD_FEED_OK);
    CHECK(j && !strcmp(j->feed_title, "Example news") && !strcmp(j->feed_last_item, "id-3") &&
          !strcmp(j->feed_etag, "\"v2\"") && !strcmp(j->feed_lm, "Thu, 10 Dec 2026 09:00:00 GMT"));
    CHECK(j && j->feed_n_posts == 1 && j->feed_more == 0 &&
          !strcmp(j->feed_posts[0], "Post 3\nhttps://news.example.test/3\n\nBody 3"));
    ocd_job_free(j);
    ocd_public_resp_free(&r);

    d = due("id-1", "", "");
    r = answer(200, x3, 0);
    j = ocd_feed_store_job(&d, 1, &r);
    CHECK(j && j->feed_n_posts == 2 && j->feed_more == 0 &&
          !strncmp(j->feed_posts[0], "Post 2\n", 7) && !strncmp(j->feed_posts[1], "Post 3\n", 7));
    ocd_job_free(j);
    ocd_public_resp_free(&r);

    d = due("id-1", "", "");
    r = answer(200, x9, 0);
    j = ocd_feed_store_job(&d, 1, &r);
    CHECK(j && j->feed_n_posts == 5 && j->feed_more == 3 &&
          !strncmp(j->feed_posts[0], "Post 5\n", 7) && !strncmp(j->feed_posts[4], "Post 9\n", 7));
    ocd_job_free(j);
    ocd_public_resp_free(&r);

    d = due("id-9", "\"v2\"", "");
    r = answer(200, x9, 0);
    j = ocd_feed_store_job(&d, 1, &r);
    CHECK(j && j->feed_outcome == OCD_FEED_OK && j->feed_n_posts == 0 && j->feed_more == 0);
    ocd_job_free(j);
    ocd_public_resp_free(&r);

    r = answer(304, NULL, 0);
    j = ocd_feed_store_job(&d, 1, &r);
    CHECK(j && j->feed_outcome == OCD_FEED_UNCHANGED && j->feed_n_posts == 0);
    ocd_job_free(j);

    j = ocd_feed_store_job(&d, 0, NULL);
    CHECK(j && j->feed_outcome == OCD_FEED_FAILED);
    ocd_job_free(j);
    r = answer(500, x3, 0);
    j = ocd_feed_store_job(&d, 1, &r);
    CHECK(j && j->feed_outcome == OCD_FEED_FAILED);
    ocd_job_free(j);
    ocd_public_resp_free(&r);
    r = answer(200, x3, 1);
    j = ocd_feed_store_job(&d, 1, &r);
    CHECK(j && j->feed_outcome == OCD_FEED_FAILED);
    ocd_job_free(j);
    ocd_public_resp_free(&r);
    r = answer(200, "<html><body>a page</body></html>", 0);
    j = ocd_feed_store_job(&d, 1, &r);
    CHECK(j && j->feed_outcome == OCD_FEED_FAILED && j->feed_n_posts == 0);
    ocd_job_free(j);
    ocd_public_resp_free(&r);
    free(x3);
    free(x9);
}

/* A feed on a private address is never fetched: the gate refuses loopback,
 * a private network and link-local before any connection is made. */
static void test_private_address_refused(void) {
    const char *urls[] = { "http://127.0.0.1:9/feed.xml", "http://10.1.2.3/feed.xml",
                           "http://169.254.169.254/latest/meta-data", "http://[::1]:9/feed.xml" };
    for (size_t i = 0; i < sizeof urls / sizeof urls[0]; i++) {
        ocd_public_resp r;
        memset(&r, 0, sizeof r);
        CHECK(ocd_public_get(NULL, urls[i], "application/rss+xml", NULL, OCD_FEED_MAX_BYTES, OCD_FEED_TIMEOUT_MS, &r) == -1);
        ocd_public_resp_free(&r);
    }
}

int run_feed_tests(void) {
    printf("feed: RSS 2.0\n");
    test_rss();
    printf("feed: Atom 1.0\n");
    test_atom();
    printf("feed: malformed documents\n");
    test_malformed();
    printf("feed: new items\n");
    test_new_items();
    printf("feed: plain text and the message\n");
    test_plain_and_body();
    printf("feed: the conditional request\n");
    test_request_headers();
    printf("feed: what a fetch comes to\n");
    test_store_job();
    printf("feed: a private address refused\n");
    test_private_address_refused();
    return failures;
}
