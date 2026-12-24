/* A received email, read (mime.h): its headers folded and encoded, its parts in
 * one another, both encodings, the character sets, and what is broken or
 * hostile -- and HTML as text (oct/html.h). Every message is written here. */

#include "check.h"
#include "ocd/mime.h"
#include "oct/html.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int rd(const char *raw, ocd_mail *m) { return ocd_mime_parse(raw, strlen(raw), 20, m); }
#define IS(a, b) do { const char *a_ = (a); CHECK(a_ && strcmp(a_, (b)) == 0); if (!a_ || strcmp(a_, (b))) printf("    [%s]\n", a_ ? a_ : "(null)"); } while (0)

static void test_headers(void) {
    ocd_mail m;
    CHECK(rd("From: =?utf-8?Q?Ana_Mar=C3=ADa?= <Ana@Example.com>\r\nSubject: =?UTF-8?B?UXVhcnRlcmx5?=\r\n =?utf-8?q?_n=C3=BAmeros?= today\r\n\r\nhi\r\n", &m) == 0);
    IS(m.from_name, "Ana María"); IS(m.from, "Ana@Example.com"); IS(m.subject, "Quarterly números today"); IS(m.text, "hi");
    CHECK(!m.automatic && !m.n_files);
    ocd_mail_free(&m);
    /* A name in quotes with a comma, a comment, an address alone, and a bare one. */
    CHECK(rd("From: \"Lee, Bo\" (work) <bo@example.com>\n\nx", &m) == 0);
    IS(m.from_name, "Lee, Bo"); IS(m.from, "bo@example.com"); IS(m.subject, "");
    ocd_mail_free(&m);
    CHECK(rd("from: cy@example.com\nSUBJECT : spaced\n\nx", &m) == 0);
    IS(m.from_name, ""); IS(m.from, "cy@example.com"); IS(m.subject, "spaced");
    ocd_mail_free(&m);
    /* No address, and one that tries to be more than one. */
    CHECK(rd("From: nobody\n\nx", &m) == 0); IS(m.from, ""); ocd_mail_free(&m);
    CHECK(rd("From: <a@b.example> <c@d.example\n\nx", &m) == 0); ocd_mail_free(&m);
    /* No header at all is no mail. */
    CHECK(rd("", &m) == OCD_MIME_BAD); ocd_mail_free(&m);
    CHECK(rd("just words\n\nmore", &m) == OCD_MIME_BAD); ocd_mail_free(&m);
    /* By a program, or to a list. */
    static const struct { const char *h; int is; } A[] = { { "Auto-Submitted: no", 0 }, { "Auto-Submitted: auto-replied", 1 }, { "Auto-Submitted: NO; x=1", 0 },
        { "Precedence: bulk", 1 }, { "Precedence: List", 1 }, { "Precedence: first-class", 0 } };
    for (size_t i = 0; i < sizeof A / sizeof A[0]; i++) {
        char raw[200];
        snprintf(raw, sizeof raw, "From: a@b.example\n%s\n\nx", A[i].h);
        CHECK(rd(raw, &m) == 0 && m.automatic == A[i].is);
        ocd_mail_free(&m);
    }
    /* The topmost of several, and the addresses in a list. */
    static const char R[] = "To: x+1@in.example, \"Y, Z\" <y@in.example>;\r\nAuthentication-Results: a;\r\n\tspf=pass\r\nAuthentication-Results: b\r\n\r\nTo: body@in.example\r\n";
    char *v = ocd_mime_header(R, strlen(R), "Authentication-Results", 0), a[255];
    IS(v, "a; spf=pass"); free(v);
    v = ocd_mime_header(R, strlen(R), "authentication-results", 1); IS(v, "b"); free(v);
    CHECK(ocd_mime_header(R, strlen(R), "Authentication-Results", 2) == NULL);
    v = ocd_mime_header(R, strlen(R), "To", 0);
    CHECK(v && ocd_mime_address(v, 0, a, sizeof a) == 1); IS(a, "x+1@in.example");
    CHECK(v && ocd_mime_address(v, 1, a, sizeof a) == 1); IS(a, "y@in.example");
    CHECK(v && ocd_mime_address(v, 2, a, sizeof a) == 0);
    free(v);
}

static void test_parts(void) {
    ocd_mail m;
    /* Plain before HTML, files beside them, one inside a related part. */
    CHECK(rd("From: a@b.example\r\nContent-Type: multipart/mixed; boundary=\"out er\"\r\n\r\npreamble\r\n--out er\r\n"
             "Content-Type: multipart/alternative; boundary=in\r\n\r\n--in\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Transfer-Encoding: quoted-printable\r\n\r\n"
             "caf=C3=A9 and a long =\r\nline  \r\nnext\r\n--in\r\nContent-Type: multipart/related; boundary=rel\r\n\r\n--rel\r\nContent-Type: text/html\r\n\r\n<b>no</b>\r\n--rel\r\n"
             "Content-Type: image/png; name=dot.png\r\nContent-Transfer-Encoding: base64\r\n\r\naGVs\r\nbG8=\r\n--rel--\r\n--in--\r\n--out er\r\n"
             "Content-Type: application/pdf\r\nContent-Disposition: attachment;\r\n filename*0*=utf-8''r%C3%A9; filename*1=\"sum\\\"e.pdf\"\r\n\r\nPDF\r\n--out er--\r\nepilogue\r\n", &m) == 0);
    IS(m.text, "café and a long line\nnext");
    CHECK(m.n_files == 2);
    if (m.n_files == 2) {
        IS(m.files[0].name, "dot.png"); IS(m.files[0].type, "image/png"); CHECK(m.files[0].len == 5 && memcmp(m.files[0].data, "hello", 5) == 0);
        IS(m.files[1].name, "résum\"e.pdf"); CHECK(m.files[1].len == 3 && memcmp(m.files[1].data, "PDF", 3) == 0);
    }
    ocd_mail_free(&m);
    /* HTML alone is read as text; an empty plain part does not stand for it. */
    CHECK(rd("From: a@b.example\nContent-Type: multipart/alternative; boundary=x\n\n--x\nContent-Type: text/plain\n\n \n--x\nContent-Type: text/html\n\n<p>Hello <b>you</b></p>\n--x--\n", &m) == 0);
    IS(m.text, "Hello **you**");
    ocd_mail_free(&m);
    /* Two texts are both said; a boundary that never closes runs to the end. */
    CHECK(rd("From: a@b.example\nContent-Type: multipart/mixed; boundary=x\n\n--x\n\none\n--xy\nstill one\n--x\n\ntwo", &m) == 0);
    IS(m.text, "one\n--xy\nstill one\n\ntwo");
    ocd_mail_free(&m);
    /* Another message inside is a file of its own. */
    CHECK(rd("From: a@b.example\nContent-Type: multipart/mixed; boundary=x\n\n--x\nContent-Type: message/rfc822\n\nFrom: c@d.example\n\ninner\n--x--", &m) == 0);
    CHECK(m.n_files == 1); if (m.n_files) IS(m.files[0].name, "message.eml"); IS(m.text, "");
    ocd_mail_free(&m);
}

/* A name is a name, not a path; and never empty. */
static void test_names(void) {
    static const struct { const char *given, *shown; } N[] = { { "../../etc/passwd", "passwd" }, { "C:\\x\\run.exe", "run.exe" }, { "..", "attachment" }, { "", "attachment" },
        { "a\tb.txt", "a b.txt" }, { "=?utf-8?B?w6kudHh0?=", "é.txt" }, { "dots. . ", "dots" } };
    for (size_t i = 0; i < sizeof N / sizeof N[0]; i++) {
        char raw[300];
        ocd_mail m;
        snprintf(raw, sizeof raw, "From: a@b.example\nContent-Type: application/x\nContent-Disposition: attachment; filename=\"%s\"\n\nx", N[i].given);
        for (char *p = raw; *p; p++) if (*p == '\\' && p[1] == 'x') { memmove(p + 1, p, strlen(p) + 1); p++; }
        for (char *p = raw; *p; p++) if (*p == '\\' && p[1] == 'r') { memmove(p + 1, p, strlen(p) + 1); p++; }
        CHECK(rd(raw, &m) == 0 && m.n_files == 1);
        if (m.n_files) IS(m.files[0].name, N[i].shown);
        ocd_mail_free(&m);
    }
}

static void test_charsets(void) {
    static const struct { const char *set, *in, *out; } C[] = {
        { "iso-8859-1", "\xE9", "é" }, { "iso-8859-1", "\x93q\x94", "“q”" }, { "latin1", "\xFC", "ü" }, { "ISO-8859-15", "\xA4", "€" }, { "windows-1251", "\xCF\xF0", "Пр" }, { "koi9", "a\xC1", "a\xEF\xBF\xBD" },
        { "iso-8859-7", "\xE1", "α" }, { "utf-8", "\xC3\xA9\xFF", "é\xEF\xBF\xBD" }, { "utf-8", "\xC0\xAF", "\xEF\xBF\xBD\xEF\xBF\xBD" }, { "us-ascii", "\xC3\xA9", "é" }, { "windows-1250", "\xBE", "ľ" },
        { "utf-8", "\xED\xA0\x80", "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD" }, { "", "plain", "plain" },
    };
    for (size_t i = 0; i < sizeof C / sizeof C[0]; i++) {
        size_t n = 0;
        char *u = ocd_mime_to_utf8(C[i].set, (const uint8_t *)C[i].in, strlen(C[i].in), &n);
        IS(u, C[i].out);
        CHECK(u && n == strlen(C[i].out));
        free(u);
    }
}

/* Too many files, too deep, too many parts: over or cut, never all the memory. */
static void test_bounds(void) {
    ocd_mail m;
    size_t cap = 400000, n = 0;
    char *raw = malloc(cap);
    if (!raw) { CHECK(raw != NULL); return; }
    n += (size_t)snprintf(raw + n, cap - n, "From: a@b.example\nContent-Type: multipart/mixed; boundary=x\n\n");
    for (int i = 0; i < 21; i++) n += (size_t)snprintf(raw + n, cap - n, "--x\nContent-Type: image/png\n\nd%d\n", i);
    CHECK(ocd_mime_parse(raw, n, 20, &m) == OCD_MIME_OVER); ocd_mail_free(&m);
    CHECK(ocd_mime_parse(raw, n, 21, &m) == 0 && m.n_files == 21); ocd_mail_free(&m);
    n = (size_t)snprintf(raw, cap, "From: a@b.example\n");
    for (int i = 0; i < 60; i++) n += (size_t)snprintf(raw + n, cap - n, "Content-Type: multipart/mixed; boundary=b%d\n\n--b%d\n", i, i);
    n += (size_t)snprintf(raw + n, cap - n, "\ndeep");
    CHECK(ocd_mime_parse(raw, n, 20, &m) == 0); IS(m.text, ""); ocd_mail_free(&m);
    n = (size_t)snprintf(raw, cap, "From: a@b.example\nContent-Type: multipart/mixed; boundary=x\n\n");
    for (int i = 0; i < 5000; i++) n += (size_t)snprintf(raw + n, cap - n, "--x\n\na\n");
    CHECK(ocd_mime_parse(raw, n, 20, &m) == 0 && strlen(m.text) < 3 * OCD_MIME_PARTS); ocd_mail_free(&m);
    /* A NUL in the text, and lone returns. */
    static const char Z[] = "From: a@b.example\n\na\0b\rc\x01";
    CHECK(ocd_mime_parse(Z, sizeof Z - 1, 20, &m) == 0); IS(m.text, "ab\nc"); ocd_mail_free(&m);
    free(raw);
}

static void test_unquote(void) {
    static const struct { const char *in, *out; } Q[] = {
        { "Yes.\n\nOn Mon, 5 Jan 2026 at 10:00, Ana wrote:\n> Ready?\n", "Yes." },
        { "Yes.\nOn Mon, 5 Jan 2026 at 10:00, Ana\n<ana@example.com> wrote:\n> Ready?", "Yes." },
        { "> Ready?\nYes.\n> And?\nAlso.", "Yes.\nAlso." },
        { "Fine\n-----Original Message-----\nFrom: x", "Fine" },
        { "On Monday we ship.\nGood?", "On Monday we ship.\nGood?" },
        { "> only quoted", "" }, { "", "" },
    };
    for (size_t i = 0; i < sizeof Q / sizeof Q[0]; i++) {
        char b[300];
        snprintf(b, sizeof b, "%s", Q[i].in);
        ocd_mail_unquote(b);
        IS(b, Q[i].out);
    }
}

static void test_html(void) {
    static const struct { const char *in, *out; } H[] = {
        { "<html><head><title>T</title><style>p{}</style></head><body><p>One&nbsp;two &amp; <i>three</i></p><p>Four<br>five</p></body></html>", "One two & _three_\n\nFour\nfive" },
        { "<ul><li>a<li>b</ul>after", "- a\n- b\n\nafter" },
        { "<a href=\"https://x.example/?a=1&amp;b=2\">the plan</a>, <a href='https://y.example'>https://y.example</a>", "the plan (https://x.example/?a=1&b=2), https://y.example" },
        { "<a href=\"javascript:alert(1)\">x</a>", "x" },
        { "<blockquote>said<p>more</blockquote>mine", "> said\n>\n> more\n\nmine" },
        { "a<!-- <b>not</b> --> b<script>if (a<b) x()</script>c", "a bc" },
        { "&#8217;&#x1F600;&bogus; 1 < 2", "’😀&bogus; 1 < 2" },
        { "<pre>a  b\nc</pre>", "a  b\nc" },
        { "<b></b>x<img alt=\"a chart\" src=y>", "xa chart" },
        { "<p title=\"a > b\">ok", "ok" }, { "<", "<" }, { "<!--", "" }, { "", "" }, { "<style>p", "" },
    };
    for (size_t i = 0; i < sizeof H / sizeof H[0]; i++) {
        char *t = oct_html_text(H[i].in, strlen(H[i].in));
        IS(t, H[i].out);
        free(t);
    }
}

int run_mime_tests(void) {
    printf("test_mime: a received email's headers, parts, encodings and character sets, what is broken in one, a reply without its quotes, HTML as text\n");
    test_headers();
    test_parts();
    test_names();
    test_charsets();
    test_bounds();
    test_unquote();
    test_html();
    return failures;
}
