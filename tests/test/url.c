/* libs/octext/src/oct/url.c — the address rules of MARKDOWN.md §4, linked by the client
 * (autolink rendering) and the daemon (the unfurl fetcher, ARCH-105). Its own
 * suite for the same reason mention.c has one: both sides link this single
 * implementation, so its edge cases are where the two products would otherwise
 * disagree about what an address is. */

#include <stdio.h>
#include <string.h>

#include "check.h"
#include "oct/url.h"
#include "oca/permalink.h"   /* both forms of an openchime:// link */

/* oct_url_len over a C string at offset `at`, expecting `want` bytes. */
static int len_at(const char *s, size_t at) {
    return (int)oct_url_len(s, strlen(s), at);
}

static void test_extent(void) {

    /* The plain cases. */
    CHECK(len_at("https://example.com", 0) == 19);
    CHECK(len_at("http://example.com", 0) == 18);
    CHECK(len_at("HTTPS://EXAMPLE.COM", 0) == 19);      /* scheme is case-blind */

    /* Trailing punctuation belongs to the sentence, not the address. */
    CHECK(len_at("https://example.com.", 0) == 19);
    CHECK(len_at("https://example.com,", 0) == 19);
    CHECK(len_at("https://example.com!?", 0) == 19);

    /* Bracket balance: a paren the address opened stays; one that closes the
     * sentence's does not. */
    CHECK(len_at("https://en.wikipedia.org/wiki/Foo_(bar)", 0) == 39);
    {
        const char *s = "(see https://example.com/a)";
        CHECK(len_at(s, 5) == 21);                      /* drops the ')' */
    }

    /* `*`/`~` trim so an emphasised URL links the address; `_` deliberately
     * does not, because underscores are ordinary inside real addresses. */
    CHECK(len_at("*https://example.com*", 1) == 19);
    CHECK(len_at("_https://example.com_", 1) == 20);    /* keeps the '_' */

    /* A scheme with no address is text. */
    CHECK(len_at("https://", 0) == 0);
    CHECK(len_at("https:// then words", 0) == 0);

    /* Only http and https; anything else stays ordinary text. */
    CHECK(len_at("file:///etc/passwd", 0) == 0);
    CHECK(len_at("javascript:alert(1)", 0) == 0);
    CHECK(len_at("mailto:a@b.com", 0) == 0);

    /* An OpenChime permalink is not a web address: oct_url_len and the
     * extractor (what the daemon would fetch) leave it alone... */
    CHECK(len_at("openchime://ws.example/c/3/m/4", 0) == 0);
    {
        oct_url_span sp[2];
        const char *t = "see openchime:///c/3/m/4 and https://a.com";
        CHECK(oct_url_extract(t, strlen(t), sp, 2) == 1);
    }
    /* ...and oct_url_permalink_len takes exactly its shape, host or none. */
    {
        static const struct { const char *s; size_t i, want; } P[] = {
            { "openchime:///c/3/m/4", 0, 20 },
            { "openchime://ws.example:8443/c/3", 0, 31 },
            { "go openchime:///c/3/m/4.", 3, 20 },            /* the full stop is the sentence's */
            { "(openchime:///c/3/m/4)", 1, 20 },
            { "OpenChime:///C/3", 0, 0 },                      /* the path is exact */
            { "openchime:///c/", 0, 0 },
            { "openchime:///c/3/x", 0, 0 },
            { "openchime://h/c/3?x=1", 0, 17 },                /* a "?" ends the sentence, not the link */
            { "openchime://h/../c/3", 0, 0 },
            { "xopenchime:///c/3", 1, 0 },                      /* not at a boundary */
            { "javascript:openchime:///c/3", 11, 0 },
        };
        for (size_t k = 0; k < sizeof P / sizeof P[0]; k++)
            CHECK(oct_url_permalink_len(P[k].s, strlen(P[k].s), P[k].i) == P[k].want);
    }
    /* ...and oct_url_is_message_link only one, whole, that names a message. */
    CHECK(oct_url_is_message_link("openchime:///c/3/m/4") && oct_url_is_message_link("openchime://ws.example:8443/c/3/m/40"));
    {
        static const char *const NO[] = { "openchime:///c/3", "openchime:///c/3/m/", "openchime:///c/3/m/0", "openchime:///c/3/m/4 more",
                                          "https://example.com/c/3/m/4", "" };
        for (size_t k = 0; k < sizeof NO / sizeof NO[0]; k++) CHECK(!oct_url_is_message_link(NO[k]));
        CHECK(!oct_url_is_message_link(NULL));
    }

    /* The opening boundary: start, whitespace, opening bracket, or a run of
     * formatting delimiters looked through to one of those — never a word. */
    CHECK(len_at("xhttps://example.com", 1) == 0);
    CHECK(len_at("see https://example.com", 4) == 19);
    CHECK(len_at("(https://example.com)", 1) == 19);
    {
        const char *s = "a*https://example.com*";        /* run traces to 'a' */
        CHECK(len_at(s, 2) == 0);
    }

    /* A stop byte ends the address outright. */
    CHECK(len_at("https://a.com>rest", 0) == 13);
    CHECK(len_at("https://a.com\"quoted", 0) == 13);

}

static void test_extract(void) {
    oct_url_span sp[4];

    /* Two addresses, in order. */
    {
        const char *s = "see https://a.com and http://b.org/x today";
        size_t n = oct_url_extract(s, strlen(s), sp, 4);
        CHECK(n == 2);
        CHECK(sp[0].start == 4 && sp[0].len == 13);
        CHECK(sp[1].start == 22 && sp[1].len == 14);
    }

    /* The cap is a cap, not a crash. */
    {
        const char *s = "https://a.com https://b.com https://c.com";
        size_t n = oct_url_extract(s, strlen(s), sp, 2);
        CHECK(n == 2);
    }

    /* What a client renders literally is not extracted: inline code and a
     * closed fenced block suppress addresses, exactly as they suppress
     * emphasis in the formatting parser. */
    {
        const char *s = "`https://a.com`";
        CHECK(oct_url_extract(s, strlen(s), sp, 4) == 0);
    }
    {
        const char *s = "```\nhttps://a.com\n``` then https://b.org";
        size_t n = oct_url_extract(s, strlen(s), sp, 4);
        CHECK(n == 1);
        CHECK(strncmp(s + sp[0].start, "https://b.org", sp[0].len) == 0);
    }
    /* An UNCLOSED fence is literal text, so its address counts. */
    {
        const char *s = "``` https://a.com";
        CHECK(oct_url_extract(s, strlen(s), sp, 4) == 1);
    }

    /* Degenerate inputs. */
    CHECK(oct_url_extract(NULL, 0, sp, 4) == 0);
    CHECK(oct_url_extract("x", 1, sp, 0) == 0);
    {
        const char *s = "no links here";
        CHECK(oct_url_extract(s, strlen(s), sp, 4) == 0);
    }

}

/* An authority's host and port, for the daemon's outbound HTTP: IPv6 in
 * brackets comes back without them, a bare IPv6 is refused (its colons would be
 * read as a port), and the Host header brackets IPv6 again. */
static void test_authority(void) {
    static const struct { const char *in; int ok; const char *host, *port; } T[] = {
        { "push.example.com",         1, "push.example.com", "dflt" },
        { "push.example.com:8443",    1, "push.example.com", "8443" },
        { "10.0.0.5:9000",            1, "10.0.0.5",         "9000" },
        { "[2001:db8::1]",            1, "2001:db8::1",      "dflt" },
        { "[2001:db8::1]:8443",       1, "2001:db8::1",      "8443" },
        { "[::1]:9000",               1, "::1",              "9000" },
        { "2001:db8::1",              0, NULL, NULL },
        { "[2001:db8::1",             0, NULL, NULL },
        { "[2001:db8::1]x",           0, NULL, NULL },
        { "[]:80",                    0, NULL, NULL },
        { "host:",                    0, NULL, NULL },
        { "host:0",                   0, NULL, NULL },
        { "host:70000",               0, NULL, NULL },
        { "host:8a",                  0, NULL, NULL },
        { "",                         0, NULL, NULL },
    };
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
        char host[64] = "", port[8] = "dflt";
        int rc = oct_url_authority(T[i].in, strlen(T[i].in), host, sizeof host, port, sizeof port);
        int ok = T[i].ok ? rc == 0 && strcmp(host, T[i].host) == 0 && strcmp(port, T[i].port) == 0
                         : rc != 0;
        if (!ok) printf("  authority(%s) = %d host=%s port=%s\n", T[i].in, rc, host, port);
        CHECK(ok);
    }
    /* Where the daemon may send a signed request: https anywhere, plain http to
     * loopback only. */
    CHECK(oct_url_transport_ok("https://central.example/api/machine"));
    CHECK(oct_url_transport_ok("https://[2001:db8::1]:8443/x"));
    CHECK(oct_url_transport_ok("http://127.0.0.1:9000/x"));
    CHECK(oct_url_transport_ok("http://[::1]:9000"));
    CHECK(oct_url_transport_ok("http://localhost/x"));
    CHECK(!oct_url_transport_ok("http://central.example/api"));
    CHECK(!oct_url_transport_ok("http://127.0.0.1.evil.example/x"));
    CHECK(!oct_url_transport_ok("http://localhost.evil.example/x"));
    CHECK(!oct_url_transport_ok("http://10.0.0.5/x"));
    CHECK(!oct_url_transport_ok("ftp://127.0.0.1/x"));
    CHECK(!oct_url_transport_ok("https:///x"));
    CHECK(!oct_url_transport_ok(NULL));
    char out[64];
    CHECK(oct_url_hostheader("2001:db8::1", "8443", out, sizeof out) == 0 && strcmp(out, "[2001:db8::1]:8443") == 0);
    CHECK(oct_url_hostheader("::1", NULL, out, sizeof out) == 0 && strcmp(out, "[::1]") == 0);
    CHECK(oct_url_hostheader("push.example.com", "", out, sizeof out) == 0 && strcmp(out, "push.example.com") == 0);
    CHECK(oct_url_hostheader("10.0.0.5", "9000", out, sizeof out) == 0 && strcmp(out, "10.0.0.5:9000") == 0);
    CHECK(oct_url_hostheader("a.example", "1", out, 4) != 0);
}

/* Both forms of an openchime:// link (CLIENT.md "Links"): a copied permalink
 * names its workspace by host, an email's by audience id, with a thread beside
 * the message; anything else is not a link to follow. */
static void test_permalink_forms(void) {
    oca_permalink pl;
    CHECK(oca_permalink_parse("openchime://chat.acme.example/c/7/m/42", &pl));
    CHECK(pl.kind == OCA_PERMALINK_HOST && !strcmp(pl.where, "chat.acme.example"));
    CHECK(pl.channel == 7 && pl.message == 42 && pl.thread == 0);
    CHECK(oca_permalink_parse("  openchime://chat.acme.example:8443/c/7", &pl));
    CHECK(!strcmp(pl.where, "chat.acme.example:8443") && pl.channel == 7 && pl.message == 0);

    CHECK(oca_permalink_parse("openchime://w/ws_AbC-12_xyz/c/7", &pl));
    CHECK(pl.kind == OCA_PERMALINK_AUDIENCE && !strcmp(pl.where, "ws_AbC-12_xyz"));
    CHECK(pl.channel == 7 && pl.message == 0 && pl.thread == 0);
    CHECK(oca_permalink_parse("openchime://w/ws_AbC-12_xyz/c/7/m/42/t/40", &pl));
    CHECK(pl.channel == 7 && pl.message == 42 && pl.thread == 40);
    CHECK(oca_permalink_parse("openchime://w/ws_AbC-12_xyz/c/7/t/40", &pl));
    CHECK(pl.message == 0 && pl.thread == 40);

    CHECK(!oca_permalink_parse("https://chat.acme.example/c/7", &pl));
    CHECK(!oca_permalink_parse("openchime://chat.acme.example/c/0", &pl));
    CHECK(!oca_permalink_parse("openchime://chat.acme.example/m/42", &pl));
    CHECK(!oca_permalink_parse("openchime://w/acme/c/7", &pl));           /* not an audience id */
    CHECK(!oca_permalink_parse("openchime://w/ws_a.b.c/c/7", &pl));       /* a host is not one */
    CHECK(!oca_permalink_parse("openchime://w/ws_AbC-12_xyz/c/7/m/x", &pl));
    CHECK(!oca_permalink_parse("openchime://w/ws_AbC-12_xyz/c/7/extra", &pl));
}

int run_url_tests(void) {
    printf("url: authority\n");
    test_authority();
    printf("url: extent\n");
    test_extent();
    printf("url: extract\n");
    test_extract();
    printf("url: openchime:// links\n");
    test_permalink_forms();
    return failures;
}
