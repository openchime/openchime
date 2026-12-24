/* The mail account's sign-in (mailauth.h): the device grant and the browser's
 * sign-in against an authorization server this file plays, the token kept
 * sealed, and an access token made again as each runs out. */

#include "check.h"
#include "testenv.h"

#include "ocd/mailauth.h"
#include "ocs/clock.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

typedef struct { int status; const char *body; int n; char url[200], form[2000]; } server;
static int serve(void *ctx, const char *url, const char *form, char **body, char *err, size_t cap) {
    server *s = ctx;
    s->n++;
    snprintf(s->url, sizeof s->url, "%s", url);
    snprintf(s->form, sizeof s->form, "%s", form);
    if (!s->status) { snprintf(err, cap, "nobody answered"); return -1; }
    *body = strdup(s->body);
    return s->status;
}

static void test_device(void) {
    const ocd_mailauth_provider *p = ocd_mailauth_find("microsoft");
    server s = { 200, "{\"device_code\":\"dc\",\"user_code\":\"AB-12\",\"verification_uri\":\"https:\\/\\/microsoft.example\\/link\",\"interval\":5,\"expires_in\":900}", 0, "", "" };
    ocd_mailauth_grant g;
    char err[200] = "", *refresh = NULL;
    CHECK(p && !p->auth_url && ocd_mailauth_find("other") == NULL);
    CHECK(ocd_mailauth_begin(p, "client 1", serve, &s, &g, err, sizeof err) == 0);
    CHECK(strcmp(g.user_code, "AB-12") == 0 && strcmp(g.url, "https://microsoft.example/link") == 0 && g.interval_s == 5 && g.expires_s == 900);
    CHECK(strncmp(s.form, "client_id=client%201&scope=offline_access%20", 44) == 0);
    /* Not yet; slower; no answer at all; then yes. */
    s.status = 400; s.body = "{\"error\":\"authorization_pending\"}";
    CHECK(ocd_mailauth_poll(p, "c", "", serve, &s, &g, &refresh, err, sizeof err) == 0 && !refresh && !strstr(s.form, "client_secret"));
    s.body = "{\"error\":\"slow_down\"}";
    CHECK(ocd_mailauth_poll(p, "c", "", serve, &s, &g, &refresh, err, sizeof err) == 0 && g.interval_s == 10);
    s.status = 0;
    CHECK(ocd_mailauth_poll(p, "c", "", serve, &s, &g, &refresh, err, sizeof err) == 0);
    s.status = 200; s.body = "{\"access_token\":\"a\",\"refresh_token\":\"r-1\"}";
    CHECK(ocd_mailauth_poll(p, "c", "sh", serve, &s, &g, &refresh, err, sizeof err) == 1 && refresh && strcmp(refresh, "r-1") == 0 && strstr(s.form, "&client_secret=sh"));
    free(refresh);
    s.status = 400; s.body = "{\"error\":\"expired_token\"}";
    CHECK(ocd_mailauth_poll(p, "c", "", serve, &s, &g, &refresh, err, sizeof err) == -1 && strcmp(err, "expired_token") == 0);
}

static void test_browser(void) {
    const ocd_mailauth_provider *p = ocd_mailauth_find("google");
    server s = { 200, "{\"refresh_token\":\"r-2\"}", 0, "", "" };
    ocd_mailauth_ask a, b;
    char err[200] = "", back[400], *refresh = NULL;
    CHECK(p && p->auth_url && !p->device_url);
    CHECK(ocd_mailauth_ask_begin(p, "cid", &a, err, sizeof err) == 0 && ocd_mailauth_ask_begin(p, "cid", &b, err, sizeof err) == 0);
    CHECK(strcmp(a.state, b.state) != 0 && strcmp(a.verifier, b.verifier) != 0 && strlen(a.verifier) == 43);
    CHECK(strstr(a.url, "response_type=code&client_id=cid&") && strstr(a.url, "code_challenge_method=S256") && strstr(a.url, "access_type=offline") && !strstr(a.url, a.verifier));
    snprintf(back, sizeof back, "http://127.0.0.1:8085/?state=%s&code=4%%2Fabc&scope=x\n", a.state);
    CHECK(ocd_mailauth_ask_answer(p, "cid", "sh", serve, &s, &a, back, &refresh, err, sizeof err) == 1 && refresh && strcmp(refresh, "r-2") == 0);
    free(refresh);
    char want[80];
    snprintf(want, sizeof want, "&code_verifier=%s&", a.verifier);
    CHECK(strncmp(s.form, "grant_type=authorization_code&code=4%2Fabc&", 43) == 0 && strstr(s.form, want));
    /* Another sign-in's, a refusal, and something else pasted: nothing asked of the provider. */
    s.n = 0;
    CHECK(ocd_mailauth_ask_answer(p, "cid", "", serve, &s, &b, back, &refresh, err, sizeof err) == -1);
    CHECK(ocd_mailauth_ask_answer(p, "cid", "", serve, &s, &a, "http://127.0.0.1:8085/?error=access_denied", &refresh, err, sizeof err) == -1 && strcmp(err, "access_denied") == 0);
    CHECK(ocd_mailauth_ask_answer(p, "cid", "", serve, &s, &a, "hello", &refresh, err, sizeof err) == -1 && s.n == 0);
}

static void test_kept(void) {
    char dir[256], path[300], err[200] = "", tok[100];
    uint8_t key[32] = { 7 }, other[32] = { 8 };
    server s = { 200, "{\"access_token\":\"acc-1\",\"expires_in\":3600}", 0, "", "" };
    CHECK(oc_test_mkdtemp("mailauth", dir, sizeof dir) == 0);
    oc_test_path(path, sizeof path, dir, "account");
    CHECK(ocd_mailauth_open(path, key, "google", "cid", "", serve, &s, err, sizeof err) == NULL);
    CHECK(ocd_mailauth_save(path, key, "google", "cid", "refresh-token-1", err, sizeof err) == 0);
    struct stat st;
    char raw[300] = "";
    FILE *f = fopen(path, "rb");
    size_t n = f ? fread(raw, 1, sizeof raw - 1, f) : 0;
    if (f) fclose(f);
    CHECK(stat(path, &st) == 0 && (st.st_mode & 0777) == 0600 && n > 15 && memmem(raw, n, "refresh-token-1", 15) == NULL);
    /* Another key's, or another client's, does not open. */
    CHECK(ocd_mailauth_open(path, other, "google", "cid", "", serve, &s, err, sizeof err) == NULL);
    CHECK(ocd_mailauth_open(path, key, "google", "cid2", "", serve, &s, err, sizeof err) == NULL);
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    ocd_mailauth *a = ocd_mailauth_open(path, key, "google", "cid", "", serve, &s, err, sizeof err);
    CHECK(a != NULL);
    if (a) {
        CHECK(ocd_mailauth_token(a, tok, sizeof tok, err, sizeof err) == 0 && strcmp(tok, "acc-1") == 0 && s.n == 1 && strstr(s.form, "refresh_token=refresh-token-1"));
        ocs_clock_advance(3539000);
        CHECK(ocd_mailauth_token(a, tok, sizeof tok, err, sizeof err) == 0 && s.n == 1);
        /* A minute before it runs out: another, and the refresh token that came with it kept. */
        s.body = "{\"access_token\":\"acc-2\",\"expires_in\":3600,\"refresh_token\":\"refresh-token-2\"}";
        ocs_clock_advance(1000);
        CHECK(ocd_mailauth_token(a, tok, sizeof tok, err, sizeof err) == 0 && strcmp(tok, "acc-2") == 0 && s.n == 2);
        ocd_mailauth_close(a);
        a = ocd_mailauth_open(path, key, "google", "cid", "", serve, &s, err, sizeof err);
        CHECK(a && ocd_mailauth_token(a, tok, sizeof tok, err, sizeof err) == 0 && strstr(s.form, "refresh_token=refresh-token-2"));
        ocs_clock_advance(3600000);
        s.status = 400; s.body = "{\"error\":\"invalid_grant\"}";
        CHECK(a && ocd_mailauth_token(a, tok, sizeof tok, err, sizeof err) == -1 && strcmp(err, "invalid_grant") == 0);
        ocd_mailauth_close(a);
    }
    ocs_clock_release();
    oc_test_rmtree(dir);
}

int run_mailauth_tests(void) {
    printf("test_mailauth: the mail account's sign-in by device code and by browser, kept sealed, its access token refreshed\n");
    test_device();
    test_browser();
    test_kept();
    return failures;
}
