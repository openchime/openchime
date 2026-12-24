/* The key mail is encrypted to (mailkey.h) and the addresses it comes in at
 * (mailaddr.h). */

#include "check.h"
#include "testenv.h"
#include "ocd/mailaddr.h"
#include "ocd/mailkey.h"

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static char g_dir[256];

static void test_key(void) {
    char path[400], err[200] = "";
    ocd_mailkey k, again;
    struct stat st;
    oc_test_path(path, sizeof path, g_dir, "mail-receive.key");
    CHECK(ocd_mailkey_load(path, 1000, &k, err, sizeof err) == 0 && strlen(k.id) == 16 && k.made_ms == 1000 && !k.old_id[0]);
    CHECK(stat(path, &st) == 0 && (st.st_mode & 0777) == 0600);
    CHECK(ocd_mailkey_load(path, 2000, &again, err, sizeof err) == 0 && memcmp(&k, &again, sizeof k) == 0);
    /* Changed: the one before still opens what was sealed to it, until it is let go. */
    char first[17];
    uint8_t sk[32];
    snprintf(first, sizeof first, "%s", k.id);
    memcpy(sk, k.sk, 32);
    CHECK(ocd_mailkey_rotate(path, 3000, &k, err, sizeof err) == 0 && strcmp(k.id, first) != 0 && strcmp(k.old_id, first) == 0);
    const uint8_t *old = ocd_mailkey_find(&k, first);
    CHECK(old && memcmp(old, sk, 32) == 0 && ocd_mailkey_find(&k, k.id) == k.sk && !ocd_mailkey_find(&k, "0000000000000000") && !ocd_mailkey_find(&k, ""));
    CHECK(ocd_mailkey_load(path, 4000, &again, err, sizeof err) == 0 && strcmp(again.old_id, first) == 0 && again.made_ms == 3000);
    CHECK(ocd_mailkey_forget_old(path, &k, err, sizeof err) == 0 && !ocd_mailkey_find(&k, first));
    CHECK(ocd_mailkey_load(path, 4000, &again, err, sizeof err) == 0 && !again.old_id[0] && strcmp(again.id, k.id) == 0);
    /* A file that is no key is not written over. */
    FILE *f = fopen(path, "wb");
    if (f) { fputs("not a key", f); fclose(f); }
    CHECK(ocd_mailkey_load(path, 5000, &again, err, sizeof err) == -1 && err[0]);
}

static void test_addresses(void) {
    uint8_t key[32] = { 4 }, other[32] = { 5 }, n1[16] = { 1 }, n2[16] = { 2 }, h1[32], h2[32];
    char t1[27], t2[27], t3[27], a[300], found[27];
    ocd_mailaddr_set(key, "chime+{token}@example.com");
    CHECK(ocd_mailaddr_token(n1, t1) == 0 && ocd_mailaddr_token(n2, t2) == 0 && strlen(t1) == 26 && strcmp(t1, t2) != 0 && strspn(t1, "abcdefghijklmnopqrstuvwxyz234567") == 26);
    CHECK(ocd_mailaddr_write(t1, a, sizeof a) == 0 && strncmp(a, "chime+", 6) == 0 && strcmp(a + 32, "@example.com") == 0);
    CHECK(ocd_mailaddr_find(a, found) && strcmp(found, t1) == 0);
    /* Case is nothing to it; a local part without one, or one run into another word, has none. */
    for (char *p = a; *p; p++) if (*p >= 'a' && *p <= 'z') *p = (char)(*p - 32);
    CHECK(ocd_mailaddr_find(a, found) && strcmp(found, t1) == 0);
    ocd_mailaddr_hash(t1, h1);
    ocd_mailaddr_hash(found, h2);
    CHECK(memcmp(h1, h2, 32) == 0);
    snprintf(a, sizeof a, "%s@example.com", t1);
    CHECK(!ocd_mailaddr_find(a, found));
    snprintf(a, sizeof a, "x%s@example.com", t1);
    CHECK(!ocd_mailaddr_find(a, found) && !ocd_mailaddr_find("chime@example.com", found) && !ocd_mailaddr_find("", found) && !ocd_mailaddr_find("acme.aaaaaaaaaaaaaaaaaaaaaaaaa!@x.example", found));
    snprintf(a, sizeof a, "acme.%s@in.openchime.com", t1);
    CHECK(ocd_mailaddr_find(a, found) && strcmp(found, t1) == 0);
    /* Through central: the address as central assigns it, from its ready. */
    char cf[300], want[300];
    static const char READY[] = "{\"type\":\"ready\",\"mail_domain\":\"in.openchime.com\",\"mail_alias\":\"acme\"}";
    CHECK(ocd_mailaddr_central_format(READY, sizeof READY - 1, cf, sizeof cf) == 0 && !strcmp(cf, "acme.{token}@in.openchime.com"));
    ocd_mailaddr_set(NULL, cf);
    snprintf(want, sizeof want, "acme.%s@in.openchime.com", t1);
    CHECK(ocd_mailaddr_write(t1, a, sizeof a) == 0 && !strcmp(a, want) && ocd_mailaddr_find(a, found) && !strcmp(found, t1));
    static const char *const NOT[] = { "{\"type\":\"ready\"}", "{\"type\":\"ready\",\"mail_domain\":\"in.openchime.com\",\"mail_alias\":\"\"}",
                                       "{\"type\":\"ready\",\"mail_domain\":\"x\",\"mail_alias\":\"a@b\"}", "not json" };
    for (size_t i = 0; i < sizeof NOT / sizeof NOT[0]; i++) CHECK(ocd_mailaddr_central_format(NOT[i], strlen(NOT[i]), cf, sizeof cf) == -1 && !cf[0]);
    ocd_mailaddr_set(NULL, "chime+{token}@example.com");
    /* Another server's key makes another token of the same nonce. */
    ocd_mailaddr_set(other, NULL);
    CHECK(ocd_mailaddr_token(n1, t3) == 0 && strcmp(t1, t3) != 0);
    static const char *const GOOD[] = { "chime+{token}@example.com", "a.{token}@b.example", "in-{token}@b.example" };
    static const char *const BAD[] = { "", "chime@example.com", "{token}@example.com", "chime+{token}x@example.com", "chime{token}@example.com", "chime+{token}@", "a b+{token}@c.example" };
    for (size_t i = 0; i < sizeof GOOD / sizeof GOOD[0]; i++) CHECK(ocd_mailaddr_format_ok(GOOD[i]));
    for (size_t i = 0; i < sizeof BAD / sizeof BAD[0]; i++) CHECK(!ocd_mailaddr_format_ok(BAD[i]));
    ocd_mailaddr_set(NULL, "");
    CHECK(ocd_mailaddr_write(t1, a, sizeof a) == -1 && !a[0]);
}

int run_mailkey_tests(void) {
    printf("test_mailkey: the key mail is encrypted to, kept, changed and let go; the addresses it comes in at\n");
    if (oc_test_mkdtemp("mailkey", g_dir, sizeof g_dir) != 0) { printf("  FAIL test_mailkey: no directory of its own\n"); return failures + 1; }
    test_key();
    test_addresses();
    oc_test_rmtree(g_dir);
    return failures;
}
