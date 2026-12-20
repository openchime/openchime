/* Mail into the workspace (mail_in.h, mail_src.h, dbwriter.mail.c): its addresses and
 * who may write to them, what is posted and what is refused, the same message from
 * each source, the limits, and conversations by email with somebody outside. The
 * writer runs inline and the clock is held; central is played here. */

#include "check.h"
#include "fakehttp.h"
#include "testenv.h"

#include "ocd/auth.h"
#include "ocd/blobstore.h"
#include "ocd/config.h"
#include "ocd/email.h"
#include "ocd/email.smtp.h"
#include "ocd/enroll.h"
#include "ocd/mail_in.h"
#include "ocd/mail_src.h"
#include "ocd/mailkey.h"
#include "ocd/migrate.h"
#include "ocs/clock.h"
#include "ocw/central.h"
#include "ocw/protocol.h"
#include "ocx/hpke.h"

#include <mbedtls/base64.h>
#include <mbedtls/md.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define T0  1767225600000ull
#define DAY 86400000ull

static char g_dir[256], g_path[400];
static const char *const NAMES[] = { "OPENCHIME_EMAIL_PROVIDER", "OPENCHIME_MAIL_ADDRESS_FORMAT", "OPENCHIME_MAIL_AUTHSERV_ID", "OPENCHIME_EMAIL_EXTERNAL" };

typedef struct { ocd_dbwriter *w; ocd_blobstore *blobs; ocd_mail_in *in; uint64_t ana, bo, channel; ocd_dbres *last; } ws;

static void settings(const char *provider, const char *external) {
    char err[300] = "";
    setenv(NAMES[0], provider, 1);
    setenv(NAMES[1], "chime+{token}@in.example", 1);
    setenv(NAMES[2], "mx.example", 1);
    setenv(NAMES[3], external, 1);
    CHECK(ocd_config_load(err, sizeof err) == 0);
    if (err[0]) printf("    %s\n", err);
    for (int i = 0; i < 4; i++) unsetenv(NAMES[i]);
}

static int64_t sql(const char *q) {
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    int64_t v = -1;
    if (sqlite3_open(g_path, &db) == SQLITE_OK) {
        sqlite3_busy_timeout(db, 5000);
        ocd_migrate_functions(db);
        if (sqlite3_prepare_v2(db, q, -1, &st, NULL) == SQLITE_OK) v = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int64(st, 0) : 0;
        else printf("    %s\n", sqlite3_errmsg(db));
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    return v;
}
static char g_text[70000];
static const char *text(const char *q) {
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    g_text[0] = '\0';
    if (sqlite3_open(g_path, &db) == SQLITE_OK && sqlite3_prepare_v2(db, q, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
        snprintf(g_text, sizeof g_text, "%s", sqlite3_column_text(st, 0) ? (const char *)sqlite3_column_text(st, 0) : "");
    sqlite3_finalize(st);
    sqlite3_close(db);
    return g_text;
}

/* `j` done: its answer of one of the two types, caller frees; what the pipeline waits for is told. */
static ocd_dbres *done(ws *s, ocd_job *j, int a, int b) {
    ocd_dbres *got = NULL, *x;
    ocd_dbwriter_submit(s->w, j);
    ocd_dbwriter_seam_run(s->w);
    while ((x = ocd_dbwriter_next_result(s->w))) {
        if (x->type == OCD_RES_MAIL_POSTED || x->type == OCD_RES_MAIL_REFUSED) ocd_mail_in_done(s->in, x->mail_ticket, x->mail_status);
        if (!got && (x->type == a || x->type == b)) got = x; else ocd_dbres_free(x);
    }
    return got;
}
static void submit(void *ctx, ocd_job *j) {
    ws *s = ctx;
    ocd_dbres_free(s->last);
    s->last = done(s, j, OCD_RES_MAIL_POSTED, OCD_RES_MAIL_REFUSED);
}

static int open_ws(ws *s) {
    char p[420];
    static const uint8_t KEY[32] = { 3 };
    const char *const END[3] = { "", "-wal", "-shm" };
    memset(s, 0, sizeof *s);
    ocs_clock_set_wall(T0);
    ocd_mailaddr_set(KEY, "chime+{token}@in.example");
    snprintf(g_path, sizeof g_path, "%s/mail.db", g_dir);
    for (int i = 0; i < 3; i++) { snprintf(p, sizeof p, "%s%s", g_path, END[i]); remove(p); }
    s->w = ocd_dbwriter_seam_start_inline(g_path);
    snprintf(p, sizeof p, "%s/blobs", g_dir);
    s->blobs = ocd_blobstore_open(p, NULL);
    s->in = ocd_mail_in_open(g_path, s->blobs, submit, s);
    if (!s->w || !s->blobs || !s->in) return -1;
    ocd_dbwriter_seam_set_pw_mem(s->w, 8);
    s->ana = ocd_dbwriter_register_local(s->w, "ana", "pw-of-ana-1", OCW_ROLE_OWNER, 8);
    s->bo = ocd_dbwriter_register_local(s->w, "bo", "pw-of-bo-11", OCW_ROLE_MEMBER, 8);
    char q[200];
    snprintf(q, sizeof q, "UPDATE users SET email='bo@example.com' WHERE id=%llu;", (unsigned long long)s->bo);
    sql(q);
    s->channel = 1;
    return s->ana && s->bo ? 0 : -1;
}
static void close_ws(ws *s) {
    ocd_dbres_free(s->last);
    ocd_mail_in_close(s->in);
    if (s->w) ocd_dbwriter_stop(s->w);
    ocd_blobstore_close(s->blobs);
}

/* An address's job, as `who`: the answer's address, "" for none or a refusal (its code in *err). */
static void address(ws *s, uint64_t who, uint8_t op, uint64_t cid, uint8_t policy, const char *allow, char out[300], uint16_t *err) {
    ocd_job *j = ocd_job_new(OCD_JOB_MAIL_ADDRESS, 1);
    j->user_id = who; j->channel_id = cid; j->mail_op = op; j->mail_policy = policy;
    if (allow) j->mail_allow = strdup(allow);
    ocd_dbres *r = done(s, j, OCD_RES_MAIL_ADDRESS, OCD_RES_CHANNEL_ERR);
    snprintf(out, 300, "%s", r && r->type == OCD_RES_MAIL_ADDRESS ? r->mail_address : "");
    if (err) *err = r && r->type == OCD_RES_CHANNEL_ERR ? r->err_code : 0;
    ocd_dbres_free(r);
}
static int mail_(ws *s, const char *to, const char *from, const char *headers, const char *body, int proved) {
    char raw[4000];
    snprintf(raw, sizeof raw, "From: %s\r\nTo: %s\r\nSubject: The plan\r\n%s\r\n%s", from, to, headers, body);
    ocd_mail_trust t = { NULL, proved };
    return ocd_mail_in_take(s->in, raw, strlen(raw), &t);
}
#define POSTS() sql("SELECT COUNT(*) FROM messages WHERE author_id=(SELECT id FROM users WHERE subject='system:email');")

static void test_channel(void) {
    ws s;
    char a[300], b[300];
    uint16_t err = 0;
    settings("null", "on");
    CHECK(open_ws(&s) == 0);
    /* Not a member's to turn on, nor to see. */
    address(&s, s.bo, OCW_MAIL_ON, 1, OCW_MAIL_ANYONE, NULL, a, &err);
    CHECK(!a[0] && err == OCW_ERR_FORBIDDEN);
    address(&s, s.ana, OCW_MAIL_SHOW, 1, 0, NULL, a, &err);
    CHECK(!a[0] && !err);
    address(&s, s.ana, OCW_MAIL_ON, 1, OCW_MAIL_ANYONE, NULL, a, &err);
    CHECK(strlen(a) == strlen("chime+@in.example") + 26 && !err);
    address(&s, s.ana, OCW_MAIL_SHOW, 1, 0, NULL, b, &err);
    CHECK(strcmp(a, b) == 0);                                  /* it can be shown again */
    CHECK(sql("SELECT COUNT(*) FROM mail_addresses WHERE length(token_hash)=32 AND length(nonce)=16;") == 1);
    /* Posted: under the sender's name, the subject over the text, with its file. */
    CHECK(mail_(&s, a, "Lee <lee@partner.example>", "Content-Type: multipart/mixed; boundary=x\r\n",
                "--x\r\n\r\nShip *it*.\r\n--x\r\nContent-Type: text/csv\r\nContent-Disposition: attachment; filename=n.csv\r\n\r\n1,2\r\n--x--", -1) == 202);
    CHECK(strcmp(text("SELECT CAST(body AS TEXT) FROM messages ORDER BY id DESC LIMIT 1;"), "**The plan**\nShip *it*.") == 0);
    CHECK(strcmp(text("SELECT author_name FROM messages ORDER BY id DESC LIMIT 1;"), "Lee") == 0);
    CHECK(strcmp(text("SELECT filename||' '||mime||' '||size FROM attachments WHERE sha256 IS NOT NULL;"), "n.csv text/csv 3") == 0);
    CHECK(s.last && s.last->n_attach == 1 && s.last->channel_id == 1 && s.last->n_members >= 2);
    char key[80];
    uint64_t size = 0;
    snprintf(key, sizeof key, "%s", text("SELECT storage_key FROM attachments;"));
    ocd_blob_reader *br = ocd_blob_get_begin(s.blobs, key, &size);
    CHECK(br && size == 3);
    if (br) ocd_blob_get_close(br);
    /* The envelope's recipient stands for the headers when it is known; case is nothing. */
    ocd_mail_trust t = { a, 0 };
    for (char *p = a; *p; p++) if (*p >= 'a' && *p <= 'z') *p = (char)(*p - 32);
    static const char R[] = "From: x@y.example\r\nTo: somebody@else.example\r\n\r\nhi";
    CHECK(ocd_mail_in_take(s.in, R, strlen(R), &t) == 202 && POSTS() == 2);
    /* Renewed: the one before for a day more, then not; off, neither. */
    address(&s, s.ana, OCW_MAIL_SHOW, 1, 0, NULL, a, NULL);
    address(&s, s.ana, OCW_MAIL_RENEW, 1, OCW_MAIL_ANYONE, NULL, b, NULL);
    CHECK(b[0] && strcmp(a, b) != 0);
    ocs_clock_set_wall(T0 + DAY - 1);
    CHECK(mail_(&s, a, "x@y.example", "", "a", -1) == 202 && mail_(&s, b, "x@y.example", "", "b", -1) == 202);
    ocs_clock_set_wall(T0 + DAY + 1);
    CHECK(mail_(&s, a, "x@y.example", "", "a", -1) == 404 && mail_(&s, b, "x@y.example", "", "b", -1) == 202 && POSTS() == 5);
    address(&s, s.ana, OCW_MAIL_OFF, 1, 0, NULL, a, NULL);
    CHECK(!a[0] && mail_(&s, b, "x@y.example", "", "b", -1) == 404);
    /* Each change audited, by whom and for which channel; a refusal and a showing are not changes. */
    char aq[200];
    snprintf(aq, sizeof aq, "SELECT group_concat(detail, ',') FROM (SELECT detail FROM audit_log WHERE action='channel.email' AND actor_id=%llu AND target_id=1 ORDER BY id);",
             (unsigned long long)s.ana);
    CHECK(strcmp(text(aq), "on,renewed,off") == 0 && sql("SELECT COUNT(*) FROM audit_log WHERE action='channel.email';") == 3);
    /* An address nobody has, none at all, and what is no message. */
    CHECK(mail_(&s, "chime+aaaaaaaaaaaaaaaaaaaaaaaaaa@in.example", "x@y.example", "", "b", -1) == 404 && mail_(&s, "chime@in.example", "x@y.example", "", "b", -1) == 404);
    CHECK(ocd_mail_in_take(s.in, "nothing", 7, &t) == 404 && POSTS() == 5);
    /* An archived channel takes none. */
    address(&s, s.ana, OCW_MAIL_ON, 1, OCW_MAIL_ANYONE, NULL, a, NULL);
    sql("UPDATE channels SET archived_at_ms=1 WHERE id=1;");
    CHECK(mail_(&s, a, "x@y.example", "", "b", -1) == 404 && POSTS() == 5);
    close_ws(&s);
}

/* Who may write, and what is believed of who wrote (REQ-412). */
static void test_senders(void) {
    ws s;
    char a[300];
    uint16_t err = 0;
    settings("null", "on");
    CHECK(open_ws(&s) == 0);
#define GOOD "Authentication-Results: mx.example; spf=fail (x; dmarc=pass header.from=example.com); dmarc=pass (p=none) header.from=example.com\r\n"
    address(&s, s.ana, OCW_MAIL_ON, 1, OCW_MAIL_MEMBERS, NULL, a, NULL);
    CHECK(mail_(&s, a, "Bo <Bo@example.com>", GOOD, "x", -1) == 202 && mail_(&s, a, "bo@example.com", "", "x", 1) == 202);
    CHECK(mail_(&s, a, "bo@example.com", "", "x", -1) == 404 && mail_(&s, a, "bo@example.com", "", "x", 0) == 404 && mail_(&s, a, "lee@example.com", "", "x", 1) == 404);
    /* A header of another server's, one below the first, one for another domain, one that failed. */
    CHECK(mail_(&s, a, "bo@example.com", "Authentication-Results: mx.evil; dmarc=pass header.from=example.com\r\n", "x", -1) == 404);
    CHECK(mail_(&s, a, "bo@example.com", "Authentication-Results: mx.evil; dmarc=fail\r\n" GOOD, "x", -1) == 404);
    CHECK(mail_(&s, a, "bo@example.com", "Authentication-Results: mx.example; dmarc=pass header.from=evil.example\r\n", "x", -1) == 404);
    CHECK(mail_(&s, a, "bo@example.com", "Authentication-Results: mx.example; dmarc=fail header.from=example.com; spf=pass\r\n", "x", -1) == 404);
    CHECK(mail_(&s, a, "bo@example.com", "Authentication-Results: mx.example; spf=fail (dmarc=pass header.from=example.com)\r\n", "x", -1) == 404);
    /* A list: addresses and whole domains. */
    address(&s, s.ana, OCW_MAIL_ON, 1, OCW_MAIL_LIST, "lee@partner.example; @vendor.example", a, &err);
    CHECK(a[0] && !err);
    CHECK(mail_(&s, a, "LEE@partner.example", "", "x", 1) == 202 && mail_(&s, a, "any@vendor.example", "", "x", 1) == 202 && mail_(&s, a, "bo@example.com", "", "x", 1) == 404 &&
          mail_(&s, a, "x@not-vendor.example", "", "x", 1) == 404 && mail_(&s, a, "lee@partner.example", "", "x", 0) == 404);
    address(&s, s.ana, OCW_MAIL_ON, 1, OCW_MAIL_LIST, "not an address", a, &err);
    CHECK(!a[0] && err == OCW_ERR_MALFORMED_FRAME);
    address(&s, s.ana, OCW_MAIL_ON, 1, OCW_MAIL_ME, NULL, a, &err);
    CHECK(!a[0] && err == OCW_ERR_MALFORMED_FRAME);
    /* One's own: to notes to self, from oneself unless it says anyone. */
    address(&s, s.bo, OCW_MAIL_ON, 0, OCW_MAIL_ME, NULL, a, &err);
    CHECK(a[0] && mail_(&s, a, "bo@example.com", "", "for later", 1) == 202 && mail_(&s, a, "lee@partner.example", "", "x", 1) == 404);
    char q[300];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages m JOIN channels c ON c.id=m.channel_id WHERE c.kind='dm' AND c.dm_key='%llu';", (unsigned long long)s.bo);
    CHECK(sql(q) == 1);
    address(&s, s.bo, OCW_MAIL_ON, 0, OCW_MAIL_ANYONE, NULL, a, &err);
    CHECK(mail_(&s, a, "lee@partner.example", "", "x", -1) == 202 && sql(q) == 2);
    snprintf(q, sizeof q, "SELECT group_concat(detail, ',') FROM (SELECT detail FROM audit_log WHERE action='user.email_address' AND actor_id=%llu ORDER BY id);",
             (unsigned long long)s.bo);
    CHECK(strcmp(text(q), "on,senders") == 0);                     /* one's own address, audited as its changes */
    close_ws(&s);
}

static void test_limits(void) {
    ws s;
    char a[300], *big = malloc(OCD_MAIL_MAX + 2);
    settings("null", "on");
    CHECK(open_ws(&s) == 0 && big != NULL);
    if (!big) return;
    address(&s, s.ana, OCW_MAIL_ON, 1, OCW_MAIL_ANYONE, NULL, a, NULL);
    ocd_mail_trust t = { a, -1 };
    memset(big, 'a', OCD_MAIL_MAX + 1);
    size_t h = (size_t)snprintf(big, 200, "From: x@y.example\nSubject: S\n\n");
    big[h] = 'a';
    CHECK(ocd_mail_in_take(s.in, big, OCD_MAIL_MAX + 1, &t) == 413);
    /* At the size, taken; its text cut, and said to be. */
    CHECK(ocd_mail_in_take(s.in, big, OCD_MAIL_MAX, &t) == 202);
    text("SELECT CAST(body AS TEXT) FROM messages ORDER BY id DESC LIMIT 1;");
    CHECK(strlen(g_text) == strlen("**S**\n") + OCD_MAIL_TEXT_MAX + strlen("\n_The rest of this email was cut._") && strstr(g_text, "a\n_The rest of this email was cut._"));
    /* Three-byte characters: within what a message may be. */
    for (size_t i = h; i + 3 < 200000; i += 3) memcpy(big + i, "\xE2\x82\xAC", 3);
    CHECK(ocd_mail_in_take(s.in, big, h + 150000, &t) == 202);
    text("SELECT CAST(body AS TEXT) FROM messages ORDER BY id DESC LIMIT 1;");
    CHECK(strlen(g_text) <= OCW_MAX_BODY_SIZE && strlen(g_text) > OCW_MAX_BODY_SIZE - 8 && strstr(g_text, "was cut._"));
    /* Twenty-one files: refused whole, none kept. */
    size_t n = (size_t)snprintf(big, 200, "From: x@y.example\nContent-Type: multipart/mixed; boundary=x\n\n");
    for (int i = 0; i < 21; i++) n += (size_t)snprintf(big + n, 100, "--x\nContent-Type: image/png\n\n%d\n", i);
    CHECK(ocd_mail_in_take(s.in, big, n, &t) == 413 && sql("SELECT COUNT(*) FROM attachments;") == 0);
    /* Thirty a minute to one address, and another minute's again. */
    int last = 0;
    for (int i = 0; i < 40 && last != 429; i++) last = mail_(&s, a, "x@y.example", "", "n", -1);
    CHECK(last == 429 && POSTS() == OCD_MAIL_PER_MIN);
    ocs_clock_advance(60000);
    CHECK(mail_(&s, a, "x@y.example", "", "n", -1) == 202);
    free(big);
    close_ws(&s);
}

/* A loop in a test's hands: the post taken, its file's key kept, and it answered as `how` says. */
typedef struct { ocd_mail_in *in; char key[40]; int how, asked; } hands;
static void into_hands(void *ctx, ocd_job *j) {
    hands *h = ctx;
    h->asked++;
    snprintf(h->key, sizeof h->key, "%s", j->n_mail_files ? j->mail_files[0].key : "");
    if (h->how) ocd_mail_in_done(h->in, j->mail_ticket, h->how);
    else ocd_mail_in_stop(h->in);                                       /* never answered: the daemon is stopping */
    ocd_job_free(j);
}

/* A post waits for what comes of it and is told that. Not posted, its files are not kept, since it
 * comes again with them; the pipeline stopped first, nobody knows, and they are. */
static void test_answers(void) {
    ws s;
    char a[300];
    settings("none", "off");
    CHECK(open_ws(&s) == 0);
    address(&s, s.ana, OCW_MAIL_ON, 1, OCW_MAIL_ANYONE, NULL, a, NULL);
    static const char RAW[] = "From: x@y.example\nContent-Type: multipart/mixed; boundary=x\n\n--x\n\nhi\n--x\nContent-Type: image/png; name=a.png\nContent-Disposition: attachment; filename=a.png\n\npng\n--x--\n";
    static const struct { int how, says, kept; } K[] = { { OCD_MAIL_TAKEN, OCD_MAIL_TAKEN, 1 }, { OCD_MAIL_NONE, OCD_MAIL_NONE, 0 }, { OCD_MAIL_RETRY, OCD_MAIL_RETRY, 0 }, { 0, OCD_MAIL_RETRY, 1 } };
    for (int i = 0; i < 4; i++) {
        hands h = { .how = K[i].how };
        uint64_t size = 0;
        h.in = ocd_mail_in_open(g_path, s.blobs, into_hands, &h);
        ocd_mail_trust t = { a, -1 };
        CHECK(h.in && ocd_mail_in_take(h.in, RAW, sizeof RAW - 1, &t) == K[i].says && h.asked == 1 && h.key[0]);
        ocd_blob_reader *br = ocd_blob_get_begin(s.blobs, h.key, &size);
        CHECK((br != NULL) == K[i].kept);
        if (br) ocd_blob_get_close(br);
        /* Stopped, it takes no more: at once, and to be sent again. */
        if (!K[i].how) CHECK(ocd_mail_in_take(h.in, RAW, sizeof RAW - 1, &t) == OCD_MAIL_RETRY);
        ocd_mail_in_close(h.in);
    }
    close_ws(&s);
}

static void test_signature(void) {
    static const char B[] = "From: x@y.example\n\nhi";
    uint8_t mac[32];
    char hex[80] = "sha256=", said[100];
    snprintf(said, sizeof said, "1000\n%s", B);
    mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), (const unsigned char *)"s3cret", 6, (const unsigned char *)said, strlen(said), mac);
    for (int i = 0; i < 32; i++) snprintf(hex + 7 + 2 * i, 3, "%02x", mac[i]);
    CHECK(ocd_mail_signed("s3cret", "1000", hex, B, strlen(B), 1000) && ocd_mail_signed("s3cret", "1000", hex + 7, B, strlen(B), 1300) && ocd_mail_signed("s3cret", "1000", hex, B, strlen(B), 700));
    CHECK(!ocd_mail_signed("s3cret", "1000", hex, B, strlen(B), 1301) && !ocd_mail_signed("s3cret", "1000", hex, B, strlen(B), 699));
    CHECK(!ocd_mail_signed("other", "1000", hex, B, strlen(B), 1000) && !ocd_mail_signed("s3cret", "1001", hex, B, strlen(B), 1000) && !ocd_mail_signed("s3cret", "1000", hex, B, strlen(B) - 1, 1000));
    CHECK(!ocd_mail_signed("", "1000", hex, B, strlen(B), 1000) && !ocd_mail_signed("s3cret", "", hex, B, strlen(B), 1000) && !ocd_mail_signed("s3cret", "1000", "", B, strlen(B), 1000));
}

/* Central: the key registered, a message fetched, opened, posted and answered. */
static void seal(const uint8_t pk[32], const char *id, const char *aud, const char *rcpt, const char *dmarc, const char *raw, const char *key_id, char *out, size_t cap) {
    static uint8_t ct[4000];
    uint8_t enc[32];
    char aad[900], e64[64], c64[6000];
    size_t al = ocd_mail_central_aad(aad, sizeof aad, id, aud, rcpt, dmarc), n = 0;
    CHECK(ocx_hpke_seal_base(pk, (const uint8_t *)OCD_MAIL_CENTRAL_INFO, strlen(OCD_MAIL_CENTRAL_INFO), (const uint8_t *)aad, al, (const uint8_t *)raw, strlen(raw), enc, ct) == 0);
    mbedtls_base64_encode((unsigned char *)e64, sizeof e64, &n, enc, 32);
    mbedtls_base64_encode((unsigned char *)c64, sizeof c64, &n, ct, strlen(raw) + OCX_HPKE_TAG_LEN);
    snprintf(out, cap, "{\"keyId\":\"%s\",\"enc\":\"%s\",\"ciphertext\":\"%s\",\"recipient\":\"%s\",\"dmarc\":\"%s\"}", key_id, e64, c64, rcpt, dmarc);
}
static void test_central(void) {
    ws s;
    char a[300], pk[1024], aud[128], path[400], err[200], raw[400], one[9000], two[9000], three[9000];
    settings("null", "on");
    CHECK(open_ws(&s) == 0 && ocd_enroll_generate(pk, sizeof pk, aud, sizeof aud) == 0);
    address(&s, s.ana, OCW_MAIL_ON, 1, OCW_MAIL_MEMBERS, NULL, a, NULL);
    snprintf(path, sizeof path, "%s/mail-receive.key", g_dir);
    remove(path);
    ocd_mailkey k;
    CHECK(ocd_mailkey_load(path, T0, &k, err, sizeof err) == 0);
    ocd_mail_central *c = ocd_mail_central_new(s.in, "https://central.example/v1/workspace/machine/enroll/claim", aud, pk, path);
    fake_http *f = calloc(1, sizeof *f);
    CHECK(c && f);
    if (!c || !f) return;
    snprintf(raw, sizeof raw, "From: bo@example.com\r\nTo: hidden@list.example\r\nSubject: The plan\r\n\r\nvia central");
    seal(k.pk, "m1", aud, a, "pass", raw, k.id, one, sizeof one);
    /* What central changed after sealing does not open: here, who vouched for it. */
    seal(k.pk, "m2", aud, a, "fail", raw, k.id, two, sizeof two);
    char *d = strstr(two, "\"dmarc\":\"fail\"");
    if (d) memcpy(d, "\"dmarc\":\"pass\"", 14);
    seal(k.pk, "m3", aud, a, "pass", raw, "0000000000000000", three, sizeof three);
    fake_http_answer A[] = { { 200, NULL, "{\"previousQueued\":0}" }, { 200, NULL, one }, { 204, NULL, NULL }, { 200, NULL, two }, { 204, NULL, NULL }, { 200, NULL, three }, { 204, NULL, NULL },
                             { 503, NULL, NULL }, { 200, NULL, one }, { 200, NULL, NULL } };
    fake_http_install(f, A, 10, (fake_http_answer){ 200, NULL, "{}" });
    const char *N[] = { "{\"type\":\"mail\",\"id\":\"m1\",\"size\":9}", "{\"type\":\"mail\",\"id\":\"m1\"}", "{\"type\":\"mail\",\"id\":\"../x\"}", "{\"type\":\"mail\",\"id\":\"m2\"}", "{\"type\":\"mail\",\"id\":\"m3\"}" };
    for (int i = 0; i < 5; i++) ocd_mail_central_notice(c, N[i], strlen(N[i]));
    ocd_mail_central_step(c, T0);
    CHECK(f->seen == 7 && strcmp(f->path[0], OCW_CENTRAL_MAIL_KEY) == 0 && strcmp(f->path[1], OCW_CENTRAL_MAIL_FETCH) == 0 && strcmp(f->path[2], OCW_CENTRAL_MAIL_ACK) == 0);
    CHECK(strstr(f->body[0], k.id) && strstr(f->body[0], "\"previousKeyId\":null"));
    CHECK(strcmp(f->body[1], "{\"id\":\"m1\"}") == 0 && strcmp(f->body[2], "{\"id\":\"m1\",\"status\":202}") == 0);
    CHECK(strstr(f->body[4], "\"status\":404") && strstr(f->body[6], "\"status\":404") && POSTS() == 1);
    CHECK(strcmp(text("SELECT CAST(body AS TEXT) FROM messages ORDER BY id DESC LIMIT 1;"), "**The plan**\nvia central") == 0);
    /* No answer from central: again a minute on, not before. */
    ocd_mail_central_notice(c, N[0], strlen(N[0]));
    CHECK(ocd_mail_central_step(c, T0 + 1000) == T0 + 61000 && f->seen == 8);
    ocd_mail_central_step(c, T0 + 60999);
    CHECK(f->seen == 8);
    ocd_mail_central_step(c, T0 + 61000);
    CHECK(f->seen == 10 && POSTS() == 2);
    ocd_mail_central_stop(c);
    /* Ninety days on the key is another; one sealed to the first still opens, until central holds none. */
    uint64_t later = T0 + OCD_MAILKEY_ROTATE_MS + 1;
    ocs_clock_set_wall(later);
    c = ocd_mail_central_new(s.in, "https://central.example/x", aud, pk, path);
    fake_http_answer B[] = { { 200, NULL, "{\"previousQueued\":1}" }, { 200, NULL, one }, { 204, NULL, NULL }, { 200, NULL, "{\"previousQueued\":0}" } };
    fake_http_install(f, B, 4, (fake_http_answer){ 200, NULL, "{}" });
    ocd_mail_central_notice(c, N[0], strlen(N[0]));
    ocd_mail_central_step(c, later);
    CHECK(f->seen == 3 && strstr(f->body[0], "\"previousKeyId\":\"") && strstr(f->body[2], "\"status\":202") && POSTS() == 3);
    ocd_mailkey now;
    CHECK(ocd_mailkey_load(path, later, &now, err, sizeof err) == 0 && strcmp(now.id, k.id) != 0 && strcmp(now.old_id, k.id) == 0);
    ocd_mail_central_step(c, later + DAY);
    CHECK(f->seen == 4 && ocd_mailkey_load(path, later, &now, err, sizeof err) == 0 && !now.old_id[0]);
    /* Rotated on command, as `--rotate-mail-key` does: the daemon sees the file
     * change and registers the new key at once, the one before named; a second
     * is refused while that one is kept. */
    char nid[17], want[64];
    CHECK(ocd_mailkey_rotate_file(path, later + DAY + 1000, nid, err, sizeof err) == 0 && strcmp(nid, now.id) != 0);
    fake_http_answer R[] = { { 200, NULL, "{\"previousQueued\":2}" } };
    fake_http_install(f, R, 1, (fake_http_answer){ 200, NULL, "{}" });
    ocd_mail_central_step(c, later + DAY + 2000);
    snprintf(want, sizeof want, "\"previousKeyId\":\"%s\"", now.id);
    CHECK(f->seen == 1 && strcmp(f->path[0], OCW_CENTRAL_MAIL_KEY) == 0 && strstr(f->body[0], nid) && strstr(f->body[0], want));
    CHECK(ocd_mailkey_rotate_file(path, later + DAY + 3000, nid, err, sizeof err) == -1 && strstr(err, "still kept"));
    ocd_mail_central_step(c, later + DAY + 4000);
    CHECK(f->seen == 1);                                               /* nothing changed: nothing asked */
    ocd_mail_central_stop(c);
    fake_http_remove();
    free(f);
    CHECK(ocd_mail_box_backoff(1) == 5000 && ocd_mail_box_backoff(3) == 20000 && ocd_mail_box_backoff(50) == 600000);
    close_ws(&s);
}

/* --- somebody outside (REQ-414) --------------------------------------------------------------- */

static uint64_t outside(ws *s, uint64_t who, const char *to, uint16_t *err) {
    ocd_job *j = ocd_job_new(OCD_JOB_MAIL_OPEN, 1);
    j->user_id = who;
    ocd_job_set_email(j, to, strlen(to));
    ocd_dbres *r = done(s, j, OCD_RES_CHANNEL_INFO, OCD_RES_CHANNEL_ERR);
    uint64_t id = r && r->type == OCD_RES_CHANNEL_INFO ? r->channel_id : 0;
    if (err) *err = r && r->type == OCD_RES_CHANNEL_ERR ? r->err_code : 0;
    ocd_dbres_free(r);
    return id;
}
static uint16_t say(ws *s, uint64_t who, uint64_t ch, const char *body) {
    static uint32_t n;
    ocd_job *j = ocd_job_new(OCD_JOB_SEND, 1);
    j->user_id = who; j->channel_id = ch;
    n++;
    memcpy(j->idem, &n, sizeof n);
    ocd_job_set_body(j, body, strlen(body));
    ocd_dbres *r = done(s, j, OCD_RES_SEND_OK, OCD_RES_SEND_ERR);
    uint16_t e = r ? r->type == OCD_RES_SEND_ERR ? r->err_code : 0 : 0xFFFF;
    ocd_dbres_free(r);
    return e;
}

static void test_outside(void) {
    ws s;
    uint16_t err = 0;
    char reply[400], q[300];
    settings("null", "on");
    CHECK(open_ws(&s) == 0);
    uint64_t c = outside(&s, s.bo, "Lee@Partner.example", &err);
    CHECK(c && !err && outside(&s, s.bo, "lee@partner.example", &err) == c);
    snprintf(q, sizeof q, "SELECT name||'|'||topic||'|'||is_public FROM channels WHERE id=%llu;", (unsigned long long)c);
    CHECK(strcmp(text(q), "email-lee|Email with lee@partner.example|0") == 0);
    /* What is said there goes out, its words in it, with an address to answer. */
    CHECK(say(&s, s.bo, c, "Hello \"Lee\"\nShall we?") == 0);
    text("SELECT fields FROM email_outbox WHERE kind='external_message';");
    CHECK(strstr(g_text, "\"from\":\"bo\"") && strstr(g_text, "\"text\":\"Hello \\\"Lee\\\"\\nShall we?\""));
    char *r = strstr(g_text, "\"replyTo\":\"");
    snprintf(reply, sizeof reply, "%.*s", r ? (int)strcspn(r + 11, "\"") : 0, r ? r + 11 : "");
    CHECK(strncmp(reply, "chime+", 6) == 0 && strcmp(text("SELECT recipient FROM email_outbox;"), "lee@partner.example") == 0);
    /* As it is read there. */
    static const uint8_t KEY[32] = { 1 };
    ocd_smtp_opts o = { .from = "chime@example.com", .origin = "https://chat.example", .workspace = "Example", .key = KEY };
    char fields[2000];
    snprintf(fields, sizeof fields, "%s", text("SELECT fields FROM email_outbox;"));
    ocd_email_msg m = { OCD_EMAIL_EXTERNAL, "0123", "lee@partner.example", fields };
    char *out = ocd_email_render(&o, &m, 0);
    char rt[sizeof reply + 16];
    snprintf(rt, sizeof rt, "Reply-To: %s\r\n", reply);
    CHECK(out && strstr(out, "\r\n\r\nHello \"Lee\"\r\nShall we?\r\n") && strstr(out, "Subject: bo at Example\r\n") && strstr(out, rt) && strstr(out, "https://chat.example/mail/stop?a=lee@partner.example&s="));
    free(out);
    /* Their answer, its quotes gone, under their name and address; a machine's is not one. */
    CHECK(mail_(&s, reply, "Lee Chan <lee@home.example>", "", "Yes.\r\n\r\nOn Thu, Bo wrote:\r\n> Shall we?", -1) == 202);
    CHECK(strcmp(text("SELECT author_name||'|'||CAST(body AS TEXT) FROM messages ORDER BY id DESC LIMIT 1;"), "Lee Chan (lee@home.example)|Yes.") == 0);
    CHECK(mail_(&s, reply, "lee@partner.example", "Auto-Submitted: auto-replied\r\n", "Away", -1) == 404 && mail_(&s, reply, "lee@partner.example", "Precedence: bulk\r\n", "Away", -1) == 404);
    CHECK(sql("SELECT COUNT(*) FROM email_outbox;") == 1);          /* an answer is not sent back out */
    /* Its channel has no address of its own to turn on. */
    char a[300];
    address(&s, s.bo, OCW_MAIL_ON, c, OCW_MAIL_ANYONE, NULL, a, &err);
    CHECK(!a[0] && err == OCW_ERR_FORBIDDEN);
    /* Fifty a day, and then the next day's. */
    for (int i = 0; i < 49; i++) CHECK(say(&s, s.bo, c, "more") == 0);
    CHECK(say(&s, s.bo, c, "one more") == OCW_ERR_SEND_RATE_LIMITED && say(&s, s.bo, 1, "elsewhere") == 0);
    ocs_clock_set_wall(T0 + DAY + 1);
    CHECK(say(&s, s.bo, c, "tomorrow") == 0 && sql("SELECT COUNT(*) FROM email_outbox;") == 51);
    /* Twenty conversations. */
    for (int i = 2; i <= 20; i++) { snprintf(q, sizeof q, "p%d@partner.example", i); CHECK(outside(&s, s.bo, q, &err) != 0); }
    CHECK(outside(&s, s.bo, "p21@partner.example", &err) == 0 && err == OCW_ERR_SEND_RATE_LIMITED && outside(&s, s.ana, "p21@partner.example", &err) != 0);
    /* They asked for no more: it is said here, and not sent. */
    sql("INSERT INTO email_recipients(address, stopped_at_ms) VALUES('p21@partner.example', 1);");
    settings("smtp", "on");
    uint64_t d = outside(&s, s.ana, "p21@partner.example", &err);
    CHECK(say(&s, s.ana, d, "hello?") == 0 && sql("SELECT COUNT(*) FROM email_outbox;") == 51);
    CHECK(strcmp(text("SELECT CAST(body AS TEXT) FROM messages ORDER BY id DESC LIMIT 1;"), "Not emailed: p21@partner.example takes no email from this workspace.") == 0);
    /* Switched off, or with no way to send. */
    settings("null", "off");
    CHECK(outside(&s, s.ana, "new@partner.example", &err) == 0 && err == OCW_ERR_FORBIDDEN);
    settings("none", "on");
    CHECK(outside(&s, s.ana, "new@partner.example", &err) == 0 && err == OCW_ERR_FORBIDDEN);
    CHECK(outside(&s, s.ana, "not an address", &err) == 0 && err == OCW_ERR_MALFORMED_FRAME);
    close_ws(&s);
}

int run_mail_in_tests(void) {
    char err[200];
    printf("test_mail_in: addresses and who may write to them, what is posted and refused, central's deliveries and the webhook's signature, the limits, conversations with people outside\n");
    if (oc_test_mkdtemp("mail_in", g_dir, sizeof g_dir) != 0) { printf("  FAIL test_mail_in: no directory of its own\n"); return failures + 1; }
    ocs_clock_hold(OC_TEST_MONO_MS, T0);
    test_signature();
    test_channel();
    test_senders();
    test_limits();
    test_answers();
    test_central();
    test_outside();
    ocs_clock_release();
    CHECK(ocd_config_load(err, sizeof err) == 0);
    oc_test_rmtree(g_dir);
    return failures;
}
