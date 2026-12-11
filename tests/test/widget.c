/* The web widget's pure parts (widget.h, WEB-WIDGET.md): which sites may embed
 * it, a visitor's frames and their limit, tokens, a poll's `after`, and the
 * routes. The wire is tests/test/netloop.c's. */
#include "ocd/widget.h"
#include "check.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int kind_of(const char *js, char **out) { return ocd_widget_parse_frame(js, strlen(js), out); }

static void test_origins(void) {
    const char *list = "https://a.test, https://b.test:8443 https://c.test";
    CHECK(ocd_widget_origin_allowed(list, "https://a.test", 14));
    CHECK(ocd_widget_origin_allowed(list, "https://b.test:8443", 19));
    CHECK(ocd_widget_origin_allowed(list, "https://c.test", 14));
    CHECK(!ocd_widget_origin_allowed(list, "https://a.tes", 13));          /* exact, not a prefix */
    CHECK(!ocd_widget_origin_allowed(list, "http://a.test", 13));
    CHECK(!ocd_widget_origin_allowed(list, "https://a.test.evil", 19));
    CHECK(!ocd_widget_origin_allowed("", "https://a.test", 14));           /* none allowed */
    CHECK(!ocd_widget_origin_allowed(list, "", 0));
}

static void test_frames(void) {
    char *out = NULL;
    CHECK(kind_of("{\"type\":\"message\",\"text\":\"Hello\"}", &out) == OCD_WIDGET_MESSAGE && out && !strcmp(out, "Hello"));
    free(out);
    CHECK(kind_of("{\"type\":\"message\",\"text\":\"caf\\u00e9 \\\"ok\\\"\"}", &out) == OCD_WIDGET_MESSAGE &&
          out && !strcmp(out, "caf\xC3\xA9 \"ok\""));
    free(out);
    CHECK(kind_of("{\"type\":\"typing\"}", &out) == OCD_WIDGET_TYPING && out == NULL);
    CHECK(kind_of("{\"type\":\"auth\",\"token\":\"abc\"}", &out) == OCD_WIDGET_AUTH && out && !strcmp(out, "abc"));
    free(out);
    const char *bad[] = { "", "[]", "{\"text\":\"x\"}", "{\"type\":\"message\"}", "{\"type\":\"message\",\"text\":\" \\n\"}",
                          "{\"type\":\"message\",\"text\":5}", "{\"type\":\"leave\"}", "{\"type\":\"message\",\"text\":\"x\"" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        CHECK(kind_of(bad[i], &out) == OCD_WIDGET_BAD && out == NULL);
    }
    /* 4000 characters, not bytes: 4000 two-byte characters pass; one more does not. */
    static char js[OCD_WIDGET_BODY_MAX + 64];
    for (int extra = 0; extra < 2; extra++) {
        int n = snprintf(js, sizeof js, "{\"type\":\"message\",\"text\":\"");
        for (unsigned i = 0; i < OCD_WIDGET_TEXT_MAX + (unsigned)extra; i++) { js[n++] = (char)0xC3; js[n++] = (char)0xA9; }
        snprintf(js + n, sizeof js - (size_t)n, "\"}");
        int k = kind_of(js, &out);
        CHECK(extra ? k == OCD_WIDGET_BAD : (k == OCD_WIDGET_MESSAGE && out && strlen(out) == 2 * OCD_WIDGET_TEXT_MAX));
        free(out);
    }
    /* Over the size cap, whatever it says. */
    static char big[OCD_WIDGET_BODY_MAX + 2];
    memset(big, ' ', sizeof big - 1); big[sizeof big - 1] = '\0';
    CHECK(kind_of(big, &out) == OCD_WIDGET_BAD);
}

static void test_tokens(void) {
    uint8_t t[32], u[32], h1[32], h2[32];
    for (int i = 0; i < 32; i++) t[i] = (uint8_t)(i * 7 + 1);
    char hex[65];
    ocd_widget_token_hex(t, hex);
    CHECK(strlen(hex) == 64 && ocd_widget_token_parse(hex, 64, u) == 0 && !memcmp(t, u, 32));
    char bearer[80];
    snprintf(bearer, sizeof bearer, "Bearer %s", hex);
    CHECK(ocd_widget_token_parse(bearer, strlen(bearer), u) == 0 && !memcmp(t, u, 32));
    CHECK(ocd_widget_token_parse(hex, 63, u) != 0);
    hex[10] = 'g';
    CHECK(ocd_widget_token_parse(hex, 64, u) != 0);
    ocd_widget_token_hash(t, h1);
    t[0] ^= 1;
    ocd_widget_token_hash(t, h2);
    CHECK(memcmp(h1, h2, 32) != 0 && memcmp(h1, t, 32) != 0);           /* the hash, not the token */
}

static void test_query_and_routes(void) {
    uint64_t a = 99;
    CHECK(ocd_widget_query_after("/widget/v1/poll", 15, &a) == 0 && a == 0);
    const char *p = "/widget/v1/poll?x=1&after=1234";
    CHECK(ocd_widget_query_after(p, strlen(p), &a) == 0 && a == 1234);
    p = "/widget/v1/poll?after=12a";
    CHECK(ocd_widget_query_after(p, strlen(p), &a) != 0);
    p = "/widget/v1/poll?after=99999999999999999999999";
    CHECK(ocd_widget_query_after(p, strlen(p), &a) != 0);
    CHECK(ocd_widget_route("/widget/v1/session", 18) == OCD_WIDGET_R_SESSION);
    CHECK(ocd_widget_route("/widget/v1/poll?after=3", 23) == OCD_WIDGET_R_POLL);
    CHECK(ocd_widget_route("/widget/v1/send", 15) == OCD_WIDGET_R_SEND);
    CHECK(ocd_widget_route("/widget/v1/ws", 13) == OCD_WIDGET_R_WS);
    CHECK(ocd_widget_route("/widget/v1/sessions", 19) == OCD_WIDGET_R_NONE);
    CHECK(ocd_widget_route("/widget/v2/send", 15) == OCD_WIDGET_R_NONE);
}

int run_widget_tests(void) {
    printf("test_widget: the web widget's allowed sites, frames and their 4,000-character limit, tokens, a poll's after, routes\n");
    test_origins();
    test_frames();
    test_tokens();
    test_query_and_routes();
    return failures;
}
