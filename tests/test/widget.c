/* The web widget's pure parts (widget.h, WEB-WIDGET.md): which sites may embed
 * it, a visitor's frames and their limit, tokens, a poll's `after`, and the
 * routes. The wire is tests/test/netloop.c's. */
#include "ocd/widget.h"
#include "check.h"
#include "widget_token.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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

/* A site's token for its signed-in visitor: taken when its key, issuer,
 * audience and time are right, and the visitor it names the same each time;
 * refused otherwise, each for its own reason. */
static void test_identify(void) {
    wt_signer s, other;
    CHECK(wt_start(&s) == 0 && wt_start(&other) == 0);
    const char *ISS = "https://shop.example/auth", *AUD = "openchime-widget";
    const unsigned long long NOW = 1900000000ull;
    char tok[2000];
    ocd_idt_claims c;
    wt_token(&s, ISS, AUD, "cust-42", "Dana Lee", "dana@shop.example", NOW - 10, 300, tok, sizeof tok);
    CHECK(ocd_widget_identify(tok, strlen(tok), s.jwks, ISS, AUD, NOW, &c) == OCD_IDT_OK &&
          !strcmp(c.sub, "cust-42") && !strcmp(c.name, "Dana Lee") && !strcmp(c.email, "dana@shop.example"));
    /* A minute of the clocks' disagreement either way, and no more. */
    CHECK(ocd_widget_identify(tok, strlen(tok), s.jwks, ISS, AUD, NOW + 290 + 59, &c) == OCD_IDT_OK);
    CHECK(ocd_widget_identify(tok, strlen(tok), s.jwks, ISS, AUD, NOW + 290 + 60, &c) == OCD_IDT_TIME && !c.sub[0]);
    wt_token(&s, ISS, AUD, "cust-42", "Dana Lee", "", NOW + 61, 300, tok, sizeof tok);
    CHECK(ocd_widget_identify(tok, strlen(tok), s.jwks, ISS, AUD, NOW, &c) == OCD_IDT_TIME);
    /* Another issuer, another audience, another key. */
    wt_token(&s, "https://elsewhere.example", AUD, "cust-42", "Dana Lee", "", NOW, 300, tok, sizeof tok);
    CHECK(ocd_widget_identify(tok, strlen(tok), s.jwks, ISS, AUD, NOW, &c) == OCD_IDT_CLAIMS);
    wt_token(&s, ISS, "another-app", "cust-42", "Dana Lee", "", NOW, 300, tok, sizeof tok);
    CHECK(ocd_widget_identify(tok, strlen(tok), s.jwks, ISS, AUD, NOW, &c) == OCD_IDT_CLAIMS);
    wt_token(&other, ISS, AUD, "cust-42", "Dana Lee", "", NOW, 300, tok, sizeof tok);
    CHECK(ocd_widget_identify(tok, strlen(tok), s.jwks, ISS, AUD, NOW, &c) == OCD_IDT_SIGNATURE);
    /* Its payload changed after it was signed. */
    wt_token(&s, ISS, AUD, "cust-42", "Dana Lee", "", NOW, 300, tok, sizeof tok);
    char *dot = strchr(tok, '.');
    if (dot) dot[3] = dot[3] == 'A' ? 'B' : 'A';
    CHECK(ocd_widget_identify(tok, strlen(tok), s.jwks, ISS, AUD, NOW, &c) != OCD_IDT_OK);
    /* No subject; nothing to check against. */
    char p[300];
    snprintf(p, sizeof p, "{\"iss\":\"%s\",\"aud\":\"%s\",\"iat\":%llu,\"exp\":%llu}", ISS, AUD, NOW, NOW + 300);
    wt_sign(&s, p, tok, sizeof tok);
    CHECK(ocd_widget_identify(tok, strlen(tok), s.jwks, ISS, AUD, NOW, &c) == OCD_IDT_CLAIMS);
    CHECK(ocd_widget_identify(tok, strlen(tok), NULL, ISS, AUD, NOW, &c) != OCD_IDT_OK);
    CHECK(ocd_widget_identify(tok, strlen(tok), s.jwks, "", AUD, NOW, &c) != OCD_IDT_OK);
    /* The same subject is the same visitor; another subject, or the same from another issuer, is not. */
    char a[OCD_WIDGET_SUBJECT_LEN + 1], b[OCD_WIDGET_SUBJECT_LEN + 1], d[OCD_WIDGET_SUBJECT_LEN + 1];
    ocd_widget_subject(ISS, "cust-42", a);
    ocd_widget_subject(ISS, "cust-42", b);
    ocd_widget_subject(ISS, "cust-43", d);
    CHECK(strlen(a) == OCD_WIDGET_SUBJECT_LEN && !strncmp(a, "visitor:", 8) && !strcmp(a, b) && strcmp(a, d));
    ocd_widget_subject("https://elsewhere.example", "cust-42", d);
    CHECK(strcmp(a, d) != 0);
    wt_end(&s);
    wt_end(&other);
}

/* A name a visitor gives, what the webhook is asked, and what it may answer. */
static void test_given(void) {
    CHECK(ocd_widget_name_ok("Dana Lee") && ocd_widget_name_ok("Zoë Ångström") && ocd_widget_name_ok("x"));
    char longest[OCD_WIDGET_GIVEN_MAX + 2];
    memset(longest, 'n', sizeof longest);
    longest[OCD_WIDGET_GIVEN_MAX] = '\0';
    CHECK(ocd_widget_name_ok(longest));
    longest[OCD_WIDGET_GIVEN_MAX] = 'n'; longest[OCD_WIDGET_GIVEN_MAX + 1] = '\0';
    CHECK(!ocd_widget_name_ok(longest));
    CHECK(!ocd_widget_name_ok("") && !ocd_widget_name_ok("   ") && !ocd_widget_name_ok("Dana\nLee") && !ocd_widget_name_ok("Dana\tLee") && !ocd_widget_name_ok(NULL));
    char body[400];
    CHECK(ocd_widget_vouch_body(body, sizeof body, 17, "Dana \"D\" Lee\\", "dana@shop.example", "https://shop.example") > 0);
    CHECK(!strcmp(body, "{\"type\":\"widget_visitor\",\"visitor\":\"U17\",\"name\":\"Dana \\\"D\\\" Lee\\\\\","
                        "\"email\":\"dana@shop.example\",\"origin\":\"https://shop.example\"}"));
    CHECK(ocd_widget_vouch_body(body, 60, 17, "Dana Lee", "dana@shop.example", "https://shop.example") == -1);
    CHECK(ocd_widget_vouch_body(body, sizeof body, 17, "Dana Lee", NULL, "https://shop.example") > 0 && strstr(body, "\"email\":\"\""));
    const char *yes = "{\"verified\":true}", *no[] = { "{\"verified\":false}", "{\"verified\":\"true\"}", "{\"verified\":1}", "{}", "true", "", "{\"verified\":" };
    CHECK(ocd_widget_vouched(yes, strlen(yes)));
    CHECK(ocd_widget_vouched(" { \"ok\": 1, \"verified\" : true } ", 33));
    for (size_t i = 0; i < sizeof no / sizeof no[0]; i++) CHECK(!ocd_widget_vouched(no[i], strlen(no[i])));
    CHECK(!ocd_widget_vouched(NULL, 0));
}

static void test_email(void) {
    char *out = NULL;
    CHECK(kind_of("{\"type\":\"email\",\"email\":\"dana.lee+shop@mail.example.com\"}", &out) == OCD_WIDGET_EMAIL && out &&
          !strcmp(out, "dana.lee+shop@mail.example.com"));
    free(out);
    const char *bad[] = { "", "dana", "@example.com", "dana@", "dana@example", "dana@.com", "dana@example.", "dana@a..com", "a@b@c.com",
                          "dana lee@example.com", "dana@example.com\\nhi", "<dana@example.com>" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char js[120];
        snprintf(js, sizeof js, "{\"type\":\"email\",\"email\":\"%s\"}", bad[i]);
        CHECK(kind_of(js, &out) == OCD_WIDGET_BAD && out == NULL);
    }
    char longest[260];
    memset(longest, 'a', sizeof longest);
    snprintf(longest + 245, sizeof longest - 245, "@mail.com");               /* 254 bytes */
    CHECK(strlen(longest) == 254 && ocd_widget_email_ok(longest));
    snprintf(longest + 245, sizeof longest - 245, "@mails.com");
    CHECK(!ocd_widget_email_ok(longest));
}

/* A moment on the wall clock where the server is, in ms. */
static uint64_t at(int y, int mon, int d, int h, int m) {
    struct tm t = { .tm_year = y - 1900, .tm_mon = mon - 1, .tm_mday = d, .tm_hour = h, .tm_min = m, .tm_isdst = -1 };
    return (uint64_t)mktime(&t) * 1000;
}

/* The hours it is answered in, and the next opening outside them; through a
 * weekend, a day with two spans, and the nights the clocks change. */
static void test_hours(void) {
    const char *was = getenv("TZ");
    char keep[64];
    snprintf(keep, sizeof keep, "%s", was ? was : "");
    setenv("TZ", "EST5EDT,M3.2.0,M11.1.0", 1);
    tzset();
    const char *week = "Mon-Fri 09:00-17:00, Sat 10:00-14:00";
    uint64_t next = 7;
    CHECK(ocd_widget_open_at("", at(2026, 12, 16, 3, 0), &next) == 1 && next == 0);          /* always */
    /* Wednesday 16 December 2026. */
    CHECK(ocd_widget_open_at(week, at(2026, 12, 16, 9, 0), &next) == 1 && next == 0);
    CHECK(ocd_widget_open_at(week, at(2026, 12, 16, 16, 59), NULL) == 1);
    CHECK(ocd_widget_open_at(week, at(2026, 12, 16, 8, 59), &next) == 0 && next == at(2026, 12, 16, 9, 0));
    CHECK(ocd_widget_open_at(week, at(2026, 12, 16, 17, 0), &next) == 0 && next == at(2026, 12, 17, 9, 0));
    CHECK(ocd_widget_open_at(week, at(2026, 12, 18, 18, 0), &next) == 0 && next == at(2026, 12, 19, 10, 0));
    CHECK(ocd_widget_open_at(week, at(2026, 12, 19, 15, 0), &next) == 0 && next == at(2026, 12, 21, 9, 0));
    /* One day a week, just closed: the same day next week. Two spans a day; days over the week's end; to midnight. */
    CHECK(ocd_widget_open_at("Wed 09:00-10:00", at(2026, 12, 16, 10, 0), &next) == 0 && next == at(2026, 12, 23, 9, 0));
    CHECK(ocd_widget_open_at("Wed 09:00-12:00,Wed 13:00-17:00", at(2026, 12, 16, 12, 30), &next) == 0 && next == at(2026, 12, 16, 13, 0));
    CHECK(ocd_widget_open_at("Sat-Mon 09:00-17:00", at(2026, 12, 20, 12, 0), NULL) == 1 &&
          ocd_widget_open_at("Sat-Mon 09:00-17:00", at(2026, 12, 16, 12, 0), &next) == 0 && next == at(2026, 12, 19, 9, 0));
    CHECK(ocd_widget_open_at("Mon-Sun 00:00-24:00", at(2026, 12, 16, 23, 59), NULL) == 1);
    /* The clocks go forward on Sunday 8 March 2026 and back on 1 November: 09:00 stays 09:00. */
    CHECK(ocd_widget_open_at(week, at(2026, 3, 7, 20, 0), &next) == 0 && next == at(2026, 3, 9, 9, 0) && next - at(2026, 3, 7, 20, 0) == 36ull * 3600000);
    CHECK(ocd_widget_open_at(week, at(2026, 10, 31, 20, 0), &next) == 0 && next == at(2026, 11, 2, 9, 0) && next - at(2026, 10, 31, 20, 0) == 38ull * 3600000);
    const char *bad[] = { "Mon", "Mon 9:00-17:00", "Mon 09:00", "Mon 17:00-09:00", "Mon 09:00-09:00", "Mon 09:00-24:01", "Mon 09:60-10:00",
                          "Mon- 09:00-17:00", "Monday 09:00-17:00", "weekdays 09:00-17:00", "Mon 09:00-17:00;", "Mon 09:00-17:00,", "Mon 09:00-17:00 Tue 09:00-17:00" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) CHECK(ocd_widget_open_at(bad[i], at(2026, 12, 16, 9, 0), NULL) == -1);

    /* A chat's channel: the day it is where the server is, and the visitor. */
    char name[OCD_WIDGET_NAME_MAX + 1];
    const char *pat = NULL;
    CHECK(ocd_widget_landing("thread", &pat) == 0 && !pat);
    CHECK(ocd_widget_landing("channel:support-{date}-{visitor}", &pat) == 1 && pat);
    CHECK(pat && ocd_widget_channel_name(pat, "1a2b3c4d", at(2026, 12, 16, 23, 30), name, sizeof name) == 0 && !strcmp(name, "support-20261216-1a2b3c4d"));
    CHECK(ocd_widget_channel_name("{visitor}", "1a2b3c4d", 0, name, 8) == -1);               /* does not fit */
    const char *no[] = { "", "threads", "channel:", "channel:support", "channel:support-{date}", "channel:a b-{visitor}", "channel:#a-{visitor}",
                         "channel:{name}-{visitor}", "channel:a-name-that-is-much-too-long-for-any-channel-to-have-{visitor}" };
    for (size_t i = 0; i < sizeof no / sizeof no[0]; i++) CHECK(ocd_widget_landing(no[i], &pat) == -1);
    if (was) setenv("TZ", keep, 1); else unsetenv("TZ");
    tzset();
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
    test_identify();
    test_given();
    test_email();
    test_hours();
    test_tokens();
    test_query_and_routes();
    return failures;
}
