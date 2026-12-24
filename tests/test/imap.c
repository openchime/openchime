/* The mailbox client (imap.h) against a mail server this file plays: no socket
 * and no waiting -- the server's own clock is the held one, moved as it is waited
 * on. */

#include "check.h"
#include "ocd/imap.h"
#include "ocs/clock.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint32_t uid; const char *raw; uint64_t size; int gone; } msg;
typedef struct {
    int    starttls, up, idle, move, uidplus, refuse_login, refuse_done, drop_after;
    char   in[8192], out[65536], log[8192], moved[200];
    size_t n_in, n_out;
    msg    m[6];
    int    n_m, idling, waits, arrives, commands;
    char   idle_tag[16];
} server;
static server S;

static void out(const char *s) { S.n_out += (size_t)snprintf(S.out + S.n_out, sizeof S.out - S.n_out, "%s", s); }
static void caps(void) { char b[200]; snprintf(b, sizeof b, "* CAPABILITY IMAP4rev1 AUTH=XOAUTH2%s%s%s\r\n", S.idle ? " IDLE" : "", S.move ? " MOVE" : "", S.uidplus ? " UIDPLUS" : ""); out(b); }

static void answer(char *l) {
    char tag[16], b[600];
    if (S.idling) { if (!strcmp(l, "DONE")) { S.idling = 0; snprintf(b, sizeof b, "%sOK done\r\n", S.idle_tag); out(b); } return; }
    char *sp = strchr(l, ' ');
    if (!sp) return;
    snprintf(tag, sizeof tag, "%.*s", (int)(sp - l + 1), l);
    char *c = sp + 1;
    S.commands++;
    if (strncmp(c, "CAPA", 4) != 0) snprintf(S.log + strlen(S.log), sizeof S.log - strlen(S.log), "%s\n", c);
    const char *end = "OK fine";
    unsigned uid = 0;
    if (!strcmp(c, "CAPABILITY")) caps();
    else if (!strcmp(c, "STARTTLS")) end = S.starttls ? "OK go" : "BAD no";
    else if (!strncmp(c, "LOGIN", 5)) { CHECK(S.up); end = S.refuse_login ? "NO wrong" : "OK in"; }
    else if (!strcmp(c, "AUTHENTICATE XOAUTH2")) { CHECK(S.up); out("+ \r\n"); snprintf(S.idle_tag, sizeof S.idle_tag, "%s", tag); return; }
    else if (!strncmp(c, "SELECT", 6)) out("* 3 EXISTS\r\n* OK [UIDVALIDITY 1] x\r\n");
    else if (sscanf(c, "UID SEARCH UNDELETED UID %u:*", &uid) == 1) {
        out("* SEARCH");
        int any = 0;
        for (int i = 0; i < S.n_m; i++) if (!S.m[i].gone && S.m[i].uid >= uid) { snprintf(b, sizeof b, " %u", S.m[i].uid); out(b); any = 1; }
        for (int i = S.n_m - 1; i >= 0 && !any; i--) if (!S.m[i].gone) { snprintf(b, sizeof b, " %u", S.m[i].uid); out(b); any = 1; }   /* "n:*": the last, at least */
        out("\r\n");
    } else if (sscanf(c, "UID FETCH %u", &uid) == 1) {
        for (int i = 0; i < S.n_m; i++) if (S.m[i].uid == uid) {
            if (strstr(c, "SIZE")) snprintf(b, sizeof b, "* 1 FETCH (UID %u RFC822.SIZE %llu)\r\n", uid, (unsigned long long)(S.m[i].size ? S.m[i].size : strlen(S.m[i].raw)));
            else snprintf(b, sizeof b, "* 1 FETCH (UID %u BODY[] {%zu}\r\n%s)\r\n", uid, strlen(S.m[i].raw), S.m[i].raw);
            out(b);
        }
    } else if (sscanf(c, "UID MOVE %u", &uid) == 1 || sscanf(c, "UID COPY %u", &uid) == 1) {
        if (S.refuse_done) end = "NO no such folder";
        else {
            snprintf(S.moved + strlen(S.moved), sizeof S.moved - strlen(S.moved), "%u ", uid);
            if (c[4] == 'M') for (int i = 0; i < S.n_m; i++) if (S.m[i].uid == uid) S.m[i].gone = 1;
        }
    } else if (sscanf(c, "UID STORE %u", &uid) == 1) { for (int i = 0; i < S.n_m; i++) if (S.m[i].uid == uid) S.m[i].gone = 1; }
    else if (!strcmp(c, "IDLE")) { S.idling = 1; snprintf(S.idle_tag, sizeof S.idle_tag, "%s", tag); out("+ idling\r\n"); return; }
    snprintf(b, sizeof b, "%s%s\r\n", tag, end);
    out(b);
}

static void *s_dial(void *ctx, const char *host, int port, int tls, char *err, size_t cap) { (void)ctx; (void)err; (void)cap; CHECK(!strcmp(host, "mail.example.com") && port == 993); S.up = tls; out("* OK ready\r\n"); return &S; }
static int s_tls(void *c, const char *host, char *err, size_t cap) { (void)c; (void)host; (void)err; (void)cap; S.up = 1; return 0; }
static long s_read(void *c, char *b, size_t cap) {
    (void)c;
    if (S.drop_after && S.commands >= S.drop_after) return 0;
    size_t n = S.n_out < cap ? S.n_out : cap;
    n = n > 11 ? 11 : n;
    memcpy(b, S.out, n);
    memmove(S.out, S.out + n, S.n_out - n);
    S.n_out -= n;
    return (long)n;
}
static int s_write(void *c, const char *b, size_t len) {
    (void)c;
    if (S.n_in + len >= sizeof S.in) return -1;
    memcpy(S.in + S.n_in, b, len);
    S.n_in += len;
    S.in[S.n_in] = '\0';
    for (char *nl; (nl = strstr(S.in, "\r\n")); ) {
        char l[8192];
        snprintf(l, sizeof l, "%.*s", (int)(nl - S.in), S.in);
        S.n_in -= (size_t)(nl + 2 - S.in);
        memmove(S.in, nl + 2, S.n_in + 1);
        if (!strchr(l, ' ') && strcmp(l, "DONE")) {                        /* the token asked for */
            snprintf(S.log + strlen(S.log), sizeof S.log - strlen(S.log), "%s\n", l);
            char e[40];
            if (!l[0]) { snprintf(e, sizeof e, "%sNO wrong\r\n", S.idle_tag); out(e); }
            else if (S.refuse_login) out("+ eyJzdGF0dXMiOiI0MDEifQ==\r\n");
            else { snprintf(e, sizeof e, "%sOK in\r\n", S.idle_tag); out(e); }
            continue;
        }
        answer(l);
    }
    return 0;
}
/* The server's silence: the clock moves, and after a while mail comes. */
static int s_wait(void *c, int ms) {
    (void)c;
    if (S.n_out) return 1;
    ocs_clock_advance((uint64_t)(ms > 0 ? ms : 0));
    S.waits++;
    if (S.arrives && S.waits == S.arrives) {
        S.m[S.n_m++] = (msg){ 90, "From: late@example.com\r\n\r\nlate", 0, 0 };
        if (S.idling) { out("* 1 EXISTS\r\n"); return 1; }
    }
    return 0;
}
static void s_close(void *c) { (void)c; }
static const ocd_mail_net NET = { s_dial, s_tls, s_read, s_write, s_wait, s_close, NULL };

typedef struct { int n, stop_at, later, over; char got[600]; } taker;
static int take(void *ctx, const char *raw, size_t len) {
    taker *t = ctx;
    t->n++;
    if (!raw) { t->over++; return 1; }
    snprintf(t->got + strlen(t->got), sizeof t->got - strlen(t->got), "[%.*s]", (int)len, raw);
    return t->later != t->n;
}
static int stopping(void *ctx) { taker *t = ctx; return t->n >= t->stop_at; }

static ocd_imap_opts opts(void) {
    return (ocd_imap_opts){ .host = "mail.example.com", .port = 993, .user = "chime \"x\"", .password = "p\\w", .folder = "INBOX", .done = "Done", .net = &NET };
}
static void fresh(void) {
    memset(&S, 0, sizeof S);
    S.idle = S.move = S.uidplus = 1;
    S.m[0] = (msg){ 7, "From: a@example.com\r\n\r\none {3}\r\n", 0, 0 };
    S.m[1] = (msg){ 9, "two", 0, 0 };
    S.n_m = 2;
}

static void test_watch(void) {
    char err[200];
    int ready = 0;
    ocd_imap_opts o = opts();
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    /* Both handed over whole and put away, then one that comes while it idles. */
    fresh();
    S.arrives = 5;
    taker t = { .stop_at = 3 };
    CHECK(ocd_imap_watch(&o, take, stopping, &t, &ready, err, sizeof err) == 0 && ready);
    CHECK(strcmp(t.got, "[From: a@example.com\r\n\r\none {3}\r\n][two][From: late@example.com\r\n\r\nlate]") == 0);
    CHECK(strstr(S.log, "LOGIN \"chime \\\"x\\\"\" \"p\\\\w\"\n") && strstr(S.log, "UID MOVE 7 \"Done\"\n") && strcmp(S.moved, "7 9 90 ") == 0);
    /* No IDLE, MOVE or UIDPLUS: polled each two minutes, copied and deleted. */
    fresh();
    S.idle = S.move = S.uidplus = 0;
    S.arrives = 100;
    t = (taker){ .stop_at = 3 };
    uint64_t was = ocs_clock_mono_ms();
    CHECK(ocd_imap_watch(&o, take, stopping, &t, &ready, err, sizeof err) == 0 && t.n == 3);
    CHECK(ocs_clock_mono_ms() - was == OCD_IMAP_POLL_MS && strstr(S.log, "UID COPY 7 \"Done\"\nUID STORE 7 +FLAGS.SILENT (\\Deleted)\nEXPUNGE\n") && !strstr(S.log, "IDLE"));
    /* No folder for them: deleted. */
    fresh();
    o.done = "";
    t = (taker){ .stop_at = 2 };
    CHECK(ocd_imap_watch(&o, take, stopping, &t, NULL, err, sizeof err) == 0 && strstr(S.log, "UID STORE 7 +FLAGS.SILENT (\\Deleted)\nUID EXPUNGE 7\n") && !S.moved[0]);
    o.done = "Done";
    /* One not taken now stays, and is offered again. */
    fresh();
    t = (taker){ .stop_at = 3, .later = 1 };
    CHECK(ocd_imap_watch(&o, take, stopping, &t, NULL, err, sizeof err) == 0 && strcmp(S.moved, "9 7 ") == 0);
    /* One too large is never fetched. */
    fresh();
    S.m[0].size = OCD_IMAP_MSG_MAX + 1;
    t = (taker){ .stop_at = 2 };
    CHECK(ocd_imap_watch(&o, take, stopping, &t, NULL, err, sizeof err) == 0 && t.over == 1 && !strstr(S.log, "UID FETCH 7 (BODY") && strcmp(S.moved, "7 9 ") == 0);
    ocs_clock_release();
}

static int a_token(void *ctx, char *o, size_t cap, char *err, size_t errcap) { (void)ctx; (void)err; (void)errcap; snprintf(o, cap, "tok"); return 0; }

static void test_sign_in(void) {
    char err[200];
    ocd_imap_opts o = opts();
    taker t = { .stop_at = 2 };
    /* STARTTLS first; a server without it is told nothing. */
    o.starttls = 1;
    fresh(); S.starttls = 1;
    CHECK(ocd_imap_watch(&o, take, stopping, &t, NULL, err, sizeof err) == 0 && strncmp(S.log, "STARTTLS\nLOGIN", 14) == 0);
    fresh(); t = (taker){ .stop_at = 2 };
    CHECK(ocd_imap_watch(&o, take, stopping, &t, NULL, err, sizeof err) == -1 && strcmp(S.log, "STARTTLS\n") == 0 && err[0]);
    /* A token in place of the password, taken and refused. */
    o = opts(); o.user = "chime"; o.token = a_token;
    fresh(); t = (taker){ .stop_at = 2 };
    CHECK(ocd_imap_watch(&o, take, stopping, &t, NULL, err, sizeof err) == 0 && strstr(S.log, "AUTHENTICATE XOAUTH2\ndXNlcj1jaGltZQFhdXRoPUJlYXJlciB0b2sBAQ==\n"));
    fresh(); S.refuse_login = 1; t = (taker){ .stop_at = 2 };
    CHECK(ocd_imap_watch(&o, take, stopping, &t, NULL, err, sizeof err) == -1 && t.n == 0 && err[0]);
    o = opts();
    fresh(); S.refuse_login = 1;
    CHECK(ocd_imap_watch(&o, take, stopping, &t, NULL, err, sizeof err) == -1 && !strstr(err, "p\\w"));
    o.password = "a\r\nA9 DELETE INBOX";
    fresh();
    CHECK(ocd_imap_watch(&o, take, stopping, &t, NULL, err, sizeof err) == -1 && !strstr(S.log, "DELETE INBOX"));
    /* A folder that will not take the handled, and a connection that drops. */
    o = opts();
    fresh(); S.refuse_done = 1; t = (taker){ .stop_at = 2 };
    CHECK(ocd_imap_watch(&o, take, stopping, &t, NULL, err, sizeof err) == -1 && t.n == 1);
    fresh(); S.drop_after = 5; t = (taker){ .stop_at = 2 };
    CHECK(ocd_imap_watch(&o, take, stopping, &t, NULL, err, sizeof err) == -1 && err[0]);
}

static void test_answers(void) {
    ocd_imap_resp r;
    static const char A[] = "* 1 FETCH (BODY[] {5}\r\nhello UID 7)\r\nA1 OK x\r\n";
    long n = ocd_imap_parse(A, sizeof A - 1, &r);
    CHECK(n == 37 && r.lit_len == 5 && memcmp(r.lit, "hello", 5) == 0 && r.line_len == 21);
    for (size_t i = 0; i < 37; i++) CHECK(ocd_imap_parse(A, i, &r) == 0);
    CHECK(ocd_imap_parse(A + n, sizeof A - 1 - (size_t)n, &r) == 9 && !r.lit);
    CHECK(ocd_imap_parse("* x {99999999}\r\n", 16, &r) == -1);
    CHECK(ocd_imap_parse("* x {abc}\r\n", 11, &r) == 11 && ocd_imap_parse("* {}\r\n", 6, &r) == 6);
}

int run_imap_tests(void) {
    printf("test_imap: the mailbox client against a played server: signing in, reading, putting away, idling and polling\n");
    test_answers();
    test_watch();
    test_sign_in();
    return failures;
}
