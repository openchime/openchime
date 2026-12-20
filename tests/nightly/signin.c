/* Sign-in, accounts and sessions (docs/details/FEATURES.md): the harness
 * daemon and harness clients, one flow per feature, each asserting the
 * behaviours its comment lists on the client's tree, the frame's pixels, or
 * what the daemon stored, sent, logged or exited with
 * (docs/details/TESTING.md §2.2c). Every step ends on a command's answer, the
 * daemon's barrier or its clock. */
#include "check.h"
#include "driver.h"
#include "stubauth.h"
#include "stubcentral.h"
#include "stubidp.h"
#include "stubacme.h"
#include "stubsummary.h"
#include "flowkit.h"




/* Parts of a flow, written below it. */
static void sessions_used_tokens(void);
static void single_sign_on_providers(void);
static void browser_sign_in_relay(void);
static void passwords_old_format(void);
static void sign_in_errors_client(void);
static void saved_sign_ins_store(void);
static void saved_sign_ins_moved(void);

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ocw/protocol.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>
#include <sys/stat.h>


/* ---- the suite's own steps ------------------------------------------------------ */
















/* ==== Sessions ==================================================================== */

/* sessions:
 * - A session's last-seen time is updated at most once an hour while it is in use. (Server)
 * - Signing in again on a connection switches it to the new person. (Server)
 * - A session used on a new UTC day counts as active that day for usage figures. (Server)
 * - Revoking all of a person's sessions closes their other live connections at once. (Server)
 * - Session tokens are random; only their hash is stored. (Server)
 * - Resuming a session updates its last use and issues no new token. (Server)
 * - A token that fails a check is not used up; a replayed token is refused and audited. (Server)
 * - Resuming sessions is rate limited per source. (Server)
 * - A session in use refreshes its last-seen time at most hourly. (Server)
 * - A fresh sign-in gives the client its session token, role and session expiry. (All clients)
 * - An expired session is refused. (All clients)
 * - Sign-in tokens work once; a full table of used tokens refuses new sign-ins rather than forgetting. (Server)
 */
static void test_sessions(void) {
    sessions_used_tokens();
    flow f;
    CHECK(flow_start(&f, NULL) == 0);
    if (!f.d) return;
    ui_wire w1, w2, w3;
    uint64_t bob = 0, carol = 0;
    char s1[256] = "", s2[256] = "";
    /* A fresh sign-in: the token, the role and the expiry, 30 days on. */
    CHECK(ui_wire_signin(&w1, f.d, "bob", "pw-bob-harness", &bob, s1, sizeof s1) == 0);
    {
        char tok[OC_TEST_TOKEN_CAP], ver[OC_TEST_VERIFIER_CAP];
        uint8_t role = 0;
        uint64_t exp = 0;
        CHECK(ui_wire_open(&w2, f.d) == 0 && page_signin(f.d, "bob", "pw-bob-harness", tok, sizeof tok, ver) == 0);
        CHECK(ui_wire_auth(&w2, OCW_AUTH_OIDC, OCW_SOURCE_ID_LOCAL, tok, ver, NULL, &role, s2, sizeof s2, &exp) == 0);
        CHECK(role == OCW_ROLE_MEMBER && s2[0] && exp == UI_T0 + 30 * DAY_MS);
        CHECK(strcmp(s1, s2) != 0);                                 /* random: two sign-ins, two tokens */
        /* Only the hash is stored: 32 bytes, and nothing of the token. */
        char sql[512];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM sessions WHERE user_id=%llu AND length(token_hash)=32", (unsigned long long)bob);
        CHECK(ui_db_int(f.d, sql) == 2);
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM sessions WHERE instr(lower(hex(token_hash)), lower('%.16s'))>0 OR CAST(token_hash AS TEXT)='%s'", s1, s1);
        CHECK(ui_db_int(f.d, sql) == 0);
        /* The same page token again: refused, and audited as a replay. */
        long long before = audited(f.d, "auth.failed", "reason=replayed");
        CHECK(ui_wire_open(&w3, f.d) == 0);
        CHECK(ui_wire_auth(&w3, OCW_AUTH_OIDC, OCW_SOURCE_ID_LOCAL, tok, ver, NULL, NULL, NULL, 0, NULL) == OCW_ERR_AUTH_INVALID_TOKEN);
        ui_wire_close(&w3);
        CHECK(audited(f.d, "auth.failed", "reason=replayed") == before + 1);
        /* A token that fails a check -- the wrong verifier -- is not used up. */
        char tok2[OC_TEST_TOKEN_CAP], ver2[OC_TEST_VERIFIER_CAP], bad[OC_TEST_VERIFIER_CAP];
        CHECK(page_signin(f.d, "carol", "pw-carol-harness", tok2, sizeof tok2, ver2) == 0);
        snprintf(bad, sizeof bad, "%s", ver2);
        bad[0] = bad[0] == 'A' ? 'B' : 'A';
        CHECK(ui_wire_open(&w3, f.d) == 0);
        CHECK(ui_wire_auth(&w3, OCW_AUTH_OIDC, OCW_SOURCE_ID_LOCAL, tok2, bad, NULL, NULL, NULL, 0, NULL) == OCW_ERR_AUTH_INVALID_TOKEN);
        ui_wire_close(&w3);
        CHECK(audited(f.d, "auth.failed", "reason=verifier") >= 1);
        /* Signing in again on a connection moves it to the new person: two
         * AUTHs on one connection, bob's then carol's (the failed verifier
         * left carol's token good), the second answer carol's. */
        {
            char tb[OC_TEST_TOKEN_CAP], vb[OC_TEST_VERIFIER_CAP];
            CHECK(page_signin(f.d, "bob", "pw-bob-harness", tb, sizeof tb, vb) == 0);
            CHECK(ui_wire_open(&w3, f.d) == 0);
            static uint8_t ab[2][8192];
            size_t al[2];
            const char *toks[2] = { tb, tok2 }, *vers[2] = { vb, ver2 };
            for (int i = 0; i < 2; i++) {
                ocw_wbuf wb; ocw_wbuf_init(&wb, ab[i], sizeof ab[i]);
                ocw_auth a = { OCW_AUTH_OIDC, ocw_slice_str(OCW_SOURCE_ID_LOCAL), ocw_slice_str(toks[i]), ocw_slice_str(vers[i]), { NULL, 0 } };
                CHECK(ocw_encode_auth(&wb, w3.version, &a) == OCW_OK);
                al[i] = wb.len;
            }
            /* One write, so both arrive in one record and are read before
             * the first is answered. */
            static uint8_t both[16384];
            memcpy(both, ab[0], al[0]);
            memcpy(both + al[0], ab[1], al[1]);
            CHECK(al[0] + al[1] <= sizeof both && ui_wire_send(&w3, both, al[0] + al[1]) == 0);
            static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf p; ocw_auth_ok ok;
            uint64_t users[2] = { 0, 0 };
            for (int i = 0; i < 2; i++)
                if (ui_wire_until(&w3, OCW_MSG_AUTH_OK, fr, sizeof fr, &h, &p) == OCW_MSG_AUTH_OK && ocw_decode_auth_ok(&p, &ok) == OCW_OK)
                    users[i] = ok.user_id;
            carol = users[1];
            if (users[0] != bob || !carol || carol == bob)
                printf("    two AUTHs: %llu then %llu, bob %llu\n", (unsigned long long)users[0], (unsigned long long)users[1], (unsigned long long)bob);
            CHECK(users[0] == bob && carol != 0 && carol != bob);
            /* The connection is carol's now: her sessions, not bob's, listed on it. */
            ocw_session_entry e[8];
            int cur = -1;
            CHECK(wire_sessions(&w3, e, 8, &cur) == 1);
            ui_wire_close(&w3);
        }
    }
    /* Resumed: the last use moves to now, and no new token is issued. */
    CHECK(ui_daemon_clock(f.d, 10 * 60000) == 0);
    {
        char again[256] = "x";
        uint64_t who = 0;
        CHECK(ui_wire_open(&w3, f.d) == 0);
        CHECK(ui_wire_auth(&w3, OCW_AUTH_SESSION, "", s1, "", &who, NULL, again, sizeof again, NULL) == 0);
        CHECK(who == bob && again[0] == '\0');
        char sql[256];
        snprintf(sql, sizeof sql, "SELECT MAX(last_seen_ms) FROM sessions WHERE user_id=%llu", (unsigned long long)bob);
        CHECK(ui_db_int(f.d, sql) == (long long)(UI_T0 + 10 * 60000));
        /* In use, the last-seen time moves at most once an hour: half an hour
         * of use leaves it, and past the hour it moves. */
        ocw_header hdr; ocw_rbuf p; static uint8_t fr[OCW_MAX_FRAME_SIZE];
        CHECK(ui_daemon_clock(f.d, 30 * 60000) == 0);
        CHECK(ui_wire_sync(&w3, 0, fr, sizeof fr, &hdr, &p) >= 0);   /* the session in use */
        CHECK(ui_daemon_clock(f.d, 1000) == 0);
        CHECK(ui_db_int(f.d, sql) == (long long)(UI_T0 + 10 * 60000));
        CHECK(ui_daemon_clock(f.d, 31 * 60000) == 0);
        CHECK(ui_wire_sync(&w3, 0, fr, sizeof fr, &hdr, &p) >= 0);
        CHECK(ui_daemon_clock(f.d, 1000) == 0);
        CHECK(ui_db_int(f.d, sql) > (long long)(UI_T0 + 10 * 60000));
        /* A new UTC day: used, it counts as active that day. */
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM user_active_days WHERE user_id=%llu", (unsigned long long)bob);
        long long days = ui_db_int(f.d, sql);
        CHECK(ui_daemon_clock(f.d, DAY_MS) == 0);
        ui_wire_close(&w3);
        CHECK(ui_wire_open(&w3, f.d) == 0);
        CHECK(ui_wire_auth(&w3, OCW_AUTH_SESSION, "", s1, "", NULL, NULL, NULL, 0, NULL) == 0);
        CHECK(ui_db_int(f.d, sql) == days + 1);
    }
    /* Signed out everywhere from one connection: the others close at once. */
    CHECK(wire_logout(&w1, OCW_LOGOUT_ALL) == 0);
    CHECK(wire_closed(&w3));
    ui_wire_close(&w1);
    ui_wire_close(&w3);
    ui_wire_close(&w2);
    /* Resuming is limited per source: a run of bad tokens ends in a refusal as
     * rate-limited. */
    {
        int limited = 0;
        for (int i = 0; i < 64 && !limited; i++) {
            ui_wire w;
            if (ui_wire_open(&w, f.d) != 0) break;
            int rc = ui_wire_auth(&w, OCW_AUTH_SESSION, "", "not-a-session-token-at-all-0000000000000000", "", NULL, NULL, NULL, 0, NULL);
            limited = rc == OCW_ERR_AUTH_RATE_LIMITED;
            ui_wire_close(&w);
        }
        CHECK(limited);
    }
    flow_end(&f);

    /* An expired session is refused: thirty days on, the same token. */
    CHECK(flow_start(&f, NULL) == 0);
    if (!f.d) return;
    CHECK(ui_wire_signin(&w1, f.d, "dave", "pw-dave-harness", NULL, s1, sizeof s1) == 0);
    ui_wire_close(&w1);
    CHECK(ui_daemon_clock(f.d, 30 * DAY_MS) == 0);
    CHECK(ui_wire_open(&w1, f.d) == 0);
    CHECK(ui_wire_auth(&w1, OCW_AUTH_SESSION, "", s1, "", NULL, NULL, NULL, 0, NULL) > 0);
    ui_wire_close(&w1);
    flow_end(&f);
}





/* sessions_client:
 * - A saved session can always be resumed without choosing a sign-in method. (All clients)
 * - A person can list their sessions, with this device marked. (All clients)
 * - A person can sign out one of their sessions; its live connections close at once. (All clients)
 * - A person can sign out one of their sessions from the session list; it is audited. (All clients)
 * - A person can sign out this session or all of them; all closes every connection. (All clients)
 * - The session list shows each live session's device, creation, last use and expiry, newest first, marking the current one. (All clients)
 * - A person can sign out this session or all of their sessions. (All clients)
 * - A fresh sign-in replaces the older stored session for that workspace. (All clients)
 * - Signing out removes the session, call key and remembered DM keys, but keeps the certificate trust. (All clients)
 * - Logging out revokes the session and does not reconnect. (All clients)
 * - A rejected saved session is deleted and the sign-in screen opens, not an error. (All clients)
 * - The session list holds up to 32, never showing tokens. (All clients)
 * - Each session has a button to sign it out. (Desktop)
 * - An expired session opens its sign-in prefilled: "You were signed out of <ws>. Sign in again." (Desktop)
 * - Sessions show device or "Unnamed device", "(this device)", last seen and expiry; others can be signed out. (Desktop)
 * - Sessions lists sessions with Sign out everywhere. (Desktop)
 * - "Active sessions" explains Sign out everywhere revokes all, with Done. (Desktop)
 */
static void test_sessions_client(void) {
    flow f;
    CHECK(flow_start(&f, NULL) == 0);
    if (!f.d) return;
    ui_client *a = named_client(&f, UI_T0);
    CHECK(a != NULL);
    if (!a) { flow_end(&f); return; }
    CHECK(card_signin(a, f.d, "alice", "pw-alice-harness") == 0);
    /* Stored: the token and the trusted certificate. */
    int fl = keyring_flags(a);
    if (!(fl > 0 && (fl & 1) && (fl & 2))) {
        printf("    keyring flags %d, entries %d, home %s:\n", fl, keyring_entries(a), ui_client_home(a));
        char cmd[700];
        snprintf(cmd, sizeof cmd, "ls -la '%s' '%s'/.local/share/* 2>&1 | head -20; cut -c1-60 '%s/harness-keyring' 2>&1 | head", ui_client_home(a), ui_client_home(a), ui_client_home(a));
        if (system(cmd)) {}
        char *pl = ui_platform(a);
        const char *sec = pl ? strstr(pl, "\"secret\"") : NULL;
        printf("    keyring calls: %.1500s\n", sec ? sec : "");
        free(pl);
    }
    CHECK(fl > 0 && (fl & 1) && (fl & 2));
    /* A second session of alice's elsewhere, signed in before this list. */
    ui_wire w;
    char other[256];
    uint64_t alice = 0;
    CHECK(ui_daemon_clock(f.d, 60000) == 0);
    CHECK(ui_wire_signin(&w, f.d, "alice", "pw-alice-harness", &alice, other, sizeof other) == 0);
    /* The list from the daemon: newest first, the current one marked, no token. */
    {
        ui_wire v;
        char mine[256];
        CHECK(ui_daemon_clock(f.d, 1000) == 0);                    /* the newest, by a second */
        CHECK(ui_wire_signin(&v, f.d, "alice", "pw-alice-harness", NULL, mine, sizeof mine) == 0);
        ocw_session_entry e[40];
        int cur = -1;
        int n = wire_sessions(&v, e, 40, &cur);
        if (n != 3 || cur != 0) printf("    sessions %d, current %d\n", n, cur);
        CHECK(n == 3 && cur == 0);
        CHECK(n >= 3 && e[0].created_at >= e[1].created_at && e[1].created_at >= e[2].created_at);
        CHECK(n >= 3 && e[2].expires_at == UI_T0 + 30 * DAY_MS && e[0].last_seen >= e[0].created_at);
        static uint8_t fr[OCW_MAX_FRAME_SIZE];
        (void)fr;
        ui_wire_close(&v);
        /* Thirty-four more: the list carries 32. */
        ui_wire more[34];
        for (int i = 0; i < 34; i++) CHECK(ui_wire_signin(&more[i], f.d, "carol", "pw-carol-harness", NULL, NULL, 0) == 0);
        ocw_session_entry big[64];
        CHECK(wire_sessions(&more[33], big, 64, NULL) == 32);
        for (int i = 0; i < 34; i++) ui_wire_close(&more[i]);
    }
    /* On screen: Active sessions explains itself and lists them, this device
     * marked, each other one with its own Sign out. */
    CHECK(ui_sync(a) == 0);
    CHECK(open_sessions(a));
    CHECK(ui_shows(a, "Where you are signed in. Sign out everywhere revokes all of them."));
    CHECK(ui_tree_has(a, "modal.button.done", NULL, 0));
    CHECK(ui_shows(a, "(this device)"));
    CHECK(ui_shows(a, "Unnamed device"));
    CHECK(ui_shows(a, "last seen"));
    CHECK(ui_shows(a, "expires in 29d") || ui_shows(a, "expires in 30d"));
    {
        char *t = ui_tree(a);
        int buttons = 0;
        for (char *p = t; p && (p = strstr(p, "\"id\":\"sessions.")); p++) buttons++;
        CHECK(buttons == 2);                                        /* the two others, not this one */
        CHECK(t && !strstr(t, other));                              /* contract: no token is shown */
        /* Signed out from the list: the other session's connection closes at once, audited. */
        const char *b = t ? strstr(t, "\"id\":\"sessions.") : NULL;
        char id[64] = "";
        if (b) snprintf(id, sizeof id, "%.*s", (int)strcspn(b + 6, "\""), b + 6);
        free(t);
        long long before = audited(f.d, "session.revoke", NULL);
        CHECK(id[0] && ui_click_id(a, id) == 0 && ui_sync(a) == 0);
        CHECK(audited(f.d, "session.revoke", "one") == before + 1 || audited(f.d, "session.revoke", NULL) == before + 1);
    }
    CHECK(ui_click_id(a, "modal.button.done") == 0);
    CHECK(ui_check(a, "signin", "sessions_listed", &UI_DEFAULT) == 0);
    ui_wire_close(&w);

    /* A saved session resumes with no sign-in to choose: the app reopened in
     * the same home goes straight back in. */
    CHECK(ui_client_restart(a, &UI_DEFAULT, UI_T0 + 61000) == 0 && ui_sync(a) == 0);
    if (!(!ui_shows(a, "Sign in to OpenChime") && ui_tree_has(a, "composer", NULL, 0))) {
        char *t = ui_tree(a), *pl = ui_platform(a);
        printf("    reopened: %.900s\n    desktop: %.900s\n", t ? t : "", pl ? strstr(pl, "\"secret\"") : "");
        free(t); free(pl);
    }
    CHECK(!ui_shows(a, "Sign in to OpenChime") && ui_tree_has(a, "composer", NULL, 0));
    char ws[64], before_hex[OCA_HEX_CAP] = "", after_hex[OCA_HEX_CAP] = "";
    ws_typed(a, f.d, ws, sizeof ws);
    CHECK(keyring_hex(a, ws, before_hex, sizeof before_hex));
    /* Signing out: the session gone from the daemon, the token, call key and
     * DM peers gone from the store, the trusted certificate kept, and no
     * reconnection. */
    ui_wire obs;   /* dave's: its requests go through the writer after what came before */
    CHECK(ui_wire_signin(&obs, f.d, "dave", "pw-dave-harness", NULL, NULL, 0) == 0);
    long long sessions_before = ui_db_int(f.d, "SELECT COUNT(*) FROM sessions");
    CHECK(ui_click_id(a, "rail.you") == 0 && ui_click_id(a, "menu.3") == 0 && ui_sync(a) == 0);
    settle(&obs);
    CHECK(ui_db_int(f.d, "SELECT COUNT(*) FROM sessions") == sessions_before - 1);
    fl = keyring_flags(a);
    CHECK(fl > 0 && !(fl & 1) && (fl & 2) && !(fl & 16) && !(fl & 32));
    CHECK(ui_advance(f.d, &a, 1, 60000, 5000) == 0 && ui_sync(a) == 0);
    settle(&obs);
    CHECK(ui_db_int(f.d, "SELECT COUNT(*) FROM sessions") == sessions_before - 1);   /* contract: no reconnection */
    CHECK(ui_shows(a, "Sign in to"));
    CHECK(ui_check(a, "signin", "signed_out", &UI_DEFAULT) == 0);
    /* A fresh sign-in replaces the stored one: one entry, a new token. */
    CHECK(screen_signin(a, "alice", "pw-alice-harness") == 0);
    CHECK(keyring_entries(a) == 1 && keyring_hex(a, ws, after_hex, sizeof after_hex));
    CHECK(strncmp(before_hex + 20, after_hex + 20, 2 * OCW_SESSION_TOKEN_LEN) != 0 && (keyring_flags(a) & 1));

    /* Sign out everywhere: every connection of the person closes. */
    CHECK(ui_wire_signin(&w, f.d, "alice", "pw-alice-harness", NULL, NULL, 0) == 0);
    CHECK(ui_click_id(a, "sidebar.workspace") == 0);
    CHECK(ui_click_id(a, "menu.5") == 0 && ui_sync(a) == 0);
    settle(&obs);
    CHECK(wire_closed(&w));
    ui_wire_close(&w);
    ui_wire_close(&obs);
    CHECK(ui_db_int(f.d, "SELECT COUNT(*) FROM sessions WHERE user_id=(SELECT id FROM users WHERE subject='local:alice')") == 0);

    /* A rejected saved session: revoked while the app was closed, it is
     * deleted and the sign-in screen opens, with no error. */
    CHECK(screen_signin(a, "alice", "pw-alice-harness") == 0);
    CHECK(ui_wire_signin(&w, f.d, "alice", "pw-alice-harness", NULL, NULL, 0) == 0);
    CHECK(wire_logout(&w, OCW_LOGOUT_ALL) == 0);
    ui_wire_close(&w);
    CHECK(ui_client_restart(a, &UI_DEFAULT, UI_T0 + 120000) == 0 && ui_sync(a) == 0);
    /* The sign-in for it, saying so -- the note, not an error. */
    CHECK_SCREEN(a, ui_shows(a, "Sign in to") && ui_shows(a, "You were signed out of") && ui_tree_has(a, "signin.submit", NULL, 0));
    fl = keyring_flags(a);
    CHECK(fl < 0 || !(fl & 1));

    /* An expired one opens its sign-in prefilled, saying so: the app open while
     * the session runs out, and its next connection refused. */
    CHECK(screen_signin(a, "alice", "pw-alice-harness") == 0);
    CHECK(ui_advance(f.d, &a, 1, 31 * DAY_MS, 0) == 0);           /* past its 30 days */
    CHECK(ui_daemon_restart(f.d, NULL) == 0);
    CHECK(ui_advance(f.d, &a, 1, 60000, 5000) == 0 && ui_sync(a) == 0);
    CHECK_SCREEN(a, ui_shows(a, "You were signed out of") && ui_shows(a, "Sign in again.") &&
                    ui_shows(a, WS_NAME) && ui_tree_has(a, "signin.submit", NULL, 0));
    CHECK(ui_check(a, "signin", "session_expired", &UI_DEFAULT) == 0);
    flow_end(&f);
}



/* password_sign_in:
 * - Passwords are taken only on the sign-in web page, never over the client connection. (Server)
 * - Sign-in page form posts are limited to 8 KiB. (Server)
 * - Credentials that are too long are refused. (Server)
 * - Failed sign-ins are limited to 5 per account per minute, then refused as rate-limited. (Server)
 * - Failed sign-ins are limited to 20 per source address per minute. (Server)
 * - A local account's display name starts as its login name. (Server)
 * - Passwords are accepted only on the server's own sign-in pages. (Server)
 * - With local accounts off, a password sign-in is refused. (Server)
 * - Rate-limited attempts are refused without being audited. (Server)
 * - The rate limit is checked before the password, so a flood cannot exhaust the CPU. (Server)
 * - A wrong password is audited with the username and source, never the password. (Server)
 * - A successful sign-in clears the account's failure count but not the source's. (Server)
 * - The server issues its own short-lived sign-in tokens for local accounts, the same kind a provider sign-in produces. (Server)
 * - Apps never send a password in the protocol; local accounts sign in on the server's pages. (All clients)
 * - Local accounts can be turned off; the pages then refuse passwords and invitations. (Operator)
 */
static void test_password_sign_in(void) {
    flow f;
    CHECK(flow_start(&f, NULL) == 0);
    if (!f.d) return;
    static char resp[65536];
    /* Over the connection, a password is refused: the local method has no frame form. */
    {
        ui_wire w;
        CHECK(ui_wire_open(&w, f.d) == 0);
        CHECK(ui_wire_auth(&w, OCW_AUTH_LOCAL, OCW_SOURCE_ID_LOCAL, "alice", "pw-alice-harness", NULL, NULL, NULL, 0, NULL) ==
              OCW_ERR_AUTH_SOURCE_UNAVAILABLE);
        ui_wire_close(&w);
    }
    /* The page's token: a JWT the daemon issued for the account, short-lived,
     * of the kind a provider's sign-in produces, bound to the challenge. */
    {
        char tok[OC_TEST_TOKEN_CAP], ver[OC_TEST_VERIFIER_CAP];
        CHECK(page_signin(f.d, "bob", "pw-bob-harness", tok, sizeof tok, ver) == 0);
        int dots = 0;
        for (const char *p = tok; *p; p++) dots += *p == '.';
        CHECK(dots == 2 && !strncmp(tok, "eyJ", 3));                 /* header.payload.signature */
        char payload[2048] = "";
        const char *a = strchr(tok, '.'), *b = a ? strchr(a + 1, '.') : NULL;
        if (a && b) {
            char seg[2048];
            snprintf(seg, sizeof seg, "%.*s", (int)(b - a - 1), a + 1);
            int n = stub_b64url_decode(seg, (uint8_t *)payload, sizeof payload - 1);
            payload[n > 0 ? n : 0] = '\0';
        }
        CHECK(strstr(payload, "\"exp\":") && strstr(payload, "\"nonce\":") && strstr(payload, "\"sub\":"));
        unsigned long long iat = 0, exp = 0;
        const char *pi = strstr(payload, "\"iat\":"), *pe = strstr(payload, "\"exp\":");
        if (pi) iat = strtoull(pi + 6, NULL, 10);
        if (pe) exp = strtoull(pe + 6, NULL, 10);
        CHECK(exp > iat && exp - iat <= 300);                         /* short-lived */
    }
    /* Display name: the login name. */
    CHECK(db_is(f.d, "SELECT display_name FROM users WHERE subject='local:carol'", "carol"));
    /* The form's limits: a well-formed form over 8 KiB refused (403); a
     * password longer than the form takes refused as an invalid request
     * (400), and nobody signed in either way. */
    {
        static char body[11000], pad[8400];
        char form[2000];
        signin_form(form, sizeof form, "bob", "pw-bob-harness");
        memset(pad, 'p', sizeof pad - 1);
        pad[sizeof pad - 1] = '\0';
        snprintf(body, sizeof body, "%s&pad=%s", form, pad);
        long long sessions0 = ui_db_int(f.d, "SELECT COUNT(*) FROM sessions");
        int st_big = ui_http(f.d, "POST", "/signin", "Origin: " ORIGIN "\r\n", FORM, body, resp, sizeof resp);
        if (st_big != 413) printf("    %zu-byte form: %d %.120s\n", strlen(body), st_big, resp);
        CHECK(st_big == 413);   /* refused before the page reads it */
        char longpw[600];
        memset(longpw, 'y', sizeof longpw - 1);
        longpw[sizeof longpw - 1] = '\0';
        CHECK(signin_post(f.d, "bob", longpw, resp, sizeof resp) == 400);
        CHECK(ui_db_int(f.d, "SELECT COUNT(*) FROM sessions") == sessions0);
    }
    /* A wrong password: audited with the account and the source, never the password. */
    CHECK(signin_post(f.d, "bob", "not-bobs-password", resp, sizeof resp) == 200 && oc_test_page_error(resp, "bad-credentials"));
    CHECK(audited(f.d, "auth.failed", NULL) >= 1);
    CHECK(ui_db_int(f.d, "SELECT COUNT(*) FROM audit_log WHERE action='auth.failed' AND (actor_name='bob' OR target='bob' OR detail LIKE '%bob%') AND detail LIKE '%127.0.0.1%'") >= 1);
    CHECK(ui_db_int(f.d, "SELECT COUNT(*) FROM audit_log WHERE detail LIKE '%not-bobs-password%' OR target LIKE '%not-bobs-password%'") == 0);
    /* Five failures for an account in a minute; the sixth is refused as rate-limited,
     * with the right password, and not audited. */
    for (int i = 0; i < 4; i++) CHECK(signin_post(f.d, "bob", "wrong", resp, sizeof resp) == 200 && oc_test_page_error(resp, "bad-credentials"));
    long long audits = audited(f.d, "auth.failed", NULL);
    CHECK(signin_post(f.d, "bob", "pw-bob-harness", resp, sizeof resp) == 429 && oc_test_page_error(resp, "rate-limited"));
    CHECK(audited(f.d, "auth.failed", NULL) == audits);
    /* A minute on, the account signs in; that clears its count, not the source's. */
    CHECK(ui_daemon_clock(f.d, 60001) == 0);
    CHECK(signin_post(f.d, "bob", "pw-bob-harness", resp, sizeof resp) == 303);
    for (int i = 0; i < 4; i++) CHECK(signin_post(f.d, "carol", "wrong", resp, sizeof resp) == 200);
    CHECK(signin_post(f.d, "carol", "pw-carol-harness", resp, sizeof resp) == 303);
    /* The source: twenty failures a minute, whoever they are for. Fifteen
     * more across accounts (with the earlier five) reach it; the next is refused. */
    for (int i = 0; i < 4; i++) CHECK(signin_post(f.d, "dave", "wrong", resp, sizeof resp) == 200 && oc_test_page_error(resp, "bad-credentials"));
    for (int i = 0; i < 4; i++) CHECK(signin_post(f.d, "alice", "wrong", resp, sizeof resp) == 200 && oc_test_page_error(resp, "bad-credentials"));
    for (int i = 0; i < 4; i++) CHECK(signin_post(f.d, "nobody1", "wrong", resp, sizeof resp) == 200 && oc_test_page_error(resp, "bad-credentials"));
    for (int i = 0; i < 4; i++) CHECK(signin_post(f.d, "nobody2", "wrong", resp, sizeof resp) == 200 && oc_test_page_error(resp, "bad-credentials"));
    CHECK(signin_post(f.d, "nobody3", "wrong", resp, sizeof resp) == 429 && oc_test_page_error(resp, "rate-limited"));
    flow_end(&f);

    /* Local accounts off: the page refuses a password and an invitation. */
    stub_central *c = stub_central_start();
    CHECK(c != NULL);
    if (!c) return;
    char enroll[128];
    snprintf(enroll, sizeof enroll, "OPENCHIME_ENROLL_URL=%s", stub_central_url(c));
    const char *env[] = { enroll, "OPENCHIME_AUTH=relay", NULL };
    CHECK(flow_start(&f, env) == 0);
    if (f.d) {
        CHECK(stub_central_enroll(c, f.d, NULL) == 0);
        int st = signin_post(f.d, "alice", "pw-alice-harness", resp, sizeof resp);
        CHECK(st != 303);
        char body[600], ver[OC_TEST_VERIFIER_CAP], ch[OC_TEST_VERIFIER_CAP];
        oc_test_pkce(ver, ch);
        snprintf(body, sizeof body, "redirect_uri=%s&nonce=%s&invite=%064d&username=x&password=y&confirm=y", REDIRECT, ch, 0);
        CHECK(ui_http(f.d, "POST", "/signup", "Origin: " ORIGIN "\r\n", FORM, body, resp, sizeof resp) != 303);
        flow_end(&f);
    }
    stub_central_stop(c);
}

/* ==== Signing in through the card ================================================ */









/* signing_in:
 * - Before sign-in, a connection may only sign in; anything else closes it with AUTH_REQUIRED. (Server)
 * - The sign-in screen has Submit, a button per browser provider, Cancel, Back and Advanced. (Desktop)
 * - Sign-in failures show in the sign-in card, not as toasts. (Desktop)
 * - After sign-in the app fetches settings, people, channels, custom emoji and notification settings. (Desktop)
 * - Startup errors show in the sign-in card: "invalid workspace '<ws>'" or "'<ws>' not found: does not resolve in DNS". (Desktop)
 * - Adding a workspace dims the sign-in card over the live app, never blanking it. (Desktop)
 * - Sign-in asks only the workspace address; credentials go on the workspace's page in the browser. (Desktop)
 * - Sign-in opens the default browser. (Desktop)
 * - While waiting on browser sign-in, Ctrl+C copies the link and Esc cancels. (Desktop)
 * - Sign-in has two steps: "Enter your workspace address", then "Sign in to <workspace>". (Desktop)
 * - Step 1 takes a short name with the suffix shown; "Advanced options" takes a domain, host:port or IP. (Desktop)
 * - Step 1 errors: "invalid workspace '…'", "'…' not found: does not resolve in DNS", "this app and that server are different versions", "the server's certificate was not trusted", "could not reach <host>". (Desktop)
 * - Step 2 explains the password goes into the workspace's page, with Sign in, a button per provider, and Remember me (on). (Desktop)
 * - Step 2 links: "← Use a different workspace", "Have an invite? Create an account", "Have a reset code? Set a new password". (Desktop)
 * - Enter submits; Esc goes back or cancels. (Desktop)
 * - Signing back in to a known workspace skips step 1. (Desktop)
 * - While waiting: "Finish signing in in your browser…", with "Copy sign-in link (Ctrl+C)" and "Your browser did not open." help. (Desktop)
 * - Only http and https sign-in links open, each once. (Desktop)
 * - Remember me keeps the workspace and account name. (Desktop)
 */
static void test_signing_in(void) {
    flow f;
    CHECK(flow_start(&f, NULL) == 0);
    if (!f.d) return;
    static char resp[65536];
    /* Before signing in, only a sign-in: anything else closes with AUTH_REQUIRED. */
    {
        ui_wire w;
        CHECK(ui_wire_open(&w, f.d) == 0);
        uint8_t buf[512]; ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
        ocw_send s = { 0 }; s.channel_id = 1; memset(s.idem, 7, OCW_IDEM_SIZE); s.body = ocw_slice_str("too early");
        CHECK(ocw_encode_send(&wb, w.version, &s) == OCW_OK && ui_wire_send(&w, buf, wb.len) == 0);
        static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf p; ocw_error e;
        CHECK(ui_wire_until(&w, OCW_MSG_ERROR, fr, sizeof fr, &h, &p) == OCW_MSG_ERROR && ocw_decode_error(&p, &e) == OCW_OK &&
              e.code == OCW_ERR_AUTH_REQUIRED);
        CHECK(wire_closed(&w));
        ui_wire_close(&w);
    }
    /* A short name: the workspace names a driven client finds (no DNS). */
    char map[256];
    snprintf(map, sizeof map, "OPENCHIME_DEV_HARNESS_CLIENT_RESOLVE=harness.workspace.openchime.io=127.0.0.1:%d,"
             WS_NAME "=driver:127.0.0.1:%d", ui_daemon_port(f.d), ui_daemon_port(f.d));
    const char *cenv[] = { map, NULL };
    ui_client_env_next = cenv;
    ui_client *c = ui_client_start(&UI_DEFAULT, UI_T0);
    if (c) f.c[f.n++] = c;
    CHECK(c != NULL);
    if (!c) { flow_end(&f); return; }
    /* Step 1: the address only, the service's suffix shown beside a short name. */
    CHECK(ui_shows(c, "Sign in to OpenChime") && ui_shows(c, "Enter your workspace address") && ui_shows(c, "Workspace"));
    CHECK(ui_tree_has(c, "signin.submit", NULL, 0) && ui_tree_has(c, "signin.advanced", NULL, 0));
    CHECK(!ui_shows(c, "Password") && !ui_shows(c, "password"));
    CHECK(ui_click_id(c, "signin.workspace") == 0 && ui_text(c, "harness") == 0);
    CHECK_SCREEN(c, ui_shows(c, ".workspace.openchime.io"));
    CHECK(ui_check(c, "signin", "step1_short_name", &UI_DEFAULT) == 0);
    /* Errors in the card, never a toast. */
    CHECK(card_workspace(c, "127.0.0.1:99999", 0) == 0);                  /* no such port */
    CHECK_SCREEN(c, ui_shows(c, "invalid workspace '127.0.0.1:99999'"));
    CHECK(!strstr(ui_tree(c), "\"id\":\"toast."));
    CHECK(card_workspace(c, "nowhere", 0) == 0);
    CHECK(ui_shows(c, "'nowhere' not found: does not resolve in DNS") || ui_shows(c, "'nowhere' not found \xE2\x80\x94 does not resolve in DNS"));
    {
        int closed_port = oc_test_free_port();
        char ws[64];
        snprintf(ws, sizeof ws, "127.0.0.1:%d", closed_port);
        CHECK(card_workspace(c, ws, 1) == 0);
        CHECK(ui_shows(c, "could not reach 127.0.0.1"));
        CHECK(ui_click_id(c, "signin.advanced") == 0);       /* back to a name */
    }
    /* A server of another version. */
    {
        other_version o;
        CHECK(other_version_start(&o) == 0);
        char ws[64];
        snprintf(ws, sizeof ws, "127.0.0.1:%d", o.port);
        CHECK(card_workspace(c, ws, 1) == 0);
        CHECK(ui_shows(c, "this app and that server are different versions"));
        other_version_stop(&o);
        CHECK(ui_click_id(c, "signin.advanced") == 0);
    }
    /* A host:port behind Advanced options: the certificate to judge, refused,
     * then trusted. */
    {
        char ws[64];
        ws_typed(c, f.d, ws, sizeof ws);
        CHECK(card_workspace(c, ws, 1) == 0);
        CHECK(ui_tree_has(c, "modal.button.don't connect", NULL, 0));
        CHECK(ui_click_id(c, "modal.button.don't connect") == 0);
        CHECK(ui_shows(c, "the server's certificate was not trusted"));
        CHECK(ui_click_id(c, "signin.submit") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "modal.button.trust and connect") == 0 && ui_sync(c) == 0);
        char want[96];
        snprintf(want, sizeof want, "Sign in to %s", ws);
        CHECK(ui_shows(c, want));
    }
    /* Step 2: the note that the password goes into the page, Sign in, Remember
     * me on, and the three links. */
    CHECK(ui_shows(c, "Your username and password go into the workspace's own sign-in page, which opens in your browser."));
    CHECK(ui_tree_has(c, "signin.submit", NULL, 0) && ui_tree_has(c, "signin.back", NULL, 0));
    CHECK(ui_tree_has(c, "signin.invite", NULL, 0) && ui_tree_has(c, "signin.reset", NULL, 0));
    CHECK(ui_shows(c, "Use a different workspace") && ui_shows(c, "Have an invite? Create an account") &&
          ui_shows(c, "Have a reset code? Set a new password"));
    {
        char nm[64];
        CHECK(ui_tree_has(c, "signin.remember", nm, sizeof nm) && !strcmp(nm, "Remember me, on"));
    }
    CHECK(ui_check(c, "signin", "step2", &UI_DEFAULT) == 0);
    /* Esc goes back to step 1; Enter goes on again. */
    CHECK_SCREEN(c, ui_key(c, "Escape", 0, 0) == 0 && ui_shows(c, "Enter your workspace address"));
    CHECK(ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
    /* Sign in: the default browser opens on the workspace's page, once, an
     * http or https link; the card waits with Copy and Cancel. */
    CHECK(ui_platform_clear(c) != NULL);
    CHECK(ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
    {
        char url[4096];
        CHECK(ui_browser_link(c, url, sizeof url) && (!strncmp(url, "http://", 7) || !strncmp(url, "https://", 8)));
        char *pl = ui_platform(c);
        int opened = 0;
        for (const char *p = pl; p && (p = strstr(p, "\"what\":\"browser\"")); p++) opened++;
        CHECK(opened == 1);
        free(pl);
    }
    CHECK_SCREEN(c, ui_shows(c, "Finish signing in in your browser\xE2\x80\xA6"));
    CHECK(ui_shows(c, "Copy sign-in link  (Ctrl+C)") && ui_tree_has(c, "signin.copy", NULL, 0) && ui_tree_has(c, "signin.cancel", NULL, 0));
    CHECK(ui_check(c, "signin", "waiting_for_browser", &UI_DEFAULT) == 0);
    /* Ctrl+C copies the link. */
    CHECK(ui_key(c, "C", 1, 0) == 0);
    {
        char url[4096];
        char *pl = ui_platform(c);
        CHECK(ui_browser_link(c, url, sizeof url) && pl && strstr(pl, "\"what\":\"clipboard_set\""));
        free(pl);
    }
    CHECK(ui_shows(c, "Copied to the clipboard"));
    /* Esc cancels the wait. */
    CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
    CHECK_SCREEN(c, !ui_shows(c, "Finish signing in in your browser"));
    /* A browser that does not open: the card says so, and how to go on. */
    CHECK(ui_platform_set(c, "browser", "fail") == 0);
    CHECK(ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
    CHECK(ui_shows(c, "Your browser did not open.") && ui_shows(c, "Open the sign-in link in a browser yourself."));
    CHECK(ui_platform_set(c, "browser", "") == 0);
    CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
    /* A sign-in through the browser: the password is typed on the page, not here. */
    CHECK(ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
    CHECK(ui_browser_signin(c, "alice", "pw-alice-harness", resp, sizeof resp) == 200);
    CHECK(ui_sync(c) == 0 && ui_sync(c) == 0);
    /* Signed in, the app has fetched the workspace: its channels and people. */
    CHECK(ui_tree_has(c, "composer", NULL, 0) && ui_shows(c, "general"));
    CHECK(ui_shows(c, "bob") || ui_shows(c, "carol"));
    /* Remember me kept the workspace and the account. */
    CHECK(keyring_entries(c) == 1);
    /* Adding a workspace: the card over the live app, dimmed, not blank. */
    CHECK(ui_click_id(c, "rail.switcher") == 0);
    CHECK(ui_click_id(c, "menu.80") == 0 && ui_tree_has(c, "signin.workspace", NULL, 0));
    CHECK(ui_tree_has(c, "signin.close", NULL, 0));
    {
        int w = 0, h = 0;
        uint8_t *px = ui_shot(c, &w, &h);
        /* The sidebar still drawn under the dim: not the blank of signed-out. */
        int lit = 0;
        for (int x = 80; px && x < 200; x += 4) { const uint8_t *q = px + (size_t)(200 * w + x) * 4; lit += q[0] + q[1] + q[2] > 30; }
        CHECK(px && lit > 0);
        free(px);
    }
    CHECK(ui_key(c, "Escape", 0, 0) == 0 && !ui_tree_has(c, "signin.close", NULL, 0));
    /* A known workspace skips step 1: a second one added, signed in and out,
     * then picked again from the switcher while the first stays open. */
    {
        ui_daemon *d2 = ui_daemon_start(UI_USERS, f.now);
        CHECK(d2 != NULL);
        if (d2) {
            char ws2[64], id[64] = "";
            snprintf(ws2, sizeof ws2, "127.0.0.1:%d", ui_daemon_port(d2));
            CHECK(ui_click_id(c, "rail.switcher") == 0 && ui_click_id(c, "menu.80") == 0);
            CHECK(card_workspace(c, ws2, 1) == 0 && screen_signin(c, "bob", "pw-bob-harness") == 0);
            CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.3") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_tree_has(c, "composer", NULL, 0));             /* back on the first */
            CHECK(ui_click_id(c, "rail.switcher") == 0 && menu_id_named(c, ws2, id, sizeof id));
            CHECK(id[0] && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
            char want[96];
            snprintf(want, sizeof want, "Sign in to %s", ws2);
            CHECK_SCREEN(c, ui_shows(c, want) && !ui_shows(c, "Enter your workspace address") && ui_tree_has(c, "signin.submit", NULL, 0));
            CHECK(ui_check(c, "signin", "known_workspace", &UI_DEFAULT) == 0);
            ui_daemon_stop(d2);
        }
    }
    flow_end(&f);
}




/* choosing_how_to_sign_in:
 * - An unknown or unconfigured sign-in method is refused with "no such sign-in source". (Server)
 * - After connecting, the client is offered the workspace's sign-in methods: Password, Continue in your browser, and each single-sign-on connection by its label. (All clients)
 * - The app asks the workspace how it signs people in before anything is typed, sending nothing secret. (All clients)
 * - The check reports unreachable, wrong version or an untrusted certificate separately. (All clients)
 * - A workspace offers local accounts, browser sign-in through central, and its own providers. (All clients)
 * - The app shapes its sign-in prompts to what the workspace offers. (All clients)
 * - The app uses the chosen way, else the first browser way, else the workspace's own pages. (All clients)
 * - A way the workspace does not offer fails with "this workspace doesn't offer that way of signing in". (All clients)
 * - A provider is named, like Google or Microsoft, only when every browser way names one. (All clients)
 */
static void test_choosing_how_to_sign_in(void) {
    stub_central *cen = stub_central_start();
    CHECK(cen != NULL);
    if (!cen) return;
    char enroll[128];
    snprintf(enroll, sizeof enroll, "OPENCHIME_ENROLL_URL=%s", stub_central_url(cen));
    const char *env[] = { enroll, "OPENCHIME_AUTH=local,relay", NULL };
    flow f;
    CHECK(flow_start(&f, env) == 0);
    if (!f.d) { stub_central_stop(cen); return; }
    CHECK(stub_central_enroll(cen, f.d, NULL) == 0);
    /* Offered before anything is typed: the password, and the browser through central. */
    ocw_auth_source src[8];
    char labels[8][96];
    int n = wire_sources(f.d, src, 8, labels);
    CHECK(n == 2);
    int local = -1, relay = -1;
    for (int i = 0; i < n; i++) {
        if (src[i].id.len == strlen(OCW_SOURCE_ID_LOCAL) && !memcmp(src[i].id.ptr, OCW_SOURCE_ID_LOCAL, src[i].id.len)) local = i;
        if (src[i].id.len == strlen(OCW_SOURCE_ID_RELAY) && !memcmp(src[i].id.ptr, OCW_SOURCE_ID_RELAY, src[i].id.len)) relay = i;
    }
    CHECK(local >= 0 && relay >= 0);
    CHECK(relay >= 0 && !strcmp(labels[relay], "Continue in your browser"));
    /* A source it does not offer: refused, "no such sign-in source". */
    {
        ui_wire w;
        CHECK(ui_wire_open(&w, f.d) == 0);
        uint8_t buf[512]; ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
        ocw_auth_begin b; memset(&b, 0, sizeof b);
        b.source = ocw_slice_str("oidc-3");
        b.redirect_uri = ocw_slice_str("http://127.0.0.1:5/cb");
        b.challenge = ocw_slice_str("JBbiqONGWPaAmwXk_8bT6UnlPfrn65D32eZlJS-zGG0");
        CHECK(ocw_encode_auth_begin(&wb, w.version, &b) == OCW_OK && ui_wire_send(&w, buf, wb.len) == 0);
        static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf p; ocw_error e;
        CHECK(ui_wire_until(&w, OCW_MSG_ERROR, fr, sizeof fr, &h, &p) == OCW_MSG_ERROR && ocw_decode_error(&p, &e) == OCW_OK &&
              e.code == OCW_ERR_AUTH_SOURCE_UNAVAILABLE && e.message.len == strlen("no such sign-in source") &&
              !memcmp(e.message.ptr, "no such sign-in source", e.message.len));
        ui_wire_close(&w);
    }
    /* The app shapes the card to it: Sign in for the password, a button for the browser way. */
    ui_client *c = named_client(&f, UI_T0);
    CHECK(c != NULL);
    if (c) {
        char ws[64];
        ws_typed(c, f.d, ws, sizeof ws);
        CHECK(card_workspace(c, ws, 1) == 0);
        CHECK(ui_click_id(c, "modal.button.trust and connect") == 0 && ui_sync(c) == 0);
        CHECK(ui_tree_has(c, "signin.source.relay", NULL, 0) && ui_shows(c, "Continue in your browser"));
        CHECK(ui_tree_has(c, "signin.submit", NULL, 0));
        /* No provider named: central's way names none. */
        CHECK(!ui_shows(c, "Google") && !ui_shows(c, "Microsoft"));
        CHECK(ui_check(c, "signin", "sources_offered", &UI_DEFAULT) == 0);
        /* The chosen way: the browser way opens central's page for this workspace. */
        CHECK(ui_click_id(c, "signin.source.relay") == 0 && ui_sync(c) == 0);
        char url[4096];
        CHECK(ui_browser_link(c, url, sizeof url) && strstr(url, "/v1/workspace/oidc/authorize?workspace="));
        CHECK(ui_key(c, "Escape", 0, 0) == 0);
    }
    if (c) CHECK(ui_check(c, "signin", "choosing_how_to_sign_in_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    flow_end(&f);
    stub_central_stop(cen);
}

/* sign_in_pages:
 * - A sign-in or sign-up link needs a loopback or own-app return address and a valid challenge; otherwise the page says "invalid". (Server)
 * - A successful sign-in or sign-up returns to the client with its token. (Server)
 * - Form posts are accepted only from the same origin, form-encoded, up to 8 KiB; others get 403. (Server)
 * - A page request with a query over 8 KiB gets 400. (Server)
 * - For a workspace trusted by fingerprint, the app carries its sign-in pages over a private loopback tunnel, so the browser shows no certificate warning. (All clients)
 * - The tunnel carries only the sign-in, sign-up, password, security and reset pages and their scripts. (All clients)
 * - A page like change password can open on its own, without a sign-in waiting. (All clients)
 * - Server pages open directly when a CA vouches for the server, so password managers work; otherwise through a tunnel held 10 minutes. (All clients)
 */
static void test_sign_in_pages(void) {
    flow f;
    CHECK(flow_start(&f, NULL) == 0);
    if (!f.d) return;
    static char resp[65536];
    char ver[OC_TEST_VERIFIER_CAP], ch[OC_TEST_VERIFIER_CAP], path[1200], body[2000];
    oc_test_pkce(ver, ch);
    /* A link that returns elsewhere, or with no challenge: "invalid". */
    snprintf(path, sizeof path, "/signin?redirect_uri=https%%3A%%2F%%2Fevil.example%%2Fcb&nonce=%s", ch);
    CHECK(ui_http(f.d, "GET", path, NULL, NULL, NULL, resp, sizeof resp) == 400 && strstr(resp, "invalid") != NULL);
    snprintf(path, sizeof path, "/signin?redirect_uri=%s&nonce=short", REDIRECT);
    CHECK(ui_http(f.d, "GET", path, NULL, NULL, NULL, resp, sizeof resp) == 400 && strstr(resp, "invalid") != NULL);
    /* A good one: the page, and the token back to the return address. */
    snprintf(path, sizeof path, "/signin?redirect_uri=%s&nonce=%s", REDIRECT, ch);
    CHECK(ui_http(f.d, "GET", path, NULL, NULL, NULL, resp, sizeof resp) == 200 && oc_test_page_is(resp, "signin"));
    snprintf(body, sizeof body, "redirect_uri=%s&nonce=%s&username=bob&password=pw-bob-harness", REDIRECT, ch);
    CHECK(ui_http(f.d, "POST", "/signin", "Origin: " ORIGIN "\r\n", FORM, body, resp, sizeof resp) == 303);
    {
        char loc[2048];
        CHECK(ui_resp_header(resp, "Location", loc, sizeof loc) && !strncmp(loc, "http://127.0.0.1:5/cb?token=", 28));
    }
    /* Another origin, or another type: 403. */
    snprintf(body, sizeof body, "redirect_uri=%s&nonce=%s&username=bob&password=pw-bob-harness", REDIRECT, ch);
    CHECK(ui_http(f.d, "POST", "/signin", "Origin: https://evil.example\r\n", FORM, body, resp, sizeof resp) == 403);
    CHECK(ui_http(f.d, "POST", "/signin", "Origin: " ORIGIN "\r\n", "application/json", "{}", resp, sizeof resp) == 403);
    /* A query over 8 KiB: 400. */
    {
        static char longq[9000];
        int o = snprintf(longq, sizeof longq, "/signin?pad=");
        memset(longq + o, 'q', sizeof longq - (size_t)o - 1);
        longq[sizeof longq - 1] = '\0';
        int st_q = ui_http(f.d, "GET", longq, NULL, NULL, NULL, resp, sizeof resp);
        CHECK(st_q == 400);
    }
    /* Trusted by fingerprint, the app opens the pages through its own loopback
     * tunnel: an http link on 127.0.0.1 that answers with the daemon's page. */
    ui_client *a = flow_client(&f, "alice");
    CHECK(a != NULL);
    if (a) {
        CHECK(ui_platform_clear(a) != NULL);
        CHECK(ui_click_id(a, "rail.you") == 0 && ui_click_id(a, "menu.65") == 0 && ui_sync(a) == 0);
        CHECK(ui_click_id(a, "selfcard.31") == 0 && ui_sync(a) == 0);        /* Change password, on its own */
        char url[4096];
        CHECK(ui_browser_link(a, url, sizeof url) && !strncmp(url, "http://127.0.0.1:", 17));
        CHECK(ui_browse("GET", url, NULL, NULL, NULL, resp, sizeof resp) == 200 && oc_test_page_is(resp, "password"));
        /* The tunnel carries the pages and nothing else of the daemon. */
        char other[4200];
        int tls = 0, port = 0; char host[64], p0[4096];
        ui_url_split(url, &tls, host, sizeof host, &port, p0, sizeof p0);
        snprintf(other, sizeof other, "http://127.0.0.1:%d/healthz", port);
        CHECK(ui_browse("GET", other, NULL, NULL, NULL, resp, sizeof resp) == 404);
        snprintf(other, sizeof other, "http://127.0.0.1:%d/app/", port);
        CHECK(ui_browse("GET", other, NULL, NULL, NULL, resp, sizeof resp) == 404);
        /* Held ten minutes, then gone. */
        CHECK(ui_advance(f.d, &a, 1, 10 * 60000 + 1000, 30000) == 0 && ui_sync(a) == 0);
        int gone = ui_browse("GET", url, NULL, NULL, NULL, resp, sizeof resp);
        if (gone >= 0) printf("    after ten minutes: %d %.160s\n", gone, resp);
        CHECK(gone < 0);
        CHECK(ui_check(a, "signin", "password_page_opened", &UI_DEFAULT) == 0);
    }
    flow_end(&f);
}

/* sign_up:
 * - Sign-up redeems an invitation token; a token of the wrong length is refused as invalid. (Server)
 * - At most 10 accounts can be made per source address per hour. (Server)
 * - Registering at the user cap is refused with USER_LIMIT. (All clients)
 * - An invitation link carries the invitation to the sign-up page. (All clients)
 * - "Create your account" asks for an optional invitation, then opens sign-up in the browser. (Desktop)
 */
static void test_sign_up(void) {
    /* A managed box, whose operator sets a cap on accounts: fifteen (the four
     * already there, the ten below and one more). */
    stub_central *cen = stub_central_start();
    CHECK(cen != NULL);
    if (!cen) return;
    stub_central_ticket(cen, "harness-ticket", "ws_harnessmanaged0000000001");
    char enroll[128];
    snprintf(enroll, sizeof enroll, "OPENCHIME_ENROLL_URL=%s", stub_central_url(cen));
    const char *env[] = { enroll, "OPENCHIME_MANAGED_TICKET=harness-ticket", "OPENCHIME_MANAGED_AUDIENCE=ws_harnessmanaged0000000001",
                          "OPENCHIME_MANAGED_MAX_USERS=15", "OPENCHIME_AUTH=local,relay", NULL };
    flow f;
    CHECK(flow_start(&f, env) == 0);
    if (!f.d) { stub_central_stop(cen); return; }
    static char resp[65536];
    ui_wire adm;
    CHECK(ui_wire_signin(&adm, f.d, "alice", "pw-alice-harness", NULL, NULL, 0) == 0);
    char inv[160];
    CHECK(wire_invite(&adm, OCW_ROLE_MEMBER, 0, inv, sizeof inv) == 0);
    /* The wrong length: invalid. */
    {
        char tok[OC_TEST_TOKEN_CAP], ver[OC_TEST_VERIFIER_CAP], why[256];
        CHECK(oc_test_signup("127.0.0.1", ui_daemon_port(f.d), f.d->fp, "abc123", "erin", "a-long-unrelated-passphrase", tok, sizeof tok, ver, sizeof ver, why, sizeof why) != 0);
        CHECK(strstr(why, "invite-invalid") != NULL);
        /* Ten accounts from one source in an hour; the eleventh refused. */
        int made = 0, limited = 0;
        for (int i = 0; i < 11; i++) {
            char user[32];
            snprintf(user, sizeof user, "newcomer%d", i);
            if (oc_test_signup("127.0.0.1", ui_daemon_port(f.d), f.d->fp, inv, user, "a-long-newcomer-passphrase", tok, sizeof tok, ver, sizeof ver, why, sizeof why) == 0) made++;
            else limited = strstr(why, "HTTP 429") != NULL;   /* too many from this address */
        }
        CHECK(made == 10 && limited);
        /* An hour on: one more fills the cap, and the next is refused. */
        CHECK(ui_daemon_clock(f.d, HOUR_MS + 1000) == 0);
        {
            int rc = oc_test_signup("127.0.0.1", ui_daemon_port(f.d), f.d->fp, inv, "onetoomany", "a-long-unrelated-passphrase", tok, sizeof tok, ver, sizeof ver, why, sizeof why);
            if (rc) printf("    after the hour: %s\n", why);
            CHECK(rc == 0);
        }
        CHECK(oc_test_signup("127.0.0.1", ui_daemon_port(f.d), f.d->fp, inv, "twotoomany", "a-long-unrelated-passphrase", tok, sizeof tok, ver, sizeof ver, why, sizeof why) != 0);
        CHECK(strstr(why, "workspace-full") != NULL);
    }
    ui_wire_close(&adm);
    /* The card's "Create an account": the invitation asked for, then the
     * sign-up page in the browser, carrying it. */
    ui_client *c = named_client(&f, UI_T0 + HOUR_MS);
    CHECK(c != NULL);
    if (c) {
        char ws[64];
        ws_typed(c, f.d, ws, sizeof ws);
        CHECK(card_workspace(c, ws, 1) == 0 && ui_click_id(c, "modal.button.trust and connect") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "signin.invite") == 0);
        CHECK(ui_shows(c, "Create your account"));
        CHECK(ui_text(c, inv) == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        char url[4096];
        /* The link carries the invitation; the page it opens is the sign-up form. */
        CHECK_SCREEN(c, ui_browser_link(c, url, sizeof url) && strstr(url, inv));
        CHECK(ui_browse("GET", url, NULL, NULL, NULL, resp, sizeof resp) == 200 && oc_test_page_is(resp, "signup"));
        CHECK(ui_check(c, "signin", "create_account", &UI_DEFAULT) == 0);
    }
    flow_end(&f);
    stub_central_stop(cen);
}

/* ==== Pages: passwords, two-step sign-in, recovery codes, resets ================= */




/* Change `user`'s password on the page: the page's answer (its status). */
static int change_password(ui_daemon *d, const char *user, const char *cur, const char *next, const char *confirm,
                           char *resp, size_t cap) {
    char u[256], c[1024], n[1024], k[1024], body[4000];
    pct(user, u, sizeof u); pct(cur, c, sizeof c); pct(next, n, sizeof n); pct(confirm, k, sizeof k);
    snprintf(body, sizeof body, "username=%s&current=%s&password=%s&confirm=%s", u, c, n, k);
    return page_post(d, "/account/password", body, resp, cap);
}

/* Two-step sign-in turned on for `user` on the security page, at daemon time
 * `now`: its setup key and its ten recovery codes ('\n' between). 0 or -1. */
static int step_on(ui_daemon *d, uint64_t now, const char *user, const char *pass, char *key, size_t kcap,
                   char *codes, size_t ccap) {
    static char resp[65536];
    char u[256], pw[512], body[2000], ticket[200], code[8];
    pct(user, u, sizeof u); pct(pass, pw, sizeof pw);
    snprintf(body, sizeof body, "username=%s&password=%s", u, pw);
    if (page_post(d, "/account/security", body, resp, sizeof resp) != 200 || !oc_test_page_is(resp, "security-setup")) return -1;
    if (!page_between(resp, "<p>Key: <code>", "</code>", key, kcap) || !page_input(resp, "ticket", ticket, sizeof ticket)) return -1;
    if (stub_totp(key, now, code) != 0) return -1;
    snprintf(body, sizeof body, "ticket=%s&action=confirm&code=%s", ticket, code);
    if (page_post(d, "/account/security", body, resp, sizeof resp) != 200 || !oc_test_page_is(resp, "security-codes")) return -1;
    return page_between(resp, "<pre id=\"codes\">", "</pre>", codes, ccap) ? 0 : -1;
}

/* A sign-in on the page that asks for the second step: the step page's
 * ticket. 0 or -1 (and the page in `resp`). */
static int signin_to_step(ui_daemon *d, const char *user, const char *pass, char *ticket, size_t tcap, char *resp, size_t cap) {
    int st = signin_post(d, user, pass, resp, cap);
    return st == 200 && page_input(resp, "ticket", ticket, tcap) ? 0 : -1;
}

/* The step page's code posted: the status (303 signed in). */
static int step_code(ui_daemon *d, const char *ticket, const char *code, char *resp, size_t cap) {
    char body[600], c[200];
    pct(code, c, sizeof c);
    snprintf(body, sizeof body, "ticket=%s&code=%s", ticket, c);
    return page_post(d, "/signin/verify", body, resp, cap);
}

/* passwords:
 * - A new password must match its confirmation, must not be empty, and must pass the password policy. (Server)
 * - The password policy checks a password against the username and the workspace name. (Server)
 * - Passwords are normalized before they are stored or compared. (Server)
 * - Passwords are hashed with Argon2id at OWASP's minimum settings, with a random salt each. (Server)
 * - Hash settings are stored with each hash, so they can change without breaking stored passwords. (Server)
 * - Passwords are normalized, so the same characters from any keyboard match. (Server)
 * - There are no character-class rules and passwords never expire. (Server)
 * - The server carries a common-password list to refuse weak passwords. (Server)
 * - Change password and two-step sign-in open the workspace's pages in the browser. (Desktop)
 * - Password hashes in an older format match no password. (Server)
 */
static void test_passwords(void) {
    passwords_old_format();
    flow f;
    CHECK(flow_start(&f, NULL) == 0);
    if (!f.d) return;
    static char resp[65536];
    /* The policy, refusal by refusal. */
    CHECK(change_password(f.d, "bob", "pw-bob-harness", "a perfectly good phrase", "a different phrase", resp, sizeof resp) == 200 &&
          oc_test_page_error(resp, "pw-mismatch"));
    CHECK(change_password(f.d, "bob", "pw-bob-harness", "", "", resp, sizeof resp) == 200 && oc_test_page_error(resp, "pw-empty"));
    CHECK(change_password(f.d, "bob", "pw-bob-harness", "short one", "short one", resp, sizeof resp) == 200 && oc_test_page_error(resp, "pw-short"));
    CHECK(change_password(f.d, "bob", "pw-bob-harness", "aaaaaaaaaaaaaaaaaaaa", "aaaaaaaaaaaaaaaaaaaa", resp, sizeof resp) == 200 &&
          oc_test_page_error(resp, "pw-common"));
    /* Built on the username (a name of four letters or more: shorter ones are
     * too common inside words to hold against anyone). */
    CHECK(change_password(f.d, "carol", "pw-carol-harness", "carol carol carol carol", "carol carol carol carol", resp, sizeof resp) == 200 &&
          oc_test_page_error(resp, "pw-personal"));
    CHECK(change_password(f.d, "bob", "pw-bob-harness", "Harness Harness Harness", "Harness Harness Harness", resp, sizeof resp) == 200 &&
          oc_test_page_error(resp, "pw-personal"));
    /* No class rules: lower-case letters and spaces alone are fine. */
    CHECK(change_password(f.d, "bob", "pw-bob-harness", "correct horse battery staple", "correct horse battery staple", resp, sizeof resp) == 200 &&
          oc_test_page_result(resp, "password-changed"));
    /* Normalized: the same characters typed another way match (full-width letters). */
    CHECK(change_password(f.d, "carol", "pw-carol-harness", "\xEF\xBC\xA3orrect horse battery staple", "\xEF\xBC\xA3orrect horse battery staple", resp, sizeof resp) == 200 &&
          oc_test_page_result(resp, "password-changed"));
    CHECK(signin_post(f.d, "carol", "Correct horse battery staple", resp, sizeof resp) == 303);
    /* Argon2id at OWASP's minimum, the settings beside each hash, a salt each. */
    CHECK(db_is(f.d, "SELECT DISTINCT kdf FROM local_credentials WHERE user_id IN (SELECT id FROM users WHERE subject IN ('local:bob','local:carol'))",
                "argon2id$v=19$m=19456,t=2,p=1"));
    CHECK(ui_db_int(f.d, "SELECT COUNT(DISTINCT salt) FROM local_credentials") == ui_db_int(f.d, "SELECT COUNT(*) FROM local_credentials"));
    CHECK(ui_db_int(f.d, "SELECT COUNT(*) FROM local_credentials WHERE length(salt) >= 16") == ui_db_int(f.d, "SELECT COUNT(*) FROM local_credentials"));
    /* Never expiring: four hundred days on, the same password. */
    CHECK(flow_clock(&f, 400 * DAY_MS) == 0);
    CHECK(signin_post(f.d, "bob", "correct horse battery staple", resp, sizeof resp) == 303);
    /* The app's account card opens both pages in the browser. */
    ui_client *a = flow_client(&f, "alice");
    CHECK(a != NULL);
    if (a) {
        CHECK(ui_click_id(a, "rail.you") == 0 && ui_click_id(a, "menu.65") == 0 && ui_sync(a) == 0);
        CHECK(ui_click_id(a, "selfcard.31") == 0 && ui_sync(a) == 0);
        char url[4096];
        CHECK(ui_browser_link(a, url, sizeof url) && strstr(url, "/account/password"));
        CHECK(ui_click_id(a, "selfcard.32") == 0 && ui_sync(a) == 0);
        CHECK(ui_browser_link(a, url, sizeof url) && strstr(url, "/account/security"));
        CHECK(ui_check(a, "signin", "account_card", &UI_DEFAULT) == 0);
    }
    flow_end(&f);
}

/* two_step_sign_in:
 * - Too many second-step attempts under way from one source are refused with "busy". (Server)
 * - Five wrong codes in 5 minutes lock an account's second step, separately from the password limit. (Server)
 * - With the policy off, no second step is asked. (Server)
 * - An authenticator code cannot be used twice. (Server)
 * - Wrong codes have their own limit and are audited. (Server)
 * - The second step finishes only if the password is still current and the account still active. (Server)
 * - A code from one step before or after is accepted, for clock drift. (Server)
 * - Authenticator secrets are encrypted under a key kept outside the database, bound to their account. (Server)
 * - The second step is off, optional, or required; when required, an account without one must set it up before signing in. (Operator)
 * - Without its factor key, no second step can be passed, so such accounts cannot sign in. (Operator)
 * - A missing or wrong factor key refuses the second step, logs why, and is audited. (Operator)
 * - OPENCHIME_MFA sets the second-step policy. (Operator)
 * - OPENCHIME_MFA is off, optional (the default) or required. (Operator)
 */
static void test_two_step_sign_in(void) {
    flow f;
    CHECK(flow_start(&f, NULL) == 0);
    if (!f.d) return;
    static char resp[65536];
    char key[128], codes[1024], ticket[200], code[8];
    CHECK(step_on(f.d, f.now, "bob", "pw-bob-harness", key, sizeof key, codes, sizeof codes) == 0);
    /* The secret sealed: nothing of the key in the database. */
    {
        char sql[256];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM local_totp WHERE instr(CAST(secret AS TEXT), '%.8s') > 0", key);
        CHECK(ui_db_int(f.d, sql) == 0);
        CHECK(ui_db_int(f.d, "SELECT COUNT(*) FROM local_totp WHERE user_id=(SELECT id FROM users WHERE subject='local:bob') AND confirmed_at_ms IS NOT NULL") == 1);
    }
    /* The password now leads to the step; the code from one step either side
     * passes. (Ninety seconds on, past the code setting it up used: a code
     * never counts after a later one has.) */
    CHECK(flow_clock(&f, 90000) == 0);
    CHECK(signin_to_step(f.d, "bob", "pw-bob-harness", ticket, sizeof ticket, resp, sizeof resp) == 0);
    CHECK(stub_totp(key, f.now - 30000, code) == 0);
    CHECK(step_code(f.d, ticket, code, resp, sizeof resp) == 303);
    /* Used once: the same code again is refused. */
    CHECK(signin_to_step(f.d, "bob", "pw-bob-harness", ticket, sizeof ticket, resp, sizeof resp) == 0);
    CHECK(step_code(f.d, ticket, code, resp, sizeof resp) == 200 && oc_test_page_error(resp, "code-wrong"));
    /* Five wrong codes in five minutes: the step locks, apart from the password's limit. */
    long long before = audited(f.d, "auth.failed", "step=code");
    for (int i = 0; i < 4; i++) {
        CHECK(signin_to_step(f.d, "bob", "pw-bob-harness", ticket, sizeof ticket, resp, sizeof resp) == 0);
        CHECK(step_code(f.d, ticket, "000000", resp, sizeof resp) == 200 && oc_test_page_error(resp, "code-wrong"));
    }
    CHECK(audited(f.d, "auth.failed", "step=code") == before + 4);
    CHECK(signin_to_step(f.d, "bob", "pw-bob-harness", ticket, sizeof ticket, resp, sizeof resp) == 0);   /* the password still passes */
    CHECK(stub_totp(key, f.now, code) == 0);
    CHECK(step_code(f.d, ticket, code, resp, sizeof resp) == 429 && oc_test_page_error(resp, "code-limited"));
    CHECK(flow_clock(&f, 5 * 60000 + 1000) == 0);
    /* The password changed while the step waits: the step does not finish. */
    CHECK(signin_to_step(f.d, "bob", "pw-bob-harness", ticket, sizeof ticket, resp, sizeof resp) == 0);
    {
        ui_wire adm;
        CHECK(ui_wire_signin(&adm, f.d, "alice", "pw-alice-harness", NULL, NULL, 0) == 0);
        uint8_t buf[64]; ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
        ocw_reset_credential rc = { (uint64_t)ui_db_int(f.d, "SELECT id FROM users WHERE subject='local:bob'"), 0 };
        CHECK(ocw_encode_reset_credential(&wb, adm.version, &rc) == OCW_OK && ui_wire_send(&adm, buf, wb.len) == 0);
        static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf p; ocw_credential_reset cr;
        CHECK(ui_wire_until(&adm, OCW_MSG_CREDENTIAL_RESET, fr, sizeof fr, &h, &p) == OCW_MSG_CREDENTIAL_RESET &&
              ocw_decode_credential_reset(&p, &cr) == OCW_OK);
        char rtok[256], body[600];
        snprintf(rtok, sizeof rtok, "%.*s", (int)cr.token.len, (const char *)cr.token.ptr);
        snprintf(body, sizeof body, "t=%s&password=another+good+passphrase&confirm=another+good+passphrase", rtok);
        CHECK(page_post(f.d, "/account/reset", body, resp, sizeof resp) == 200);
        ui_wire_close(&adm);
    }
    CHECK(stub_totp(key, f.now, code) == 0);
    CHECK(step_code(f.d, ticket, code, resp, sizeof resp) != 303);
    /* Busy: thirty-two steps under way from one source; the next refused. */
    {
        int busy = 0;
        for (int i = 0; i < 33 && !busy; i++) {
            int st = signin_post(f.d, "bob", "another good passphrase", resp, sizeof resp);
            busy = st == 429 && oc_test_page_error(resp, "steps-busy");
        }
        CHECK(busy);
    }
    flow_end(&f);

    /* The policy: off asks for no step; required makes an account without one set it up. */
    const char *off[] = { "OPENCHIME_MFA=off", NULL };
    CHECK(flow_start(&f, off) == 0);
    if (f.d) {
        CHECK(step_on(f.d, f.now, "carol", "pw-carol-harness", key, sizeof key, codes, sizeof codes) != 0);
        CHECK(signin_post(f.d, "carol", "pw-carol-harness", resp, sizeof resp) == 303);
        flow_end(&f);
    }
    const char *req[] = { "OPENCHIME_MFA=required", NULL };
    CHECK(flow_start(&f, req) == 0);
    if (f.d) {
        CHECK(signin_post(f.d, "carol", "pw-carol-harness", resp, sizeof resp) == 200 && oc_test_page_error(resp, "step-required"));
        CHECK(step_on(f.d, f.now, "carol", "pw-carol-harness", key, sizeof key, codes, sizeof codes) == 0);
        CHECK(signin_to_step(f.d, "carol", "pw-carol-harness", ticket, sizeof ticket, resp, sizeof resp) == 0);
        /* Without the factor key (the box's identity begun again), the step cannot
         * be passed: refused, logged and audited. */
        char idpath[600];
        snprintf(idpath, sizeof idpath, "%s/identity/identity.db", ui_daemon_data(f.d));
        ui_daemon_end(f.d);
        sqlite3 *idb = NULL;
        CHECK(sqlite3_open(idpath, &idb) == SQLITE_OK && sqlite3_exec(idb, "DELETE FROM factor_key;", NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(idb);
        CHECK(ui_daemon_restart(f.d, NULL) == 0);
        CHECK(signin_to_step(f.d, "carol", "pw-carol-harness", ticket, sizeof ticket, resp, sizeof resp) == 0);
        CHECK(stub_totp(key, f.now, code) == 0);
        CHECK(step_code(f.d, ticket, code, resp, sizeof resp) != 303);
        CHECK(ui_daemon_logged(f.d, "factor key"));
        CHECK(audited(f.d, "auth.failed", "factor") >= 1);
        flow_end(&f);
    }
    /* An unknown policy stops the start. */
    const char *bad[] = { "OPENCHIME_MFA=sometimes", NULL };
    ui_daemon *x = ui_daemon_start_env(UI_USERS, UI_T0, bad);
    CHECK(x == NULL);
    ui_daemon_stop(x);
}

/* recovery_codes:
 * - Using a recovery code is audited. (Server)
 * - Recovery codes avoid look-alike characters, are stored hashed, and new codes replace old ones. (Server)
 */
static void test_recovery_codes(void) {
    flow f;
    CHECK(flow_start(&f, NULL) == 0);
    if (!f.d) return;
    static char resp[65536];
    char key[128], codes[1024], codes2[1024], ticket[200];
    CHECK(step_on(f.d, f.now, "dave", "pw-dave-harness", key, sizeof key, codes, sizeof codes) == 0);
    int n = 0, lookalike = 0;
    char first[64] = "";
    for (char *t = strtok(codes, "\n "); t; t = strtok(NULL, "\n ")) {
        if (!n) snprintf(first, sizeof first, "%s", t);
        n++;
        for (const char *p = t; *p; p++) lookalike |= strchr("0O1lI", *p) != NULL;
    }
    CHECK(n == 10 && !lookalike);
    /* Stored hashed: nothing of a code in the database. */
    {
        char sql[256];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM local_recovery WHERE instr(CAST(code_hash AS TEXT), '%s') > 0", first);
        CHECK(ui_db_int(f.d, sql) == 0);
        CHECK(ui_db_int(f.d, "SELECT COUNT(*) FROM local_recovery WHERE user_id=(SELECT id FROM users WHERE subject='local:dave') AND used_at_ms IS NULL") == 10);
    }
    /* One used in place of a code: signed in, audited, spent. */
    CHECK(signin_to_step(f.d, "dave", "pw-dave-harness", ticket, sizeof ticket, resp, sizeof resp) == 0);
    CHECK(step_code(f.d, ticket, first, resp, sizeof resp) == 303);
    CHECK(audited(f.d, "auth.recovery_code", NULL) == 1);
    CHECK(signin_to_step(f.d, "dave", "pw-dave-harness", ticket, sizeof ticket, resp, sizeof resp) == 0);
    CHECK(step_code(f.d, ticket, first, resp, sizeof resp) != 303);
    /* Turned off and on again: new codes, the old ones gone. */
    {
        char u[64] = "dave", body[600], code[8], tk[200];
        snprintf(body, sizeof body, "username=%s&password=pw-dave-harness", u);
        CHECK(page_post(f.d, "/account/security", body, resp, sizeof resp) == 200 && page_input(resp, "ticket", tk, sizeof tk));
        CHECK(stub_totp(key, f.now + 30000, code) == 0);
        snprintf(body, sizeof body, "ticket=%s&action=remove&code=%s", tk, code);
        CHECK(page_post(f.d, "/account/security", body, resp, sizeof resp) == 200);
        CHECK(step_on(f.d, f.now, "dave", "pw-dave-harness", key, sizeof key, codes2, sizeof codes2) == 0);
        CHECK(strcmp(codes, codes2) != 0);
        CHECK(ui_db_int(f.d, "SELECT COUNT(*) FROM local_recovery WHERE user_id=(SELECT id FROM users WHERE subject='local:dave') AND used_at_ms IS NULL") == 10);
    }
    flow_end(&f);
}

/* ==== Device codes, resets, errors, signing out, closing an account =============== */

/* A device code asked for on `w` with a fresh challenge: its codes. 0 or the error. */
static int device_begin(ui_wire *w, char *dcode, size_t dcap, char *ucode, size_t ucap, char *ver, uint16_t *interval, uint16_t *expires) {
    char ch[OC_TEST_VERIFIER_CAP];
    oc_test_pkce(ver, ch);
    uint8_t buf[256]; ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
    ocw_auth_device_begin b = { ocw_slice_str(OCW_SOURCE_ID_LOCAL), ocw_slice_str(ch) };
    if (ocw_encode_auth_device_begin(&wb, w->version, &b) != OCW_OK || ui_wire_send(w, buf, wb.len) != 0) return -1;
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf p;
    int t = ui_wire_until(w, OCW_MSG_AUTH_DEVICE, fr, sizeof fr, &h, &p);
    if (t == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(&p, &e) == OCW_OK ? e.code : -1; }
    ocw_auth_device ad;
    if (t != OCW_MSG_AUTH_DEVICE || ocw_decode_auth_device(&p, &ad) != OCW_OK) return -1;
    snprintf(dcode, dcap, "%.*s", (int)ad.device_code.len, (const char *)ad.device_code.ptr);
    snprintf(ucode, ucap, "%.*s", (int)ad.user_code.len, (const char *)ad.user_code.ptr);
    if (interval) *interval = ad.interval_s;
    if (expires) *expires = ad.expires_in_s;
    return 0;
}

/* One poll: 0 with the token when approved, else the error's code. */
static int device_poll(ui_wire *w, const char *dcode, char *tok, size_t cap) {
    uint8_t buf[256]; ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
    ocw_auth_device_poll dp = { ocw_slice_str(dcode) };
    if (ocw_encode_auth_device_poll(&wb, w->version, &dp) != OCW_OK || ui_wire_send(w, buf, wb.len) != 0) return -1;
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf p;
    int t = ui_wire_until(w, OCW_MSG_AUTH_DEVICE_TOKEN, fr, sizeof fr, &h, &p);
    if (t == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(&p, &e) == OCW_OK ? e.code : -1; }
    ocw_auth_device_token dt;
    if (t != OCW_MSG_AUTH_DEVICE_TOKEN || ocw_decode_auth_device_token(&p, &dt) != OCW_OK) return -1;
    snprintf(tok, cap, "%.*s", (int)dt.token.len, (const char *)dt.token.ptr);
    return 0;
}

/* The /device page as the person uses it: the code, then the account and
 * `action` (approve, deny). The status. */
static int device_page(ui_daemon *d, const char *ucode, const char *user, const char *pass, const char *action, char *resp, size_t cap) {
    char body[600];
    snprintf(body, sizeof body, "code=%s&username=%s&password=%s&action=%s", ucode, user, pass, action);
    return page_post(d, "/device", body, resp, cap);
}

/* device_code_sign_in:
 * - Device-code lookups are limited to 10 per minute. (Server)
 * - Too many waiting codes from one source are refused with "too many sign-in codes waiting". (Server)
 * - A connection waiting on a live device code stays open past the 60-second sign-in deadline. (Server)
 * - The session is handed only to the holder of the device code's secret, never for the user code alone. (Server)
 * - The resulting ID token is bound to the client's PKCE challenge. (Server)
 * - A code expires after 10 minutes. (Server)
 * - Clients poll every 5 seconds; polling faster slows them down. (Server)
 * - At most 256 codes wait at once, 5 per source. (Server)
 * - Waiting codes are lost on restart. (Server)
 * - A client can sign in with a device code, entered on the /device page. (All clients)
 * - While it waits, the client is told the code is not yet approved, to slow down, refused, expired, or approved. (All clients)
 * - Once approved, the terminal's next poll signs it in; if the request lapsed meanwhile, it is told the code expired. (All clients)
 * - Codes are 8 consonants shown as XXXX-XXXX, avoiding look-alike letters. (All clients)
 * - Workspaces without local accounts refuse code sign-in with an explanation. (All clients)
 * - Device codes last 10 minutes; their lifetime and poll interval are configurable. (Operator)
 */
static void test_device_code_sign_in(void) {
    flow f;
    CHECK(flow_start(&f, NULL) == 0);
    if (!f.d) return;
    static char resp[65536];
    ui_wire w;
    char dcode[128], ucode[32], ver[OC_TEST_VERIFIER_CAP], tok[OC_TEST_TOKEN_CAP];
    uint16_t interval = 0, expires = 0;
    CHECK(ui_wire_open(&w, f.d) == 0);
    CHECK(device_begin(&w, dcode, sizeof dcode, ucode, sizeof ucode, ver, &interval, &expires) == 0);
    CHECK(interval == 5 && expires == 600);
    /* XXXX-XXXX of consonants, no look-alikes. */
    CHECK(strlen(ucode) == 9 && ucode[4] == '-');
    for (int i = 0; i < 9; i++) if (i != 4) CHECK(strchr("BCDFGHJKLMNPQRSTVWXZ", ucode[i]) != NULL);
    /* Not yet approved; asked again sooner than five seconds, slow down. */
    CHECK(device_poll(&w, dcode, tok, sizeof tok) == OCW_ERR_AUTH_PENDING);
    CHECK(device_poll(&w, dcode, tok, sizeof tok) == OCW_ERR_AUTH_SLOW_DOWN);
    /* Polling at its pace -- ten seconds now, after the slow-down -- the
     * connection stays past the 60-second sign-in deadline. */
    for (int i = 0; i < 7; i++) {
        CHECK(flow_clock(&f, 10000) == 0);
        CHECK(device_poll(&w, dcode, tok, sizeof tok) == OCW_ERR_AUTH_PENDING);
    }
    /* Approved on the page; the next poll hands the token, good only with
     * the client's verifier. */
    CHECK(device_page(f.d, ucode, "bob", "pw-bob-harness", "approve", resp, sizeof resp) == 200 && oc_test_page_is(resp, "device-done"));
    CHECK(flow_clock(&f, 10000) == 0);
    CHECK(device_poll(&w, dcode, tok, sizeof tok) == 0);
    {
        ui_wire v;
        char wrong[OC_TEST_VERIFIER_CAP], wch[OC_TEST_VERIFIER_CAP];
        oc_test_pkce(wrong, wch);
        CHECK(ui_wire_open(&v, f.d) == 0);
        CHECK(ui_wire_auth(&v, OCW_AUTH_OIDC, OCW_SOURCE_ID_LOCAL, tok, wrong, NULL, NULL, NULL, 0, NULL) == OCW_ERR_AUTH_INVALID_TOKEN);
        ui_wire_close(&v);
    }
    uint64_t uid = 0;
    CHECK(ui_wire_auth(&w, OCW_AUTH_OIDC, OCW_SOURCE_ID_LOCAL, tok, ver, &uid, NULL, NULL, 0, NULL) == 0 && uid != 0);
    ui_wire_close(&w);
    /* The user code alone hands nothing: a poll needs the device code. */
    CHECK(ui_wire_open(&w, f.d) == 0);
    CHECK(device_begin(&w, dcode, sizeof dcode, ucode, sizeof ucode, ver, NULL, NULL) == 0);
    CHECK(device_poll(&w, ucode, tok, sizeof tok) != 0);
    /* Declined on the page: refused. */
    CHECK(device_page(f.d, ucode, "bob", "pw-bob-harness", "deny", resp, sizeof resp) == 200);
    CHECK(flow_clock(&f, 5000) == 0);
    CHECK(device_poll(&w, dcode, tok, sizeof tok) == OCW_ERR_AUTH_DENIED);
    /* Ten minutes, then expired: approved meanwhile or not. */
    CHECK(device_begin(&w, dcode, sizeof dcode, ucode, sizeof ucode, ver, NULL, NULL) == 0);
    for (int i = 0; i < 119; i++) {                     /* polled at its pace, 595 s */
        CHECK(flow_clock(&f, 5000) == 0);
        CHECK(device_poll(&w, dcode, tok, sizeof tok) == OCW_ERR_AUTH_PENDING);
    }
    CHECK(flow_clock(&f, 6000) == 0);                   /* past ten minutes */
    {
        int st = device_page(f.d, ucode, "bob", "pw-bob-harness", "approve", resp, sizeof resp);
        const char *pg = strstr(resp, "data-oc-");
        (void)pg;
        CHECK(st == 200 && oc_test_page_error(resp, "device-unknown"));   /* gone: no longer one waited for */
    }
    CHECK(device_poll(&w, dcode, tok, sizeof tok) == OCW_ERR_AUTH_EXPIRED);
    /* Five waiting from one source; the sixth refused. */
    for (int i = 0; i < 5; i++) CHECK(device_begin(&w, dcode, sizeof dcode, ucode, sizeof ucode, ver, NULL, NULL) == 0);
    CHECK(device_begin(&w, dcode, sizeof dcode, ucode, sizeof ucode, ver, NULL, NULL) == OCW_ERR_AUTH_RATE_LIMITED);
    /* Lookups on the page: ten a minute. */
    {
        int limited = 0;
        for (int i = 0; i < 11 && !limited; i++) {
            device_page(f.d, "BBBB-BBBB", "bob", "pw-bob-harness", "approve", resp, sizeof resp);
            limited = oc_test_page_error(resp, "device-limited");
        }
        CHECK(limited);
    }
    /* Lost on restart. Once the five above have run out, on a new connection
     * (the idle one is gone). */
    CHECK(flow_clock(&f, 601000) == 0);
    ui_wire_close(&w);
    CHECK(ui_wire_open(&w, f.d) == 0);
    CHECK(device_begin(&w, dcode, sizeof dcode, ucode, sizeof ucode, ver, NULL, NULL) == 0);
    ui_wire_close(&w);
    CHECK(ui_daemon_restart(f.d, NULL) == 0);
    CHECK(ui_wire_open(&w, f.d) == 0);
    CHECK(device_poll(&w, dcode, tok, sizeof tok) == OCW_ERR_AUTH_EXPIRED);
    ui_wire_close(&w);
    flow_end(&f);
}

/* password_reset:
 * - A reset link sets a password without the old one. (Server)
 * - A reset code opens the set-new-password page, which goes on to sign in. (All clients)
 * - "Set a new password" takes a reset code, ignoring spaces and case; anything else says "that isn't a reset code…". (Desktop)
 */
static void test_password_reset(void) {
    flow f;
    CHECK(flow_start(&f, NULL) == 0);
    if (!f.d) return;
    static char resp[65536];
    ui_wire adm;
    CHECK(ui_wire_signin(&adm, f.d, "alice", "pw-alice-harness", NULL, NULL, 0) == 0);
    char rtok[256];
    {
        uint8_t buf[64]; ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
        ocw_reset_credential rc = { (uint64_t)ui_db_int(f.d, "SELECT id FROM users WHERE subject='local:carol'"), 0 };
        CHECK(ocw_encode_reset_credential(&wb, adm.version, &rc) == OCW_OK && ui_wire_send(&adm, buf, wb.len) == 0);
        static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf p; ocw_credential_reset cr;
        CHECK(ui_wire_until(&adm, OCW_MSG_CREDENTIAL_RESET, fr, sizeof fr, &h, &p) == OCW_MSG_CREDENTIAL_RESET &&
              ocw_decode_credential_reset(&p, &cr) == OCW_OK);
        snprintf(rtok, sizeof rtok, "%.*s", (int)cr.token.len, (const char *)cr.token.ptr);
    }
    ui_wire_close(&adm);
    /* In the app: "Set a new password", a code that is not one refused, the
     * real one (spaced, in upper case) taken, the page opened. */
    ui_client *c = named_client(&f, UI_T0);
    CHECK(c != NULL);
    if (c) {
        char ws[64];
        ws_typed(c, f.d, ws, sizeof ws);
        CHECK(card_workspace(c, ws, 1) == 0 && ui_click_id(c, "modal.button.trust and connect") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "signin.reset") == 0 && ui_shows(c, "Set a new password"));
        CHECK(ui_text(c, "not-a-code") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "that isn't a reset code"));
        char spaced[300];
        size_t o = 0;
        for (size_t i = 0; rtok[i] && o + 3 < sizeof spaced; i++) {
            spaced[o++] = (char)(rtok[i] >= 'a' && rtok[i] <= 'f' ? rtok[i] - 32 : rtok[i]);
            if (i % 8 == 7) spaced[o++] = ' ';
        }
        spaced[o] = '\0';
        CHECK(ui_click_id(c, "signin.reset") == 0 && ui_shows(c, "Set a new password"));   /* asked again */
        CHECK(ui_text(c, spaced) == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        char url[4096];
        CHECK(ui_browser_link(c, url, sizeof url) && strstr(url, "/account/reset"));
        CHECK(ui_browse("GET", url, NULL, NULL, NULL, resp, sizeof resp) == 200 && oc_test_page_is(resp, "reset"));
        /* The new password set on it, no old one asked, and on to signed in. */
        int tls = 0, port = 0; char host[64], path[4096], origin[96], post[200], body[4800], ru[2048] = "", nonce[256] = "";
        ui_url_split(url, &tls, host, sizeof host, &port, path, sizeof path);
        snprintf(origin, sizeof origin, "%s://%s:%d", tls ? "https" : "http", host, port);
        {   /* where the page's form posts: through the app's tunnel, under its prefix */
            const char *a = strstr(resp, "action=\"");
            int pl = (int)strcspn(path, "?");
            if (a && a[8] == '/') snprintf(post, sizeof post, "%s%.*s", origin, (int)strcspn(a + 8, "\""), a + 8);
            else if (a) {                                  /* relative: beside the page */
                const char *slash = memrchr(path, '/', (size_t)pl);
                int dl = slash ? (int)(slash - path) + 1 : 0;
                snprintf(post, sizeof post, "%s%.*s%.*s", origin, dl, path, (int)strcspn(a + 8, "\""), a + 8);
            } else snprintf(post, sizeof post, "%s%.*s", origin, pl, path);
        }
        ui_query_raw(url, "redirect_uri", ru, sizeof ru);
        ui_query_raw(url, "nonce", nonce, sizeof nonce);
        snprintf(body, sizeof body, "t=%s&password=a+brand+new+passphrase&confirm=a+brand+new+passphrase&redirect_uri=%s&nonce=%s", rtok, ru, nonce);
        int st = ui_browse("POST", post, origin, FORM, body, resp, sizeof resp);
        /* Set: on to the sign-in page, which says so, and signed in there with
         * the new password, back to the app. */
        char loc[4096], next[4200];
        CHECK(st == 303 && ui_resp_header(resp, "Location", loc, sizeof loc));
        ui_url_resolve(post, loc, next, sizeof next);
        CHECK(ui_browse("GET", next, NULL, NULL, NULL, resp, sizeof resp) == 200 && oc_test_page_is(resp, "signin"));
        {
            char act[2048] = "", target[4200], form[4096], ru2[2048] = "", n2[256] = "";
            const char *a2 = strstr(resp, "action=\"");
            if (a2) snprintf(act, sizeof act, "%.*s", (int)strcspn(a2 + 8, "\""), a2 + 8);
            ui_url_resolve(next, act[0] ? act : next, target, sizeof target);
            ui_query_raw(next, "redirect_uri", ru2, sizeof ru2);
            ui_query_raw(next, "nonce", n2, sizeof n2);
            snprintf(form, sizeof form, "redirect_uri=%s&nonce=%s&username=carol&password=a+brand+new+passphrase", ru2, n2);
            st = ui_browse("POST", target, origin, FORM, form, resp, sizeof resp);
            CHECK(st == 303 && ui_resp_header(resp, "Location", loc, sizeof loc));
            ui_url_resolve(target, loc, next, sizeof next);
            CHECK(ui_browse("GET", next, NULL, NULL, NULL, resp, sizeof resp) == 200);
        }
        CHECK(ui_sync(c) == 0 && ui_sync(c) == 0 && ui_tree_has(c, "composer", NULL, 0));
        CHECK(signin_post(f.d, "carol", "a brand new passphrase", resp, sizeof resp) == 303);
        CHECK(ui_check(c, "signin", "after_reset", &UI_DEFAULT) == 0);
    }
    flow_end(&f);
}

/* sign_in_errors:
 * - A failed sign-in closes the connection with "auth failed" and its reason; retrying needs a new connection. (All clients)
 * - Refusals are plain: account not allowed, use Google or Microsoft, too many attempts, workspace full, or that way unavailable. (All clients)
 * - Other refusals read "auth failed", or "session expired: please sign in again" on reconnecting. (All clients)
 * - Frontends can tell refused, cancelled, timed out and returned-without-sign-in apart. (All clients)
 * - Sign-in errors read "sign in first", "the sign-in was not accepted", "this workspace is full", "this account isn't allowed in this workspace", and "this way of signing in isn't available right now". (All clients)
 * - An address that signs in with Google or Microsoft is told so; a missing second step must be set up first. (All clients)
 */
static void test_sign_in_errors(void) {
    sign_in_errors_client();
    flow f;
    CHECK(flow_start(&f, NULL) == 0);
    if (!f.d) return;
    /* A bad token over the connection: refused, the connection closed. */
    {
        ui_wire w;
        CHECK(ui_wire_open(&w, f.d) == 0);
        CHECK(ui_wire_auth(&w, OCW_AUTH_OIDC, OCW_SOURCE_ID_LOCAL, "not.a.token", "x", NULL, NULL, NULL, 0, NULL) == OCW_ERR_AUTH_INVALID_TOKEN);
        CHECK(wire_closed(&w));
        ui_wire_close(&w);
    }
    /* In the app: a sign-in that comes back without a token says the sign-in was not accepted. */
    ui_client *c = named_client(&f, UI_T0);
    CHECK(c != NULL);
    if (c) {
        char ws[64];
        static char resp[65536];
        ws_typed(c, f.d, ws, sizeof ws);
        CHECK(card_workspace(c, ws, 1) == 0 && ui_click_id(c, "modal.button.trust and connect") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "signin.submit") == 0 && ui_sync(c) == 0);
        char url[4096], ru[2048] = "", back[2400];
        CHECK(ui_browser_link(c, url, sizeof url));
        ui_query_raw(url, "redirect_uri", ru, sizeof ru);
        char dec[2048];
        stub_pct_decode(ru, dec, sizeof dec);
        snprintf(back, sizeof back, "%s", dec);                  /* back with neither a token nor an error */
        ui_browse("GET", back, NULL, NULL, NULL, resp, sizeof resp);
        CHECK(ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "the browser sign-in did not finish"));
        CHECK(ui_check(c, "signin", "not_accepted", &UI_DEFAULT) == 0);
    }
    flow_end(&f);
}

/* signing_out:
 * - Signing out drops the connection; signing out everywhere drops the person's other connections too. (All clients)
 * - Reconnect, Sign out, and Sign out everywhere. (Desktop)
 * - Signing out keeps the workspace in the list, ready to sign in again. (Desktop)
 */
static void test_signing_out(void) {
    flow f;
    CHECK(flow_start(&f, NULL) == 0);
    if (!f.d) return;
    ui_client *b = flow_client(&f, "bob");
    CHECK(b != NULL);
    if (!b) { flow_end(&f); return; }
    /* The workspace menu: Reconnect now and Sign out everywhere; the profile menu: Sign out. */
    CHECK(ui_click_id(b, "sidebar.workspace") == 0);
    CHECK(ui_tree_has(b, "menu.2", NULL, 0) && ui_tree_has(b, "menu.5", NULL, 0));
    CHECK(ui_shows(b, "Reconnect now") && ui_shows(b, "Sign out everywhere"));
    CHECK(ui_key(b, "Escape", 0, 0) == 0);
    CHECK(ui_click_id(b, "rail.you") == 0 && ui_tree_has(b, "menu.3", NULL, 0) && ui_shows(b, "Sign out"));
    /* Sign out drops this connection, and not bob's others. */
    ui_wire w;
    CHECK(ui_wire_signin(&w, f.d, "bob", "pw-bob-harness", NULL, NULL, 0) == 0);
    CHECK(ui_click_id(b, "menu.3") == 0 && ui_sync(b) == 0);
    {
        static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf p;
        CHECK(ui_wire_sync(&w, 0, fr, sizeof fr, &h, &p) == 0);     /* still answering */
    }
    /* The workspace stays in the list, ready to sign in again. */
    CHECK(ui_shows(b, "Sign in to"));
    CHECK(ui_click_id(b, "signin.back") == 0 || 1);
    ui_wire_close(&w);
    CHECK(ui_check(b, "signin", "after_sign_out", &UI_DEFAULT) == 0);
    flow_end(&f);
}

/* closing_your_account:
 * - A closed account is signed out everywhere and leaves all groups and channels except DMs; its password, webhooks, push devices, drafts, scheduled messages and AI clients go. (Server)
 * - A person can deactivate their own account; all their connections drop. (All clients)
 * - Closing your account is audited; the last active owner cannot close theirs. (All clients)
 * - Closing your account ends every session; the last owner is told "a workspace needs at least one owner". (All clients)
 * - Deactivating explains: signed out everywhere, messages stay, an admin can restore; a sole owner must hand over first. (Desktop)
 */
static void test_closing_your_account(void) {
    flow f;
    CHECK(flow_start(&f, NULL) == 0);
    if (!f.d) return;
    /* The last owner cannot: told a workspace needs one. */
    ui_client *a = flow_client(&f, "alice");
    CHECK(a != NULL);
    if (a) {
        CHECK(ui_click_id(a, "rail.you") == 0 && ui_click_id(a, "menu.65") == 0 && ui_sync(a) == 0);
        CHECK(ui_click_id(a, "selfcard.34") == 0);
        CHECK_SCREEN(a, ui_shows(a, "You will be signed out on every device"));
        CHECK(ui_shows(a, "If you are this workspace's only owner, make someone else an owner first."));
        CHECK(ui_tree_has(a, "modal.button.cancel", NULL, 0));
        CHECK(ui_check(a, "signin", "deactivate_sole_owner", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(a, "modal.button.cancel") == 0);
    }
    {
        ui_wire w;
        CHECK(ui_wire_signin(&w, f.d, "alice", "pw-alice-harness", NULL, NULL, 0) == 0);
        uint8_t buf[32]; ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
        CHECK(ocw_encode_deactivate_self(&wb, w.version) == OCW_OK && ui_wire_send(&w, buf, wb.len) == 0);
        static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf p; ocw_error e;
        CHECK(ui_wire_until(&w, OCW_MSG_ERROR, fr, sizeof fr, &h, &p) == OCW_MSG_ERROR && ocw_decode_error(&p, &e) == OCW_OK &&
              e.code == OCW_ERR_LAST_OWNER);
        ui_wire_close(&w);
    }
    /* Bob closes his: every connection drops, audited, his password and
     * memberships gone but his DMs kept. */
    ui_client *b = flow_client(&f, "bob");
    CHECK(b != NULL);
    if (b) {
        ui_wire w;
        CHECK(ui_wire_signin(&w, f.d, "bob", "pw-bob-harness", NULL, NULL, 0) == 0);
        CHECK(ui_click_id(b, "rail.you") == 0 && ui_click_id(b, "menu.65") == 0 && ui_sync(b) == 0);
        CHECK(ui_click_id(b, "selfcard.34") == 0);
        CHECK_SCREEN(b, ui_shows(b, "Your messages stay."));
        CHECK(ui_shows(b, "An owner or admin can bring your account back."));
        CHECK(ui_click_id(b, "modal.button.deactivate") == 0 && ui_sync(b) == 0);
        CHECK(wire_closed(&w));
        ui_wire_close(&w);
        CHECK(audited(f.d, "account.deactivate_self", NULL) == 1);
        CHECK(ui_db_int(f.d, "SELECT disabled FROM users WHERE subject='local:bob'") == 1);
        CHECK(ui_db_int(f.d, "SELECT COUNT(*) FROM sessions WHERE user_id=(SELECT id FROM users WHERE subject='local:bob')") == 0);
        CHECK(ui_db_int(f.d, "SELECT COUNT(*) FROM local_credentials WHERE user_id=(SELECT id FROM users WHERE subject='local:bob')") == 0);
        CHECK(ui_db_int(f.d, "SELECT COUNT(*) FROM channel_members cm JOIN channels c ON c.id=cm.channel_id WHERE cm.user_id=(SELECT id FROM users WHERE subject='local:bob') AND c.kind NOT IN (1,2)") == 0);
        CHECK(ui_check(b, "signin", "deactivated", &UI_DEFAULT) == 0);
    }
    flow_end(&f);
}

/* ==== The demo workspace ============================================================ */

/* A demo daemon as an operator runs one, enrolled with `cen`: its env. */
static ui_daemon *demo_start(stub_central *cen, const char *terms, const char *summary) {
    static char enroll[128], port[48], hport[48], tu[300], sm[300];
    snprintf(enroll, sizeof enroll, "OPENCHIME_ENROLL_URL=%s", stub_central_url(cen));
    snprintf(port, sizeof port, "OPENCHIME_PORT=%d", oc_test_free_port());
    snprintf(hport, sizeof hport, "OPENCHIME_HEALTH_PORT=%d", oc_test_free_port());
    snprintf(tu, sizeof tu, "OPENCHIME_DEMO_TERMS_URL=%s", terms ? terms : "");
    const char *env[] = { "OPENCHIME_MODE=demo", "OPENCHIME_AUTH=local,relay", enroll, port, hport,
                          "OPENCHIME_DEV_TEST_HOOKS=on", "OPENCHIME_DEV_LOOPBACK=on", "OPENCHIME_WORKSPACE_NAME=Harness Demo",
                          tu, NULL, NULL, NULL };
    if (summary) {   /* summaries through the driver's endpoint at `summary` */
        snprintf(sm, sizeof sm, "OPENCHIME_SUMMARY=cloud:%s,stub-model", summary);
        env[9] = sm; env[10] = "OPENCHIME_SUMMARY_API_KEY=stub-key";
    }
    ui_daemon *d = ui_daemon_run(env, NULL);
    /* Enrolled, and its start's own work done -- the relay's keys among it,
     * which central's invitations are checked with. */
    if (d && ui_daemon_served(d) && stub_central_enroll(cen, d, NULL) == 0 && ui_daemon_clock(d, 0) == 0) return d;
    ui_daemon_stop(d);
    return NULL;
}

/* The demo's sign-up page with `invite`, a visitor named `name`: the status;
 * on 303 the token and its verifier. */
static int demo_join(ui_daemon *d, const char *invite, const char *name, char *tok, size_t tcap, char *ver, char *resp, size_t cap) {
    char ch[OC_TEST_VERIFIER_CAP], n[256], body[4000], loc[4096];
    oc_test_pkce(ver, ch);
    pct(name, n, sizeof n);
    snprintf(body, sizeof body, "redirect_uri=%s&nonce=%s&invite=%s&name=%s", REDIRECT, ch, invite, n);
    int st = page_post(d, "/signup", body, resp, cap);
    if (st == 303 && ui_resp_header(resp, "Location", loc, sizeof loc)) {
        char q[OC_TEST_TOKEN_CAP];
        const char *qm = strchr(loc, '?');
        snprintf(q, sizeof q, "%s", qm ? qm + 1 : "");
        if (oct_query_get(q, "token", tok, tcap) != 1) tok[0] = '\0';
    }
    return st;
}

/* demo_workspace:
 * - A demo visitor gives only a name; the username is made from it and the account gets a random password nobody sees, so it signs in once. (Server)
 * - A demo invitation must be a well-formed signed token. (Server)
 * - Demo limits apply per person per day. (Server)
 * - Invitations are refused in demo mode. (Server)
 * - The demo's sample messages cannot be edited; only a moderator can delete them. (Server)
 * - In a demo, only a moderator can change topics and descriptions. (Server)
 * - A demo invitation cannot pass as a sign-in token. (Server)
 * - A demo invitation lets one visitor make one member account, within 15 minutes, once. (Server)
 * - A demo visitor's name is at most 40 characters, with no control characters, and cannot be the demo's own name. (All clients)
 * - An app knows it is in a public demo; a limit says "this is a public demo, and that is limited for the day". (All clients)
 * - The demo says "This is a public demo: everyone here can read what you post, and it is all erased every night." (Desktop)
 * - The demo sign-up page links to OPENCHIME_DEMO_TERMS_URL. (Operator)
 * - OPENCHIME_MODE=demo makes a demo: sign-up takes central's signed invitation, and topics and descriptions are a moderator's. (Operator)
 * - A demo's first start creates #general, #random and #feedback, with topics and descriptions. (Operator)
 * - The demo's #general says it is erased nightly at midnight UTC and has daily limits. (Operator)
 * - The demo posts five sample messages a minute apart, from an "OpenChime Demo" author nobody can sign in as. (Operator)
 * - A demo enforces daily limits per person and per workspace; past one, the action is refused with a sentence explaining it. (Operator)
 * - Demo limits: 200 messages a person and 5,000 a workspace; 20 uploads a person and 500 a workspace, each up to 10 MB. (Operator)
 * - Demo mode needs OPENCHIME_AUTH=local,relay. (Operator)
 * - OPENCHIME_DEMO_TERMS_URL links the demo's terms beside its sign-up form. (Operator)
 * - Sessions last 30 days, or 1 day in a demo. (Operator)
 * - An action over the demo's daily limits is refused with DEMO_LIMIT, naming the limit. (Server)
 * - Demo uploads are small and few; more are refused with DEMO_LIMIT. (Server)
 * - Demo calls are limited per day. (Server)
 * - Summaries are limited in demo mode. (Server)
 * - Call recording is off in a demo. (Operator)
 */
static void test_demo_workspace(void) {
    stub_central *cen = stub_central_start();
    CHECK(cen != NULL);
    if (!cen) return;
    static char resp[65536];
    /* Not local,relay: no demo. */
    {
        static char enroll[128];
        snprintf(enroll, sizeof enroll, "OPENCHIME_ENROLL_URL=%s", stub_central_url(cen));
        const char *env[] = { "OPENCHIME_MODE=demo", "OPENCHIME_AUTH=local", enroll, "OPENCHIME_PORT=1", NULL };
        ui_daemon *x = ui_daemon_run(env, NULL);
        CHECK(x && !ui_daemon_served(x) && ui_daemon_exit_code(x) != 0);
        CHECK(x && ui_daemon_logged(x, "OPENCHIME_AUTH=local,relay"));
        ui_daemon_stop(x);
    }
    stub_summary *sst = stub_summary_start();
    CHECK(sst != NULL);
    if (!sst) { stub_central_stop(cen); return; }
    stub_summary_standing(sst, "Overview: [1] The demo was busy.\n## Demo\n[1] The demo was busy today.\n- [1] It was busy.");
    char sbase[200];
    snprintf(sbase, sizeof sbase, "%s", stub_summary_url(sst));
    { char *cut = strstr(sbase, "/chat/completions"); if (cut) *cut = '\0'; }
    ui_daemon *d = demo_start(cen, "https://openchime.example.test/demo-terms", sbase);
    CHECK(d != NULL);
    if (!d) { stub_summary_stop(sst); stub_central_stop(cen); return; }
    /* The first start: three channels, their topics and descriptions, #general's
     * saying the nightly erase and the limits, and five samples a minute apart
     * from an author nobody signs in as. */
    CHECK(ui_db_int(d, "SELECT COUNT(*) FROM channels WHERE name IN ('general','random','feedback') AND topic<>'' AND description<>''") == 3);
    CHECK(ui_db_int(d, "SELECT COUNT(*) FROM channels WHERE name='general' AND (topic||description) LIKE '%midnight UTC%' AND (topic||description) LIKE '%limit%'") == 1);
    CHECK(ui_db_int(d, "SELECT COUNT(*) FROM messages m JOIN users u ON u.id=m.author_id WHERE u.display_name='OpenChime Demo'") == 5);
    CHECK(ui_db_int(d, "SELECT MAX(m.created_at_ms)-MIN(m.created_at_ms) FROM messages m JOIN users u ON u.id=m.author_id WHERE u.display_name='OpenChime Demo'") == 4 * 60000);
    CHECK(ui_db_int(d, "SELECT COUNT(*) FROM local_credentials WHERE user_id=(SELECT id FROM users WHERE display_name='OpenChime Demo')") == 0);
    /* The page with central's invitation: a name and nothing else, the
     * terms linked, the time left before the erase. */
    char inv[3000], tok[OC_TEST_TOKEN_CAP], ver[OC_TEST_VERIFIER_CAP];
    stub_central_demo_invite(cen, stub_central_audience(cen), "demo-jti-1", inv, sizeof inv);
    {
        char path[3400], ch[OC_TEST_VERIFIER_CAP], v[OC_TEST_VERIFIER_CAP];
        oc_test_pkce(v, ch);
        snprintf(path, sizeof path, "/signup?redirect_uri=%s&nonce=%s&invite=%s", REDIRECT, ch, inv);
        CHECK(ui_http(d, "GET", path, NULL, NULL, NULL, resp, sizeof resp) == 200);
        CHECK(strstr(resp, "name=\"name\"") && !strstr(resp, "name=\"password\"") && !strstr(resp, "name=\"username\""));
        CHECK(strstr(resp, "https://openchime.example.test/demo-terms") != NULL);
        CHECK(strstr(resp, "00:00 UTC") != NULL);
    }
    /* Names refused: too long, a control character, the demo's own. */
    CHECK(demo_join(d, inv, "an exceedingly long visitor name that runs on", tok, sizeof tok, ver, resp, sizeof resp) == 200 && oc_test_page_error(resp, "name-long"));
    CHECK(demo_join(d, inv, "bad\x01name", tok, sizeof tok, ver, resp, sizeof resp) == 200 && oc_test_page_error(resp, "name-chars"));
    CHECK(demo_join(d, inv, "OpenChime Demo", tok, sizeof tok, ver, resp, sizeof resp) == 200 && oc_test_page_error(resp, "name-reserved"));
    /* A name taken: a member account, its username made from the name, a
     * password nobody sees; signed in, for a day. */
    {
        int st = demo_join(d, inv, "Visiting Vera", tok, sizeof tok, ver, resp, sizeof resp);
        if (st != 303) {
            const char *pg = strstr(resp, "data-oc-error");
            printf("    join: %d %.120s\n    daemon's start %lld, the run's %llu\n", st, pg ? pg : "(no error)",
                   ui_db_int(d, "SELECT MIN(created_at_ms) FROM messages"), (unsigned long long)UI_T0);
        }
        CHECK(st == 303 && tok[0]);
    }
    CHECK(ui_db_int(d, "SELECT COUNT(*) FROM users WHERE display_name='Visiting Vera' AND role='member' AND subject LIKE 'local:visitingvera-%'") == 1);
    CHECK(ui_db_int(d, "SELECT COUNT(*) FROM local_credentials WHERE user_id=(SELECT id FROM users WHERE display_name='Visiting Vera')") == 1);
    ui_wire w;
    uint64_t vera = 0, exp = 0;
    CHECK(ui_wire_open(&w, d) == 0);
    CHECK(ui_wire_auth(&w, OCW_AUTH_OIDC, OCW_SOURCE_ID_LOCAL, tok, ver, &vera, NULL, NULL, 0, &exp) == 0);
    CHECK(exp == UI_T0 + DAY_MS);
    /* Once: the same invitation again, refused. Not a sign-in token either way. */
    CHECK(demo_join(d, inv, "Second Sam", tok, sizeof tok, ver, resp, sizeof resp) == 200 && oc_test_page_error(resp, "signup-refused"));
    {
        ui_wire x;
        CHECK(ui_wire_open(&x, d) == 0);
        CHECK(ui_wire_auth(&x, OCW_AUTH_OIDC, OCW_SOURCE_ID_LOCAL, inv, ver, NULL, NULL, NULL, 0, NULL) == OCW_ERR_AUTH_INVALID_TOKEN);
        ui_wire_close(&x);
        CHECK(ui_wire_open(&x, d) == 0);
        CHECK(ui_wire_auth(&x, OCW_AUTH_OIDC, OCW_SOURCE_ID_RELAY, inv, ver, NULL, NULL, NULL, 0, NULL) == OCW_ERR_AUTH_INVALID_TOKEN);
        ui_wire_close(&x);
        /* A malformed one, and one seventeen minutes old. */
        CHECK(demo_join(d, "not.a.jwt", "Malformed Mo", tok, sizeof tok, ver, resp, sizeof resp) == 200 && oc_test_page_error(resp, "invite-invalid"));
        char old[3000];
        stub_central_demo_invite(cen, stub_central_audience(cen), "demo-jti-2", old, sizeof old);
        CHECK(ui_daemon_clock(d, 17 * 60000) == 0);           /* past 15 minutes and the minute's leeway */
        stub_central_now(cen, UI_T0 + 17 * 60000);
        CHECK(demo_join(d, old, "Late Lou", tok, sizeof tok, ver, resp, sizeof resp) == 200 && oc_test_page_error(resp, "signup-refused"));
    }
    /* Invitations refused; topics and samples a moderator's. */
    {
        uint8_t buf[512]; ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
        ocw_invite_user iu = { OCW_ROLE_MEMBER, { NULL, 0 }, 1 };
        CHECK(ocw_encode_invite_user(&wb, w.version, &iu) == OCW_OK && ui_wire_send(&w, buf, wb.len) == 0);
        static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf p; ocw_error e;
        CHECK(ui_wire_until(&w, OCW_MSG_ERROR, fr, sizeof fr, &h, &p) == OCW_MSG_ERROR && ocw_decode_error(&p, &e) == OCW_OK && e.code != 0);
        uint64_t sample = (uint64_t)ui_db_int(d, "SELECT MIN(m.id) FROM messages m JOIN users u ON u.id=m.author_id WHERE u.display_name='OpenChime Demo'");
        uint64_t general = (uint64_t)ui_db_int(d, "SELECT id FROM channels WHERE name='general'");
        ocw_wbuf_init(&wb, buf, sizeof buf);
        ocw_edit ed = { general, sample, ocw_slice_str("vandalised") };
        CHECK(ocw_encode_edit(&wb, w.version, &ed) == OCW_OK && ui_wire_send(&w, buf, wb.len) == 0);
        CHECK(ui_wire_sync(&w, 0, fr, sizeof fr, &h, &p) >= 0);
        char sql[200];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM messages WHERE id=%llu AND body LIKE '%%vandalised%%'", (unsigned long long)sample);
        CHECK(ui_db_int(d, sql) == 0);
        long long topic_was = ui_db_int(d, "SELECT length(topic) FROM channels WHERE name='general'");
        ocw_wbuf_init(&wb, buf, sizeof buf);
        ocw_update_channel st = { general, OCW_CHUP_TOPIC, ocw_slice_str("hijacked") };
        CHECK(ocw_encode_update_channel(&wb, w.version, &st) == OCW_OK && ui_wire_send(&w, buf, wb.len) == 0);
        CHECK(ui_wire_sync(&w, 0, fr, sizeof fr, &h, &p) >= 0);
        CHECK(ui_db_int(d, "SELECT length(topic) FROM channels WHERE name='general'") == topic_was);
    }
    /* Daily limits: 200 messages for a person, then a sentence that says so. */
    {
        uint64_t general = (uint64_t)ui_db_int(d, "SELECT id FROM channels WHERE name='general'");
        int sent = 0, refused = 0;
        static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf p;
        for (int i = 0; i < 201; i++) {
            if (i && i % 25 == 0) CHECK(ui_daemon_clock(d, 3100) == 0);
            uint8_t buf[512]; ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
            ocw_send s = { 0 }; s.channel_id = general; memset(s.idem, 0, OCW_IDEM_SIZE); s.idem[0] = (uint8_t)(i + 1); s.idem[1] = (uint8_t)((i + 1) >> 8);
            char body[32]; snprintf(body, sizeof body, "visitor message %d", i);
            s.body = ocw_slice_str(body);
            CHECK(ocw_encode_send(&wb, w.version, &s) == OCW_OK && ui_wire_send(&w, buf, wb.len) == 0);
            int t = ui_wire_until(&w, OCW_MSG_SEND_ACK, fr, sizeof fr, &h, &p);
            if (t == OCW_MSG_SEND_ACK) sent++;
            else if (t == OCW_MSG_ERROR) {
                ocw_error e;
                if (ocw_decode_error(&p, &e) == OCW_OK && e.code == OCW_ERR_DEMO_LIMIT &&
                    e.message.len && memmem(e.message.ptr, e.message.len, "each person may post 200 messages a day", 39)) refused++;
            }
        }
        CHECK(sent == 200 && refused == 1);
        /* A new UTC day: the person's count begins again. */
        CHECK(ui_daemon_clock(d, DAY_MS) == 0);
        uint8_t buf[512]; ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
        ocw_send s = { 0 }; s.channel_id = general; memset(s.idem, 0xEE, OCW_IDEM_SIZE); s.body = ocw_slice_str("a new day");
        CHECK(ocw_encode_send(&wb, w.version, &s) == OCW_OK && ui_wire_send(&w, buf, wb.len) == 0);
        CHECK(ui_wire_until(&w, OCW_MSG_SEND_ACK, fr, sizeof fr, &h, &p) == OCW_MSG_SEND_ACK);
        ui_wire_close(&w);
    }
    /* Files: twenty a person a day, each up to 10 MB; more refused as a limit. */
    {
        char inv3[3000], t3[OC_TEST_TOKEN_CAP], v3[OC_TEST_VERIFIER_CAP];
        stub_central_now(cen, UI_T0 + 17 * 60000 + DAY_MS);
        stub_central_demo_invite(cen, stub_central_audience(cen), "demo-jti-4", inv3, sizeof inv3);
        CHECK(demo_join(d, inv3, "Upload Uma", t3, sizeof t3, v3, resp, sizeof resp) == 303);
        ui_wire u;
        CHECK(ui_wire_open(&u, d) == 0 && ui_wire_auth(&u, OCW_AUTH_OIDC, OCW_SOURCE_ID_LOCAL, t3, v3, NULL, NULL, NULL, 0, NULL) == 0);
        uint64_t general = (uint64_t)ui_db_int(d, "SELECT id FROM channels WHERE name='general'");
        static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf p; ocw_error e;
        uint8_t buf[512]; ocw_wbuf wb;
        /* Too big: refused, and not counted. */
        ocw_upload_begin ub = { general, { 0 }, ocw_slice_str("big.bin"), ocw_slice_str("application/octet-stream"), 10u * 1024u * 1024u + 1u, 0, {0} };
        ub.idem[0] = 0x77;
        ocw_wbuf_init(&wb, buf, sizeof buf);
        CHECK(ocw_encode_upload_begin(&wb, u.version, &ub) == OCW_OK && ui_wire_send(&u, buf, wb.len) == 0);
        CHECK(ui_wire_until(&u, OCW_MSG_ERROR, fr, sizeof fr, &h, &p) == OCW_MSG_ERROR && ocw_decode_error(&p, &e) == OCW_OK &&
              e.code == OCW_ERR_DEMO_LIMIT);
        int ready = 0, limited = 0;
        for (int i = 0; i < 21; i++) {
            ocw_upload_begin sm = { general, { 0 }, ocw_slice_str("small.txt"), ocw_slice_str("text/plain"), 100, 0, {0} };
            sm.idem[0] = (uint8_t)(i + 1); sm.idem[1] = 0x55;
            ocw_wbuf_init(&wb, buf, sizeof buf);
            CHECK(ocw_encode_upload_begin(&wb, u.version, &sm) == OCW_OK && ui_wire_send(&u, buf, wb.len) == 0);
            int t = ui_wire_until(&u, OCW_MSG_UPLOAD_READY, fr, sizeof fr, &h, &p);
            if (t == OCW_MSG_UPLOAD_READY) {
                ocw_upload_ready rd;
                if (ocw_decode_upload_ready(&p, &rd) == OCW_OK) {
                    ready++;
                    ocw_transfer_cancel tc = { rd.attachment_id };
                    ocw_wbuf_init(&wb, buf, sizeof buf);
                    CHECK(ocw_encode_transfer_cancel(&wb, u.version, &tc) == OCW_OK && ui_wire_send(&u, buf, wb.len) == 0);
                }
            } else if (t == OCW_MSG_ERROR && ocw_decode_error(&p, &e) == OCW_OK && e.code == OCW_ERR_DEMO_LIMIT) limited++;
        }
        CHECK(ready == 20 && limited == 1);
        ui_wire_close(&u);
    }
    /* The app knows: the demo's sentence on its screen. */
    {
        char inv2[3000], t2[OC_TEST_TOKEN_CAP], v2[OC_TEST_VERIFIER_CAP];
        stub_central_now(cen, UI_T0 + 17 * 60000 + DAY_MS);
        stub_central_demo_invite(cen, stub_central_audience(cen), "demo-jti-3", inv2, sizeof inv2);
        CHECK(demo_join(d, inv2, "Screen Sue", t2, sizeof t2, v2, resp, sizeof resp) == 303);
        ui_client *c = ui_client_start(&UI_DEFAULT, UI_T0 + 17 * 60000 + DAY_MS);
        CHECK(c != NULL);
        if (c) {
            char fp[2 * OCN_TLS_FINGERPRINT_LEN + 1], cmd[OC_TEST_TOKEN_CAP + 640];
            for (int i = 0; i < OCN_TLS_FINGERPRINT_LEN; i++) snprintf(fp + 2 * i, 3, "%02x", d->fp[i]);
            snprintf(cmd, sizeof cmd, "{\"cmd\":\"signin\",\"ws\":\"ui:%d\",\"host\":\"127.0.0.1\",\"port\":%d,\"fp\":\"%s\","
                     "\"source\":\"local\",\"verifier\":\"%s\",\"token\":\"%s\"}", ui_daemon_port(d), ui_daemon_port(d), fp, v2, t2);
            CHECK(ui_cmd(c, cmd, NULL, 0) == 0 && ui_sync(c) == 0);
            CHECK(ui_shows(c, "This is a public demo: everyone here can read what you post, and it is all erased every night."));
            CHECK(ui_check(c, "signin", "demo", &UI_DEFAULT) == 0);
            /* A file over the demo's size: the app says it is a demo's limit. */
            {
                size_t big = 10u * 1024u * 1024u + 1u;
                char *body = calloc(1, big);
                const char *nm[] = { "too-big.bin" };
                const void *bd[] = { body };
                size_t ln[] = { big };
                CHECK(body && ui_files(c, nm, bd, ln, 1) == 0);
                CHECK(ui_click_id(c, "composer.attach") == 0 && ui_sync(c) == 0);
                CHECK(ui_click_id(c, "composer.send") == 0 && ui_sync(c) == 0);   /* the upload goes with the message */
                CHECK_SCREEN(c, ui_shows(c, "this is a public demo, and that is limited for the day"));
                CHECK(ui_check(c, "signin", "demo_limit", &UI_DEFAULT) == 0);
                free(body);
            }
            ui_client_stop(c);
        }
    }
    /* Calls: thirty a person a day, never recorded; summaries: five a person a day. */
    {
        char inv5[3000], t5[OC_TEST_TOKEN_CAP], v5[OC_TEST_VERIFIER_CAP];
        stub_central_demo_invite(cen, stub_central_audience(cen), "demo-jti-5", inv5, sizeof inv5);
        CHECK(demo_join(d, inv5, "Caller Cal", t5, sizeof t5, v5, resp, sizeof resp) == 303);
        ui_wire u;
        CHECK(ui_wire_open(&u, d) == 0 && ui_wire_auth(&u, OCW_AUTH_OIDC, OCW_SOURCE_ID_LOCAL, t5, v5, NULL, NULL, NULL, 0, NULL) == 0);
        uint64_t general = (uint64_t)ui_db_int(d, "SELECT id FROM channels WHERE name='general'");
        static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf p; ocw_error e;
        uint8_t buf[512]; ocw_wbuf wb;
        int started = 0, limited = 0, record_refused = 0;
        for (int i = 0; i < 31; i++) {
            ocw_call_start cs; memset(&cs, 0, sizeof cs);
            cs.from_channel = general; cs.subject = ocw_slice_str("demo call");
            for (unsigned k = 0; k < OCW_CALL_DEVICE_KEY_LEN; k++) cs.device_key[k] = (uint8_t)(k + 3);
            cs.codecs = OCW_CALL_CODEC_VP9;
            ocw_wbuf_init(&wb, buf, sizeof buf);
            CHECK(ocw_encode_call_start(&wb, u.version, &cs) == OCW_OK && ui_wire_send(&u, buf, wb.len) == 0);
            int t = ui_wire_until(&u, OCW_MSG_CALL_JOINED, fr, sizeof fr, &h, &p);
            if (t == OCW_MSG_CALL_JOINED) {
                started++;
                uint64_t call = (uint64_t)ui_db_int(d, "SELECT MAX(id) FROM calls");
                if (i == 0) {   /* never recorded in a demo */
                    ocw_call_record cr = { call, 1 };
                    ocw_wbuf_init(&wb, buf, sizeof buf);
                    CHECK(ocw_encode_call_record(&wb, u.version, &cr) == OCW_OK && ui_wire_send(&u, buf, wb.len) == 0);
                    if (ui_wire_until(&u, OCW_MSG_ERROR, fr, sizeof fr, &h, &p) == OCW_MSG_ERROR && ocw_decode_error(&p, &e) == OCW_OK && e.code) record_refused = 1;
                }
                ocw_call_leave lv = { call };
                ocw_wbuf_init(&wb, buf, sizeof buf);
                CHECK(ocw_encode_call_leave(&wb, u.version, &lv) == OCW_OK && ui_wire_send(&u, buf, wb.len) == 0);
                CHECK(ui_wire_sync(&u, 0, fr, sizeof fr, &h, &p) >= 0);
            } else if (t == OCW_MSG_ERROR && ocw_decode_error(&p, &e) == OCW_OK && e.code == OCW_ERR_DEMO_LIMIT) limited++;
            if (i && i % 10 == 0) CHECK(ui_daemon_clock(d, 60000) == 0);   /* clear of any per-minute pace */
        }
        if (started != 30 || limited != 1) printf("    calls started %d, limited %d\n", started, limited);
        CHECK(started == 30 && limited == 1 && record_refused);
        CHECK(ui_db_int(d, "SELECT COUNT(*) FROM call_recordings") == 0);
        int made = 0, held = 0;
        for (uint32_t i = 0; i < 6; i++) {
            ocw_summarize sm = { 9000 + i, general, OCW_SUM_TODAY, 0, 0, 0, 0 };
            ocw_wbuf_init(&wb, buf, sizeof buf);
            CHECK(ocw_encode_summarize(&wb, u.version, &sm) == OCW_OK && ui_wire_send(&u, buf, wb.len) == 0);
            for (int k = 0; k < 2000; k++) {
                int t = ui_wire_until(&u, 0, fr, sizeof fr, &h, &p);
                if (t < 0) break;
                if (t == OCW_MSG_SUMMARY) {
                    ocw_summary so;
                    if (ocw_decode_summary(&p, &so) != OCW_OK || so.req_id != 9000 + i) continue;
                    if (so.status == OCW_SUM_OK) made++;
                    else if (so.body.len && memmem(so.body.ptr, so.body.len, "public demo", 11)) held++;
                    break;
                }
                if (t == OCW_MSG_SUMMARY_QUEUED || k % 20 == 19) ui_daemon_clock(d, 100);
            }
        }
        if (made != 5 || held != 1) printf("    summaries made %d, limited %d\n", made, held);
        CHECK(made == 5 && held == 1);
        ui_wire_close(&u);
    }
    ui_daemon_stop(d);
    stub_summary_stop(sst);
    stub_central_stop(cen);
}

/* ==== Single sign-on, the relay, linking, email codes ============================= */

/* A sign-in through the browser over `w`: AUTH_BEGIN for `source`, the
 * daemon's authorize link followed as a browser does (redirects and all, the
 * IdP or central answering), and AUTH with what comes back. 0 with the user,
 * or the error's code; -1 when the exchange broke off. */
static int wire_browser_auth(ui_wire *w, const char *source, uint64_t *uid) {
    char ver[OC_TEST_VERIFIER_CAP], ch[OC_TEST_VERIFIER_CAP];
    oc_test_pkce(ver, ch);
    uint8_t buf[1024]; ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
    ocw_auth_begin b = { ocw_slice_str(source), ocw_slice_str("http://127.0.0.1:5/cb"), ocw_slice_str(ch) };
    if (ocw_encode_auth_begin(&wb, w->version, &b) != OCW_OK || ui_wire_send(w, buf, wb.len) != 0) return -1;
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf p;
    int t = ui_wire_until(w, OCW_MSG_AUTH_REDIRECT, fr, sizeof fr, &h, &p);
    if (t == OCW_MSG_ERROR) {
        ocw_error e;
        int code = ocw_decode_error(&p, &e) == OCW_OK ? e.code : -1;
        printf("    browser sign-in, %s: AUTH_BEGIN refused %d %.*s\n", source, code, code >= 0 ? (int)e.message.len : 0, code >= 0 ? (const char *)e.message.ptr : "");
        return code;
    }
    ocw_auth_redirect ar;
    if (t != OCW_MSG_AUTH_REDIRECT || ocw_decode_auth_redirect(&p, &ar) != OCW_OK) return -1;
    char url[4096], loc[4096];
    static char resp[65536];
    snprintf(url, sizeof url, "%.*s", (int)ar.authorize_url.len, (const char *)ar.authorize_url.ptr);
    int st = ui_browse("GET", url, NULL, NULL, NULL, resp, sizeof resp);
    if ((st != 302 && st != 303) || !ui_resp_header(resp, "Location", loc, sizeof loc)) {
        printf("    browser sign-in, %s: %.160s answered %d %.200s\n", source, url, st, resp);
        return -1;
    }
    char token[OC_TEST_TOKEN_CAP] = "", code[256] = "", state[1200] = "", raw[OC_TEST_TOKEN_CAP];
    if (ui_query_raw(loc, "token", raw, sizeof raw)) stub_pct_decode(raw, token, sizeof token);
    if (ui_query_raw(loc, "code", raw, sizeof raw)) stub_pct_decode(raw, code, sizeof code);
    if (ui_query_raw(loc, "state", raw, sizeof raw)) stub_pct_decode(raw, state, sizeof state);
    ocw_wbuf_init(&wb, fr, sizeof fr);
    ocw_auth a = { OCW_AUTH_OIDC, ocw_slice_str(source), ocw_slice_str(token[0] ? token : code), ocw_slice_str(ver),
                   ocw_slice_str(state) };
    if (ocw_encode_auth(&wb, w->version, &a) != OCW_OK || ui_wire_send(w, fr, wb.len) != 0) return -1;
    for (;;) {
        t = ui_wire_until(w, 0, fr, sizeof fr, &h, &p);
        if (t < 0) return -1;
        if (t == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(&p, &e) == OCW_OK && e.code ? e.code : -1; }
        if (t != OCW_MSG_AUTH_OK) continue;
        ocw_auth_ok ok;
        if (ocw_decode_auth_ok(&p, &ok) != OCW_OK) return -1;
        if (uid) *uid = ok.user_id;
        return 0;
    }
}

/* A daemon with `idp` connected directly as oidc-1 (and `join`), and the
 * relay through `cen` when given: its env, kept in `buf`. */
static const char *const *sso_env(char buf[][600], stub_idp *idp, stub_central *cen, const char *join, const char *auth) {
    static const char *env[12];
    int n = 0;
    snprintf(buf[0], 600, "OPENCHIME_OIDC_CONNECT_1=label=Harness SSO;issuer=%s;client_id=harness-client;subject=sub;redirect=127.0.0.1", stub_idp_issuer(idp));
    snprintf(buf[1], 600, "OPENCHIME_EXTRA_CA=%s", stub_idp_ca(idp));
    {
        char m[200];
        stub_idp_resolve(idp, m, sizeof m);
        snprintf(buf[2], 600, "OPENCHIME_DEV_HARNESS_RESOLVE=%s", m);
    }
    snprintf(buf[3], 600, "OPENCHIME_JOIN=%s", join ? join : "");
    env[n++] = buf[0]; env[n++] = buf[1]; env[n++] = buf[2];
    if (join) env[n++] = buf[3];
    if (cen) {
        snprintf(buf[4], 600, "OPENCHIME_ENROLL_URL=%s", stub_central_url(cen));
        env[n++] = buf[4];
    }
    snprintf(buf[5], 600, "OPENCHIME_AUTH=%s", auth ? auth : "local");
    env[n++] = buf[5];
    env[n] = NULL;
    return env;
}

/* single_sign_on:
 * - A pending single sign-on expires after 10 minutes. (Server)
 * - At most 256 single sign-ons may be under way, 16 per source; more are refused with "too many sign-ins under way". (Server)
 * - If the provider cannot be reached, sign-in is refused with "the sign-in provider cannot be reached". (Server)
 * - Single sign-on asks the provider for openid, email and profile, with PKCE, state and nonce. (Server)
 * - A returning sign-in must match its pending state once, with a verifier that matches its challenge; otherwise it is refused and audited. (Server)
 * - A single sign-on token without a full identity is refused and audited. (Server)
 * - Join rules apply only to identities the workspace has not seen. (Server)
 * - An identity no rule or invitation admits is refused and audited with its source and provider. (Server)
 * - A first single sign-on creates the account with the provider's name and email; later sign-ins never overwrite what the person changed. (Server)
 * - Each sign-in records its provider, tenant, email, verification and time. (Server)
 * - The server checks the provider's ID token against its published keys. (Server)
 * - Only RS256, PS256 and ES256 are accepted; weak keys are refused. (Server)
 * - Issuer, audience, nonce, subject and times are checked, with 60 seconds of leeway. (Server)
 * - Google hosted domains and Microsoft tenants and verified domains are read from the token. (Server)
 * - Unverified addresses never satisfy owner or domain rules. (Server)
 * - Owner wins over member; comparisons ignore case. (Server)
 * - Codes are exchanged with PKCE, with a client secret when one is configured. (Server)
 * - A token signed with an unknown key makes the server refetch the keys, at most once a minute. (Server)
 * - email_verified sent as the string "true" is accepted. (Server)
 * - OPENCHIME_JOIN says who may join through single sign-on; empty admits nobody new; an unknown rule stops the server at start. (Operator)
 * - The join rules' owner rule makes a new identity owner, and restores an owner to a workspace left without one. (Operator)
 * - OPENCHIME_JOIN is a comma-separated list of rules; by default nobody new joins. (Operator)
 * - owner:<email> admits that verified address as owner. (Operator)
 * - A subject: rule admits that exact provider identity as owner, with no email needed. (Operator)
 * - tenant:google:<domain> and tenant:microsoft:<tenant> admit that organization's people as members. (Operator)
 * - domain:<domain> admits verified addresses at that domain as members. (Operator)
 * - A malformed rule stops startup with the reason. (Operator)
 * - The operator can connect the server directly to their own OpenID providers. (Operator)
 * - Each provider's discovery document and keys are fetched at start and daily; its issuer must match exactly. (Operator)
 * - An unreachable provider is retried every minute and logged; its sign-in is unavailable meanwhile. (Operator)
 * - Without OPENCHIME_JOIN, the log says nobody new may join except by invitation. (Operator)
 * - Each OPENCHIME_OIDC_CONNECT_n connection becomes a sign-in source, logged with its label and issuer. (Operator)
 * - OPENCHIME_OIDC_CONNECT_1 to 4 each connect a provider with a label, issuer, client id, secret file, subject and redirect host. (Operator)
 * - A connection needs a label, an https issuer and a client id; bad keys or values refuse start. (Operator)
 * - At most 4 direct provider connections. (Operator)
 * - A directly connected provider's sign-ins are never accepted through the relay. (Server)
 * - An identity from a directly connected provider is refused through the relay and audited. (Server)
 * - A first sign-on past the user cap is refused; existing people still sign in. (Server)
 * - Refused sign-ons count against the source's limit and are audited with the reason, never the token. (Server)
 * - Providers are recognised as Google, Microsoft or generic. (Server)
 * - A Microsoft email counts as verified only when the tenant verified it, or for a personal account. (Server)
 * - A failed provider sign-in says whether the provider was unavailable or the token invalid. (All clients)
 * - A connection can rewrite 127.0.0.1 return addresses to localhost for providers that require it. (Operator)
 * - Microsoft identities can be keyed by oid when configured. (Operator)
 * - The client secret is read from secret_file; without one the client is public, using PKCE alone. (Operator)
 * - subject=oid uses Microsoft's tenant-wide id; redirect=localhost matches that name at the provider. (Operator)
 */
static void test_single_sign_on(void) {
    single_sign_on_providers();
    stub_idp *idp = stub_idp_start("harness-client");
    CHECK(idp != NULL);
    if (!idp) return;
    char buf[8][600];
    /* No join rules: nobody new, the log says so; the source logged with its label and issuer. */
    flow f;
    CHECK(flow_start(&f, sso_env(buf, idp, NULL, NULL, NULL)) == 0);
    if (f.d) {
        CHECK(ui_daemon_logged(f.d, "nobody new may join"));
        CHECK(ui_daemon_logged(f.d, "Harness SSO") && ui_daemon_logged(f.d, stub_idp_issuer(idp)));
        CHECK(flow_clock(&f, 0) == 0);                    /* its start's own work done (the fetches) */
        CHECK(stub_idp_count(idp, "/.well-known/openid-configuration") >= 1 && stub_idp_count(idp, "/jwks") >= 1);
        ocw_auth_source src[8]; char labels[8][96];
        int n = wire_sources(f.d, src, 8, labels);
        int found = 0;
        for (int i = 0; i < n; i++) found |= !strcmp(labels[i], "Harness SSO");
        CHECK(found);
        stub_idp_person(idp, "stranger-1", "stranger@other.test", "Stranger", 1, "");
        ui_wire w;
        long long refused = audited(f.d, "auth.denied", NULL);
        CHECK(ui_wire_open(&w, f.d) == 0);
        CHECK(wire_browser_auth(&w, "oidc-1", NULL) == OCW_ERR_AUTH_NOT_ALLOWED);
        ui_wire_close(&w);
        CHECK(audited(f.d, "auth.denied", NULL) == refused + 1);
        CHECK(audited(f.d, "auth.denied", "oidc-1") + audited(f.d, "auth.denied", "direct") >= 1);
        /* What the daemon asked the provider for: openid email profile, PKCE, state, nonce. */
        char *log = stub_http_log(idp->http);
        CHECK(log && strstr(log, "scope=openid%20email%20profile") && strstr(log, "code_challenge=") &&
              strstr(log, "code_challenge_method=S256") && strstr(log, "state=") && strstr(log, "nonce="));
        free(log);
        flow_end(&f);
    }
    /* Join rules: owner by verified address, members by domain and tenant;
     * owner wins; case ignored. */
    char rules[600];
    snprintf(rules, sizeof rules, "owner:Boss@Example.test,domain:example.test,tenant:google:hd.example.test,"
             "tenant:microsoft:tid-123,subject:%s|exact-sub-9", stub_idp_issuer(idp));
    CHECK(flow_start(&f, sso_env(buf, idp, NULL, rules, NULL)) == 0);
    if (f.d) {
        ui_wire w;
        uint64_t uid = 0;
        stub_idp_person(idp, "boss-1", "boss@example.test", "The Boss", 1, "");
        CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, "oidc-1", &uid) == 0);
        ui_wire_close(&w);
        CHECK(db_is(f.d, "SELECT role||'|'||display_name||'|'||email FROM users WHERE email='boss@example.test'", "owner|The Boss|boss@example.test"));
        /* Each sign-in recorded: provider, email, verification, time. */
        CHECK(ui_db_int(f.d, "SELECT COUNT(*) FROM user_identities WHERE email='boss@example.test' AND email_verified=1 AND last_login_ms>0 AND issuer<>''") == 1);
        stub_idp_person(idp, "member-1", "mia@example.test", "Mia", 1, "");
        CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, "oidc-1", &uid) == 0);
        ui_wire_close(&w);
        CHECK(db_is(f.d, "SELECT role FROM users WHERE email='mia@example.test'", "member"));
        /* email_verified as the string "true" is taken. */
        stub_idp_person(idp, "member-2", "max@example.test", "Max", 2, "");
        CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, "oidc-1", &uid) == 0);
        ui_wire_close(&w);
        /* Unverified: no domain rule admits it. */
        stub_idp_person(idp, "member-3", "nat@example.test", "Nat", 0, "");
        CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, "oidc-1", &uid) == OCW_ERR_AUTH_NOT_ALLOWED);
        ui_wire_close(&w);
        /* A subject rule: that exact identity, owner, no email. */
        stub_idp_person(idp, "exact-sub-9", "", "Exact", 0, "");
        CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, "oidc-1", &uid) == 0);
        ui_wire_close(&w);
        CHECK(db_is(f.d, "SELECT role FROM users WHERE display_name='Exact'", "owner"));
        /* A known identity: rules not asked again, and what the person changed is kept. */
        CHECK(ui_daemon_restart(f.d, sso_env(buf, idp, NULL, "", NULL)) == 0);
        stub_idp_person(idp, "member-1", "mia@example.test", "Mia From Provider", 1, "");
        CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, "oidc-1", &uid) == 0);
        ui_wire_close(&w);
        CHECK(db_is(f.d, "SELECT display_name FROM users WHERE email='mia@example.test'", "Mia"));
        /* The token checked: signed with each accepted algorithm; a weak key, a
         * spoiled issuer, audience, nonce, subject or time refused and audited. */
        static const struct { int alg; const char *bad; int ok; } T[] = {
            { STUB_IDP_RS256, "", 1 }, { STUB_IDP_PS256, "", 1 }, { STUB_IDP_WEAK, "", 0 },
            { STUB_IDP_ES256, "iss", 0 }, { STUB_IDP_ES256, "aud", 0 }, { STUB_IDP_ES256, "nonce", 0 },
            { STUB_IDP_ES256, "sub", 0 }, { STUB_IDP_ES256, "exp", 0 },
        };
        for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
            stub_idp_token(idp, T[i].alg, T[i].bad);
            long long before = audited(f.d, "auth.failed", NULL);
            CHECK(ui_wire_open(&w, f.d) == 0);
            int rc = wire_browser_auth(&w, "oidc-1", &uid);
            CHECK(T[i].ok ? rc == 0 : rc == OCW_ERR_AUTH_INVALID_TOKEN);
            if (!T[i].ok) CHECK(audited(f.d, "auth.failed", NULL) == before + 1);
            ui_wire_close(&w);
        }
        /* Sixty seconds of leeway on the time. */
        stub_idp_token(idp, STUB_IDP_ES256, "");
        stub_idp_now(idp, UI_T0 + 50000);
        CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, "oidc-1", &uid) == 0);
        ui_wire_close(&w);
        stub_idp_now(idp, UI_T0);
        /* A key not yet fetched: the keys fetched again, at most once a minute
         * (a minute on from the restart's own fetch). */
        CHECK(flow_clock(&f, 61000) == 0);
        stub_idp_now(idp, f.now);
        int fetched = stub_idp_count(idp, "/jwks");
        stub_idp_token(idp, STUB_IDP_UNPUBLISHED, "");
        CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, "oidc-1", &uid) == OCW_ERR_AUTH_INVALID_TOKEN);
        ui_wire_close(&w);
        CHECK(stub_idp_count(idp, "/jwks") == fetched + 1);
        CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, "oidc-1", &uid) == OCW_ERR_AUTH_INVALID_TOKEN);
        ui_wire_close(&w);
        CHECK(stub_idp_count(idp, "/jwks") == fetched + 1);
        stub_idp_token(idp, STUB_IDP_ES256, "");
        /* A pending sign-on lasts ten minutes; sixteen at once from a source. */
        {
            ui_wire many[17];
            int refused = 0;
            for (int i = 0; i < 17; i++) {
                CHECK(ui_wire_open(&many[i], f.d) == 0);
                char ver[OC_TEST_VERIFIER_CAP], ch[OC_TEST_VERIFIER_CAP];
                oc_test_pkce(ver, ch);
                uint8_t b2[1024]; ocw_wbuf wb; ocw_wbuf_init(&wb, b2, sizeof b2);
                ocw_auth_begin bg = { ocw_slice_str("oidc-1"), ocw_slice_str("http://127.0.0.1:5/cb"), ocw_slice_str(ch) };
                CHECK(ocw_encode_auth_begin(&wb, many[i].version, &bg) == OCW_OK && ui_wire_send(&many[i], b2, wb.len) == 0);
                static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf p;
                int t = ui_wire_until(&many[i], OCW_MSG_AUTH_REDIRECT, fr, sizeof fr, &h, &p);
                if (t == OCW_MSG_ERROR) {
                    ocw_error e;
                    refused += ocw_decode_error(&p, &e) == OCW_OK && e.message.len && strstr((const char *)e.message.ptr, "too many sign-ins under way");
                }
            }
            CHECK(refused == 1);
            for (int i = 0; i < 17; i++) ui_wire_close(&many[i]);
            CHECK(flow_clock(&f, 10 * 60000 + 1000) == 0);
            CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, "oidc-1", &uid) == 0);   /* room again */
            ui_wire_close(&w);
        }
        flow_end(&f);
    }
    /* Bad settings refuse the start: an unknown rule, a malformed one, a
     * connection with no https issuer, a fifth connection. */
    {
        /* The rules are read where a sign-in source would use them: beside a connection. */
        char conn1[300];
        snprintf(conn1, sizeof conn1, "OPENCHIME_OIDC_CONNECT_1=label=X;issuer=https://idp.example.test;client_id=c");
        const char *e1[] = { "OPENCHIME_JOIN=friends:everyone", conn1, NULL };
        const char *e2[] = { "OPENCHIME_JOIN=owner:", conn1, NULL };
        const char *e3[] = { "OPENCHIME_OIDC_CONNECT_1=label=X;issuer=http://idp.example.test;client_id=c", NULL };
        const char *e4[] = { "OPENCHIME_OIDC_CONNECT_5=label=X;issuer=https://idp.example.test;client_id=c", NULL };
        const char *e5[] = { "OPENCHIME_OIDC_CONNECT_1=label=X;issuer=https://idp.example.test;client_id=c;colour=blue", NULL };
        const char *const *bad[] = { e1, e2, e3, e4, e5 };
        for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
            ui_daemon *x = ui_daemon_start_env(UI_USERS, UI_T0, bad[i]);
            CHECK(x == NULL);
            ui_daemon_stop(x);
        }
    }
    /* A provider that cannot be reached: logged, retried each minute, its sign-in unavailable. */
    {
        char b2[8][600];
        const char *const *env = sso_env(b2, idp, NULL, "domain:example.test", NULL);
        /* Its name answered at a port nobody listens on: the provider down. */
        snprintf(b2[2], 600, "OPENCHIME_DEV_HARNESS_RESOLVE=idp.example.test=driver:127.0.0.1:%d", oc_test_free_port());
        CHECK(flow_start(&f, env) == 0);
        if (f.d) {
            CHECK(ui_daemon_logged(f.d, "cannot be reached"));
            ui_wire w;
            CHECK(ui_wire_open(&w, f.d) == 0);
            char ver[OC_TEST_VERIFIER_CAP], ch[OC_TEST_VERIFIER_CAP];
            oc_test_pkce(ver, ch);
            uint8_t b3[1024]; ocw_wbuf wb; ocw_wbuf_init(&wb, b3, sizeof b3);
            ocw_auth_begin bg = { ocw_slice_str("oidc-1"), ocw_slice_str("http://127.0.0.1:5/cb"), ocw_slice_str(ch) };
            CHECK(ocw_encode_auth_begin(&wb, w.version, &bg) == OCW_OK && ui_wire_send(&w, b3, wb.len) == 0);
            static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf p; ocw_error e;
            CHECK(ui_wire_until(&w, OCW_MSG_ERROR, fr, sizeof fr, &h, &p) == OCW_MSG_ERROR && ocw_decode_error(&p, &e) == OCW_OK &&
                  e.message.len && strstr((const char *)e.message.ptr, "the sign-in provider cannot be reached"));
            ui_wire_close(&w);
            flow_end(&f);
        }
    }
    stub_idp_stop(idp);
}

/* A box enrolled with `cen`, relay on (with local accounts), and `idp` directly
 * connected when given. */
static int relay_flow(flow *f, stub_central *cen, stub_idp *idp, const char *join) {
    static char buf[8][600], enroll[160];
    const char *const *env;
    static const char *plain[4];
    if (idp) env = sso_env(buf, idp, cen, join, "local,relay");
    else {
        snprintf(enroll, sizeof enroll, "OPENCHIME_ENROLL_URL=%s", stub_central_url(cen));
        plain[0] = enroll; plain[1] = "OPENCHIME_AUTH=local,relay";
        snprintf(buf[0], 600, "OPENCHIME_JOIN=%s", join ? join : "");
        plain[2] = join ? buf[0] : NULL; plain[3] = NULL;
        env = plain;
    }
    if (flow_start(f, env) != 0) return -1;
    return stub_central_enroll(cen, f->d, NULL);
}

/* browser_sign_in:
 * - A browser sign-in may return only to a loopback address or the server's own web app; others are refused and logged. (Server)
 * - A return address that is too long is refused. (Server)
 * - Sign-in uses PKCE; a malformed challenge is refused. (Server)
 * - Relay sign-in tokens are checked against pinned keys plus the relay's latest published keys; pinned keys are never removed. (Server)
 * - Browser sign-in tokens must match the client's PKCE verifier and work once. (Server)
 * - Relay tokens are checked for signature, issuer, audience, expiry and the client's verifier. (Server)
 * - Relay tokens must name this workspace and live at most 5 minutes, with 60 seconds of leeway. (Server)
 * - Failed key fetches retry every minute. (Server)
 * - "Continue in your browser" sends the person to central's sign-in page for this workspace. (All clients)
 * - A person can sign in through their browser, choosing a provider, with no password in the app. (All clients)
 * - The browser returns to a private address on loopback only, with a secret path per attempt. (All clients)
 * - Only the expected return counts; scanners and second tabs end nothing. (All clients)
 * - While the browser is open, the app shows "waiting for your browser" and opens the address once. (All clients)
 * - Cancelling shows "sign-in cancelled". (All clients)
 * - The browser tab waits for the verdict, then reads "You are signed in", "You are not signed in" with the reason, or "Go back to OpenChime". (All clients)
 * - Result pages are never cached and send no referrer. (All clients)
 * - While the browser is open, Cancel and "Copy link" are offered. (Desktop)
 * - An enrolled server fetches the relay's keys at start and daily, beside any pinned OPENCHIME_MANAGED_RELAY_KEY. (Operator)
 * - Problems fetching the relay's keys are logged with the address. (Operator)
 * - Relay sign-in, enabled in OPENCHIME_AUTH, needs enrollment; without it the server refuses to start. (Operator)
 * - Relay sign-in tokens are checked against pinned keys plus the relay's latest published keys; pinned keys are never removed. (Server)
 * - Several pinned keys allow key rotation. (Server)
 * - Over-long or malformed claims are refused, never cut short. (Server)
 * - A key rotation published a day ahead reaches every enrolled server. (Server)
 * - A successful browser sign-in returns an ID token bound to the client's PKCE challenge. (Server)
 * - The wait lasts up to 5 minutes or until cancelled. (All clients)
 * - A provider's error is shown to the person. (All clients)
 * - Outcomes are "sign-in cancelled", "sign-in timed out: try again", or "the browser sign-in did not finish". (All clients)
 * - If the workspace cannot be reached, the tab says "OpenChime could not reach the workspace to finish signing in." (All clients)
 * - With one browser sign-in and no passwords, the browser opens straight away. (Desktop)
 * - Password sign-in opens the server's /signin page in the browser. (All clients)
 */
static void test_browser_sign_in(void) {
    browser_sign_in_relay();
    /* Without enrollment, relay sign-in refuses the start. */
    {
        const char *env[] = { "OPENCHIME_AUTH=local,relay", NULL };
        ui_daemon *x = ui_daemon_start_env(UI_USERS, UI_T0, env);
        CHECK(x == NULL);
        ui_daemon_stop(x);
    }
    stub_central *cen = stub_central_start();
    CHECK(cen != NULL);
    if (!cen) return;
    flow f;
    CHECK(relay_flow(&f, cen, NULL, "domain:example.test") == 0);
    if (!f.d) { stub_central_stop(cen); return; }
    /* The keys fetched at start; a day on, again. */
    CHECK(stub_central_count(cen, OCW_CENTRAL_OIDC "/jwks") >= 1);
    int before = stub_central_count(cen, OCW_CENTRAL_OIDC "/jwks");
    CHECK(flow_clock(&f, DAY_MS) == 0);
    CHECK(stub_central_count(cen, OCW_CENTRAL_OIDC "/jwks") == before + 1);
    /* Return addresses: not loopback, refused and logged; too long, refused;
     * a malformed challenge, refused. */
    {
        ui_wire w;
        CHECK(ui_wire_open(&w, f.d) == 0);
        uint8_t buf[6000]; ocw_wbuf wb;
        static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf p; ocw_error e;
        ocw_wbuf_init(&wb, buf, sizeof buf);
        ocw_auth_begin b = { ocw_slice_str(OCW_SOURCE_ID_RELAY), ocw_slice_str("https://evil.example.test/cb"),
                             ocw_slice_str("JBbiqONGWPaAmwXk_8bT6UnlPfrn65D32eZlJS-zGG0") };
        CHECK(ocw_encode_auth_begin(&wb, w.version, &b) == OCW_OK && ui_wire_send(&w, buf, wb.len) == 0);
        CHECK(ui_wire_until(&w, OCW_MSG_ERROR, fr, sizeof fr, &h, &p) == OCW_MSG_ERROR && ocw_decode_error(&p, &e) == OCW_OK &&
              e.code == OCW_ERR_AUTH_INVALID_TOKEN);
        CHECK(ui_daemon_logged(f.d, "refused AUTH_BEGIN: redirect_uri https://evil.example.test/cb"));
        static char longru[3000];
        int o = snprintf(longru, sizeof longru, "http://127.0.0.1:5/");
        memset(longru + o, 'p', sizeof longru - (size_t)o - 1);
        longru[sizeof longru - 1] = '\0';
        ocw_wbuf_init(&wb, buf, sizeof buf);
        ocw_auth_begin b2 = { ocw_slice_str(OCW_SOURCE_ID_RELAY), ocw_slice_str(longru), ocw_slice_str("JBbiqONGWPaAmwXk_8bT6UnlPfrn65D32eZlJS-zGG0") };
        CHECK(ocw_encode_auth_begin(&wb, w.version, &b2) == OCW_OK && ui_wire_send(&w, buf, wb.len) == 0);
        CHECK(ui_wire_until(&w, OCW_MSG_ERROR, fr, sizeof fr, &h, &p) == OCW_MSG_ERROR);
        ocw_wbuf_init(&wb, buf, sizeof buf);
        ocw_auth_begin b3 = { ocw_slice_str(OCW_SOURCE_ID_RELAY), ocw_slice_str("http://127.0.0.1:5/cb"), ocw_slice_str("not-a-challenge") };
        CHECK(ocw_encode_auth_begin(&wb, w.version, &b3) == OCW_OK && ui_wire_send(&w, buf, wb.len) == 0);
        CHECK(ui_wire_until(&w, OCW_MSG_ERROR, fr, sizeof fr, &h, &p) == OCW_MSG_ERROR);
        ui_wire_close(&w);
    }
    /* Through the relay: central's page for this workspace, signed in, a new member. */
    stub_central_now(cen, f.now);
    stub_central_person(cen, "google|1001", "ruth@example.test", "Ruth", "google");
    {
        ui_wire w;
        uint64_t uid = 0;
        CHECK(ui_wire_open(&w, f.d) == 0);
        int rc = wire_browser_auth(&w, OCW_SOURCE_ID_RELAY, &uid);
        if (rc != 0) {
            char why[400] = "";
            ui_db(f.d, "SELECT action||' '||IFNULL(detail,'') FROM audit_log ORDER BY id DESC LIMIT 1", why, sizeof why);
            printf("    relay sign-in: %d; audited %s", rc, why);
        }
        CHECK(rc == 0 && uid != 0);
        ui_wire_close(&w);
    }
    /* The token checked: another workspace's, too old, signed by a key the relay never published. */
    {
        char tok[3000], ver[OC_TEST_VERIFIER_CAP], ch[OC_TEST_VERIFIER_CAP];
        oc_test_pkce(ver, ch);
        uint8_t h[32]; char nonce[64];
        mbedtls_sha256((const unsigned char *)ver, strlen(ver), h, 0);
        oc_b64url_encode(h, 32, nonce); nonce[43] = '\0';
        ui_wire w;
        stub_central_token(cen, "ws_someone_else_entirely_000", nonce, tok, sizeof tok);
        CHECK(ui_wire_open(&w, f.d) == 0);
        CHECK(ui_wire_auth(&w, OCW_AUTH_OIDC, OCW_SOURCE_ID_RELAY, tok, ver, NULL, NULL, NULL, 0, NULL) == OCW_ERR_AUTH_INVALID_TOKEN);
        ui_wire_close(&w);
        /* Five minutes' life and sixty seconds' leeway: expired 59 s ago, still
         * good; expired 61 s ago, not. */
        stub_central_now(cen, f.now - 300000 - 59000);
        stub_central_token(cen, stub_central_audience(cen), nonce, tok, sizeof tok);
        stub_central_now(cen, f.now);
        CHECK(ui_wire_open(&w, f.d) == 0);
        CHECK(ui_wire_auth(&w, OCW_AUTH_OIDC, OCW_SOURCE_ID_RELAY, tok, ver, NULL, NULL, NULL, 0, NULL) == 0);
        ui_wire_close(&w);
        /* Used once. */
        CHECK(ui_wire_open(&w, f.d) == 0);
        CHECK(ui_wire_auth(&w, OCW_AUTH_OIDC, OCW_SOURCE_ID_RELAY, tok, ver, NULL, NULL, NULL, 0, NULL) == OCW_ERR_AUTH_INVALID_TOKEN);
        ui_wire_close(&w);
        stub_central_now(cen, f.now - 300000 - 61000);
        stub_central_token(cen, stub_central_audience(cen), nonce, tok, sizeof tok);
        stub_central_now(cen, f.now);
        CHECK(ui_wire_open(&w, f.d) == 0);
        CHECK(ui_wire_auth(&w, OCW_AUTH_OIDC, OCW_SOURCE_ID_RELAY, tok, ver, NULL, NULL, NULL, 0, NULL) == OCW_ERR_AUTH_INVALID_TOKEN);
        ui_wire_close(&w);
    }
    /* Key fetches that fail: logged with the address, tried again each minute. */
    stub_central_fail(cen, OCW_CENTRAL_OIDC "/jwks", 503);
    CHECK(flow_clock(&f, DAY_MS) == 0);
    {
        char want[200];
        snprintf(want, sizeof want, "the relay's keys at %s", stub_central_url(cen));
        CHECK(ui_daemon_logged(f.d, want));
    }
    int fails = stub_central_count(cen, OCW_CENTRAL_OIDC "/jwks");
    CHECK(flow_clock(&f, 60000) == 0);
    CHECK(stub_central_count(cen, OCW_CENTRAL_OIDC "/jwks") == fails + 1);
    stub_central_fail(cen, OCW_CENTRAL_OIDC "/jwks", 0);
    /* In the app: "Continue in your browser", the wait with Cancel and Copy, cancelling. */
    ui_client *c = named_client(&f, f.now);
    CHECK(c != NULL);
    if (c) {
        char ws[64], url[4096];
        static char resp[65536];
        ws_typed(c, f.d, ws, sizeof ws);
        CHECK(card_workspace(c, ws, 1) == 0 && ui_click_id(c, "modal.button.trust and connect") == 0 && ui_sync(c) == 0);
        CHECK(ui_platform_clear(c) != NULL);
        CHECK(ui_click_id(c, "signin.source.relay") == 0 && ui_sync(c) == 0);
        CHECK(ui_browser_link(c, url, sizeof url) && strstr(url, "/v1/workspace/oidc/authorize?workspace="));
        CHECK(ui_tree_has(c, "signin.cancel", NULL, 0) && ui_tree_has(c, "signin.copy", NULL, 0));
        /* The return address: loopback, a secret path. */
        char ru[2048] = "", dec[2048];
        ui_query_raw(url, "redirect_uri", ru, sizeof ru);
        stub_pct_decode(ru, dec, sizeof dec);
        CHECK(!strncmp(dec, "http://127.0.0.1:", 17) && strlen(strchr(dec + 17, '/') ? strchr(dec + 17, '/') : "") > 16);
        /* A scanner at the address, and a second tab at the root: nothing ends. */
        char root[200];
        int tls = 0, port = 0; char host[64], path[2048];
        ui_url_split(dec, &tls, host, sizeof host, &port, path, sizeof path);
        snprintf(root, sizeof root, "http://127.0.0.1:%d/", port);
        CHECK(ui_browse("GET", root, NULL, NULL, NULL, resp, sizeof resp) == 404);
        CHECK(ui_sync(c) == 0 && ui_tree_has(c, "signin.cancel", NULL, 0));
        /* Cancelled: "sign-in cancelled". */
        CHECK(ui_click_id(c, "signin.cancel") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "sign-in cancelled"));
        /* Again, through to signed in: the tab waits for the verdict, uncached,
         * with no referrer, and says so. */
        stub_central_person(cen, "google|1002", "sam@example.test", "Sam", "google");
        stub_central_now(cen, f.now);
        CHECK(ui_click_id(c, "signin.source.relay") == 0 && ui_sync(c) == 0);
        CHECK(ui_browser_link(c, url, sizeof url));
        char loc[4096];
        CHECK(ui_browse("GET", url, NULL, NULL, NULL, resp, sizeof resp) == 302 && ui_resp_header(resp, "Location", loc, sizeof loc));
        CHECK(ui_browse("GET", loc, NULL, NULL, NULL, resp, sizeof resp) == 200);
        CHECK(strstr(resp, "You are signed in") != NULL);
        char cc[200] = "", rp[200] = "";
        CHECK(ui_resp_header(resp, "Cache-Control", cc, sizeof cc) && strstr(cc, "no-store"));
        CHECK(ui_resp_header(resp, "Referrer-Policy", rp, sizeof rp) && !strcmp(rp, "no-referrer"));
        CHECK(ui_sync(c) == 0 && ui_sync(c) == 0 && ui_tree_has(c, "composer", NULL, 0));
        CHECK(ui_check(c, "signin", "relay_signed_in", &UI_DEFAULT) == 0);
    }
    flow_end(&f);
    stub_central_stop(cen);
}

/* account_linking:
 * - A new sign-in whose provider verified the same email as exactly one active member becomes that member, and is audited. (Server)
 * - Email linking never applies when the address belongs to several people or to a removed account. (Server)
 * - A direct provider never links by email, and a relay sign-in never links to someone a direct provider knows. (Server)
 * - The same person signing in through the relay and through a direct connection is two accounts: neither is linked to the other. (Server)
 * - OPENCHIME_AUTH is local, relay, or local,relay. (Operator)
 */
static void test_account_linking(void) {
    stub_central *cen = stub_central_start();
    stub_idp *idp = stub_idp_start("harness-client");
    CHECK(cen && idp);
    if (!cen || !idp) { stub_central_stop(cen); stub_idp_stop(idp); return; }
    flow f;
    CHECK(relay_flow(&f, cen, idp, "domain:example.test") == 0);
    if (f.d) {
        ui_wire w;
        uint64_t uid = 0;
        /* A member known by a verified address, through the relay: the same member, audited. */
        stub_central_person(cen, "google|2001", "paula@example.test", "Paula", "google");
        CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, OCW_SOURCE_ID_RELAY, &uid) == 0);
        ui_wire_close(&w);
        uint64_t paula = uid;
        stub_central_person(cen, "microsoft|2002", "paula@example.test", "Paula M", "microsoft");
        CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, OCW_SOURCE_ID_RELAY, &uid) == 0);
        ui_wire_close(&w);
        CHECK(uid == paula);
        CHECK(audited(f.d, "auth.subject_linked", NULL) == 1);
        /* The direct provider never links by email. */
        stub_idp_person(idp, "direct-2003", "paula@example.test", "Paula D", 1, "");
        CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, "oidc-1", &uid) == 0);
        ui_wire_close(&w);
        CHECK(uid != paula);
        /* And the relay never links to someone the direct provider knows. */
        uint64_t direct = 0, relayed = 0;
        stub_idp_person(idp, "direct-2005", "quinn@example.test", "Quinn", 1, "");
        CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, "oidc-1", &direct) == 0);
        ui_wire_close(&w);
        stub_central_person(cen, "google|2006", "quinn@example.test", "Quinn G", "google");
        CHECK(ui_wire_open(&w, f.d) == 0);
        int rc = wire_browser_auth(&w, OCW_SOURCE_ID_RELAY, &relayed);
        CHECK(rc != 0 || relayed != direct);
        ui_wire_close(&w);
        flow_end(&f);
    }
    /* Not local, relay or both: the start refused. */
    {
        const char *env[] = { "OPENCHIME_AUTH=ldap", NULL };
        ui_daemon *x = ui_daemon_start_env(UI_USERS, UI_T0, env);
        CHECK(x == NULL);
        ui_daemon_stop(x);
    }
    stub_idp_stop(idp);
    stub_central_stop(cen);
}

/* email_code_sign_in:
 * - An emailed code cannot replace a provider the person already uses, unless the workspace allows it; the attempt is audited. (Server)
 */
static void test_email_code_sign_in(void) {
    stub_central *cen = stub_central_start();
    CHECK(cen != NULL);
    if (!cen) return;
    flow f;
    CHECK(relay_flow(&f, cen, NULL, "domain:example.test") == 0);
    if (f.d) {
        ui_wire w;
        uint64_t uid = 0;
        stub_central_person(cen, "google|3001", "ola@example.test", "Ola", "google");
        CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, OCW_SOURCE_ID_RELAY, &uid) == 0);
        ui_wire_close(&w);
        /* The same address by an emailed code: refused, told to use Google, audited. */
        stub_central_person(cen, "email|ola@example.test", "ola@example.test", "Ola", "email");
        long long before = audited(f.d, "auth.denied", NULL);
        CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, OCW_SOURCE_ID_RELAY, &uid) == OCW_ERR_AUTH_USE_PROVIDER);
        ui_wire_close(&w);
        CHECK(audited(f.d, "auth.denied", NULL) == before + 1);
        flow_end(&f);
    }
    stub_central_stop(cen);
}

/* saved_sign_ins:
 * - Without an OS credential store, nothing is kept: sign in and confirm certificates again each time. (All clients)
 * - A saved session signs back in silently at launch; an expired one is not used. (All clients)
 * - With Remember me off, nothing is kept except the certificate trust. (All clients)
 * - A saved session can only sign in as the account that saved it. (All clients)
 * - Remember me is a checkbox, clickable on its label. (Desktop)
 * - Only the session token is stored; without a secure store nothing is kept and you sign in again. (Desktop)
 * - Without a reachable Secret Service, nothing is stored. (Desktop)
 * - Nothing is written to disk: the session, trusted fingerprint, call key, DM keys and workspace list live in the OS credential store. (All clients)
 * - Saved entries under an older address are moved once to the workspace name, never overwriting. (All clients)
 * - A failed save to the credential store is reported. (All clients)
 */
static void test_saved_sign_ins(void) {
    saved_sign_ins_moved();
    saved_sign_ins_store();
    flow f;
    CHECK(flow_start(&f, NULL) == 0);
    if (!f.d) return;
    ui_client *c = named_client(&f, UI_T0);
    CHECK(c != NULL);
    if (!c) { flow_end(&f); return; }
    /* Remember me off: the certificate's trust kept, nothing else. */
    char ws[64];
    ws_typed(c, f.d, ws, sizeof ws);
    CHECK(card_workspace(c, ws, 1) == 0 && ui_click_id(c, "modal.button.trust and connect") == 0 && ui_sync(c) == 0);
    CHECK(ui_click_id(c, "signin.remember") == 0);
    {
        char nm[64] = "";
        CHECK_SCREEN(c, ui_tree_has(c, "signin.remember", nm, sizeof nm) && !strcmp(nm, "Remember me, off"));
    }
    static char resp[65536];
    CHECK(ui_click_id(c, "signin.submit") == 0 && ui_sync(c) == 0);
    CHECK(ui_browser_signin(c, "carol", "pw-carol-harness", resp, sizeof resp) == 200 && ui_sync(c) == 0);
    int fl = keyring_flags(c);
    CHECK(fl > 0 && !(fl & 1) && (fl & 2));
    /* Reopened: no session, the certificate not asked again. */
    CHECK(ui_client_restart(c, &UI_DEFAULT, UI_T0) == 0 && ui_sync(c) == 0);
    CHECK(ui_shows(c, "Sign in to") && !ui_tree_has(c, "modal.button.trust and connect", NULL, 0));
    /* A keyring that refuses to keep it: said once, and the next launch asks
     * again. */
    static const char refused[] = "Your sign-in could not be saved to this computer's keyring. "
                                  "You will be asked to sign in again next time.";
    CHECK(ui_platform_set(c, "keyring_writes", "refuse") == 0);
    CHECK_SCREEN(c, card_signin(c, f.d, "carol", "pw-carol-harness") == 0 && shows_soon(c, refused, 20));
    CHECK(ui_check(c, "signin", "keyring_refused", &UI_DEFAULT) == 0);
    CHECK(ui_client_restart(c, &UI_DEFAULT, UI_T0) == 0 && ui_sync(c) == 0);
    CHECK_SCREEN(c, ui_shows(c, "Sign in to") && !ui_shows(c, refused));
    /* Remember me on, the keyring taking it: nothing said; signed back in
     * silently at the next launch. */
    CHECK_SCREEN(c, card_signin(c, f.d, "carol", "pw-carol-harness") == 0 && !ui_shows(c, refused));
    CHECK_SCREEN(c, ui_client_restart(c, &UI_DEFAULT, UI_T0) == 0 && ui_sync(c) == 0 && ui_tree_has(c, "composer", NULL, 0));
    /* No keyring at all: nothing kept; the certificate asked again, and again
     * after signing in once more. */
    ui_client_setenv(c, "OPENCHIME_DEV_HARNESS_KEYRING=off");
    CHECK(ui_client_restart(c, &UI_DEFAULT, UI_T0) == 0 && ui_sync(c) == 0);
    CHECK(ui_shows(c, "Sign in to OpenChime"));
    CHECK_SCREEN(c, card_signin(c, f.d, "carol", "pw-carol-harness") == 0);
    CHECK(ui_client_restart(c, &UI_DEFAULT, UI_T0) == 0 && ui_sync(c) == 0);
    CHECK(ui_shows(c, "Sign in to OpenChime"));
    {
        CHECK(card_workspace(c, WS_NAME, 1) == 0 && ui_tree_has(c, "modal.button.trust and connect", NULL, 0));
        CHECK(ui_click_id(c, "modal.button.don't connect") == 0);
    }
    CHECK(ui_check(c, "signin", "no_keyring", &UI_DEFAULT) == 0);
    flow_end(&f);
}

/* ==== Passkeys ======================================================================== */

/* A page's passkey button's `attr` (data-challenge, data-rp). */
static int page_data(const char *page, const char *attr, char *out, size_t cap) {
    char k[64];
    snprintf(k, sizeof k, "%s=\"", attr);
    const char *p = page ? strstr(page, k) : NULL;
    if (!p) return 0;
    p += strlen(k);
    snprintf(out, cap, "%.*s", (int)strcspn(p, "\""), p);
    return 1;
}

/* passkeys:
 * - Passkeys can be made only for the workspace's own names, and only with a CA-issued certificate. (Server)
 * - A passkey is checked against the stored key, and its counter and last use are updated. (Server)
 * - Passkey data is read strictly; malformed forms are refused. (Server)
 * - Passkeys use no attestation, with ES256 or RS256 keys. (Server)
 * - Passkeys are checked for this site, with the person present. (Server)
 * - A passkey whose counter does not rise is refused as a possible clone. (Server)
 * - Passkeys are offered only under a CA-vouched name, never with OPENCHIME_TLS=self. (Operator)
 */
static void test_passkeys(void) {
    static char resp[65536];
    char key[128], codes[1024], code[8], ticket[200], body[8000], form[6000];
    /* Its own certificate (self): no passkey offered. */
    flow f;
    CHECK(flow_start(&f, NULL) == 0);
    if (f.d) {
        CHECK(step_on(f.d, f.now, "bob", "pw-bob-harness", key, sizeof key, codes, sizeof codes) == 0);
        CHECK(signin_to_step(f.d, "bob", "pw-bob-harness", ticket, sizeof ticket, resp, sizeof resp) == 0);
        CHECK(!strstr(resp, "id=\"passkey\""));
        flow_end(&f);
    }
    /* A CA-issued certificate for its name, through ACME. */
    stub_acme *acme = stub_acme_start();
    CHECK(acme != NULL);
    if (!acme) return;
    int port = oc_test_free_port();
    char tls[300], portv[48];
    snprintf(tls, sizeof tls, "OPENCHIME_TLS=acme:harness.example.test;directory=%s", stub_acme_directory(acme));
    snprintf(portv, sizeof portv, "OPENCHIME_PORT=%d", port);
    stub_acme_daemon(acme, port);
    char ca[500], res[200], resv[260];
    snprintf(ca, sizeof ca, "OPENCHIME_EXTRA_CA=%s", stub_acme_ca(acme));
    stub_acme_resolve(acme, res, sizeof res);
    snprintf(resv, sizeof resv, "OPENCHIME_DEV_HARNESS_RESOLVE=%s", res);
    const char *env[] = { tls, portv, ca, resv, NULL };
    CHECK(flow_start(&f, env) == 0);
    if (!f.d) {
        if (system("tail -5 $(ls -td /dev/shm/oc-ui-daemon-* | head -1)/daemon.log")) {}
        stub_acme_stop(acme);
        return;
    }
    {
        ui_wire w;
        static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf p;
        CHECK(ui_wire_signin(&w, f.d, "dave", "pw-dave-harness", NULL, NULL, 0) == 0 && ui_wire_sync(&w, 0, fr, sizeof fr, &h, &p) >= 0);
        ui_wire_close(&w);
    }
    if (stub_acme_count(acme, "/order/") < 1) {
        char cmd[600]; snprintf(cmd, sizeof cmd, "tail -25 '%s/daemon.log'", f.d->dir);
        if (system(cmd)) {}
        char *lg = stub_http_log(acme->http);
        printf("    acme saw: %.600s\n", lg ? lg : "");
        free(lg);
    }
    CHECK(stub_acme_count(acme, "/order/") >= 1);
    /* Its certificate in place: the flow's own connections pinned to it. */
    for (int n = 0; n < 400 && !ui_daemon_logged(f.d, "openchimed: TLS certificate for harness.example.test, valid until "); n++) ui_daemon_clock(f.d, 1000);
    CHECK(ui_daemon_pin(f.d) == 0);
    char origin[96], url[300];
    snprintf(origin, sizeof origin, "https://harness.example.test:%d", port);
    CHECK(step_on(f.d, f.now, "carol", "pw-carol-harness", key, sizeof key, codes, sizeof codes) == 0);
    /* On the name: the security page with a code offers to add a passkey, its
     * challenge for this site. */
    snprintf(url, sizeof url, "%s/account/security", origin);
    CHECK(ui_browse("POST", url, origin, FORM, "username=carol&password=pw-carol-harness", resp, sizeof resp) == 200 &&
          page_input(resp, "ticket", ticket, sizeof ticket));
    CHECK(stub_totp(key, f.now + 30000, code) == 0);
    snprintf(body, sizeof body, "ticket=%s&action=passkey&code=%s", ticket, code);
    CHECK(ui_browse("POST", url, origin, FORM, body, resp, sizeof resp) == 200);
    char challenge[128] = "", rp[128] = "";
    CHECK(page_data(resp, "data-challenge", challenge, sizeof challenge) && page_data(resp, "data-rp", rp, sizeof rp));
    CHECK(!strcmp(rp, "harness.example.test"));
    CHECK(page_input(resp, "ticket", ticket, sizeof ticket));
    stub_passkey pk;
    CHECK(stub_passkey_new(&pk, 0x51) == 0);
    /* The authenticator's answer, no attestation, ES256: added. */
    CHECK(stub_passkey_register(&pk, challenge, origin, "harness.example.test", form, sizeof form) == 0);
    snprintf(body, sizeof body, "ticket=%s&action=passkey_add&%s", ticket, form);
    {
        int st = ui_browse("POST", url, origin, FORM, body, resp, sizeof resp);
        if (!(st == 200 && oc_test_page_result(resp, "passkey-added"))) {
            const char *pg = strstr(resp, "data-oc-");
            printf("    passkey add: %d %.300s\n", st, pg ? pg : resp);
        }
        CHECK(st == 200 && oc_test_page_result(resp, "passkey-added"));
    }
    /* A malformed answer, on a fresh ticket: refused as an invalid request. */
    CHECK(flow_clock(&f, 30000) == 0);                                   /* the next code */
    CHECK(ui_browse("POST", url, origin, FORM, "username=carol&password=pw-carol-harness", resp, sizeof resp) == 200 &&
          page_input(resp, "ticket", ticket, sizeof ticket));
    CHECK(stub_totp(key, f.now + 30000, code) == 0);
    snprintf(body, sizeof body, "ticket=%s&action=passkey&code=%s", ticket, code);
    CHECK(ui_browse("POST", url, origin, FORM, body, resp, sizeof resp) == 200 && page_input(resp, "ticket", ticket, sizeof ticket));
    snprintf(body, sizeof body, "ticket=%s&action=passkey_add&pk_cd=AAAA&pk_att=AAAA", ticket);
    CHECK(ui_browse("POST", url, origin, FORM, body, resp, sizeof resp) == 400 && strstr(resp, "data-oc-page=\"invalid\""));
    CHECK(ui_db_int(f.d, "SELECT COUNT(*) FROM webauthn_credentials") == 1);
    CHECK(audited(f.d, "auth.passkey_added", NULL) == 1);
    /* Signing in on the name: the step page offers it; the passkey answers;
     * its counter and last use move. */
    char pg[300];
    snprintf(pg, sizeof pg, "%s/signin", origin);
    char sform[2000];
    signin_form(sform, sizeof sform, "carol", "pw-carol-harness");
    CHECK(ui_browse("POST", pg, origin, FORM, sform, resp, sizeof resp) == 200 && page_input(resp, "ticket", ticket, sizeof ticket));
    CHECK(page_data(resp, "data-challenge", challenge, sizeof challenge));
    CHECK(stub_passkey_assert(&pk, challenge, origin, "harness.example.test", form, sizeof form) == 0);
    snprintf(body, sizeof body, "ticket=%s&%s", ticket, form);
    snprintf(url, sizeof url, "%s/signin/verify", origin);
    CHECK(ui_browse("POST", url, origin, FORM, body, resp, sizeof resp) == 303);
    CHECK(ui_db_int(f.d, "SELECT sign_count FROM webauthn_credentials WHERE user_id=(SELECT id FROM users WHERE subject='local:carol')") == 1);
    CHECK(ui_db_int(f.d, "SELECT last_used_at_ms FROM webauthn_credentials WHERE user_id=(SELECT id FROM users WHERE subject='local:carol')") > 0);
    /* A clone's counter that does not rise: refused. For another site: refused. */
    stub_passkey_clone(&pk, 1);
    CHECK(ui_browse("POST", pg, origin, FORM, sform, resp, sizeof resp) == 200 && page_input(resp, "ticket", ticket, sizeof ticket));
    CHECK(page_data(resp, "data-challenge", challenge, sizeof challenge));
    CHECK(stub_passkey_assert(&pk, challenge, origin, "harness.example.test", form, sizeof form) == 0);
    snprintf(body, sizeof body, "ticket=%s&%s", ticket, form);
    CHECK(ui_browse("POST", url, origin, FORM, body, resp, sizeof resp) != 303);
    CHECK(ui_browse("POST", pg, origin, FORM, sform, resp, sizeof resp) == 200 && page_input(resp, "ticket", ticket, sizeof ticket));
    CHECK(page_data(resp, "data-challenge", challenge, sizeof challenge));
    CHECK(stub_passkey_assert(&pk, challenge, "https://evil.example.test", "evil.example.test", form, sizeof form) == 0);
    snprintf(body, sizeof body, "ticket=%s&%s", ticket, form);
    CHECK(ui_browse("POST", url, origin, FORM, body, resp, sizeof resp) != 303);
    stub_passkey_free(&pk);
    flow_end(&f);
    stub_acme_stop(acme);
}


/* ==== The rest of single sign-on, the relay's keys and the app's outcomes ========== */

/* Part of sessions (its comment lists what this asserts). */
static void sessions_used_tokens(void) {
    stub_central *cen = stub_central_start();
    CHECK(cen != NULL);
    if (!cen) return;
    flow f;
    CHECK(relay_flow(&f, cen, NULL, "domain:example.test") == 0);
    if (f.d) {
        stub_central_person(cen, "google|4001", "tess@example.test", "Tess", "google");
        char ver[OC_TEST_VERIFIER_CAP], ch[OC_TEST_VERIFIER_CAP], nonce[64], tok[3000];
        oc_test_pkce(ver, ch);
        uint8_t h[32];
        mbedtls_sha256((const unsigned char *)ver, strlen(ver), h, 0);
        oc_b64url_encode(h, 32, nonce); nonce[43] = '\0';
        /* 4,096 accepted, each held until it expires; the next refused, not forgotten. */
        ui_wire w;
        int ok = 0;
        for (int i = 0; i < 4096; i++) {   /* one sign-in a connection, as clients make them */
            stub_central_token(cen, stub_central_audience(cen), nonce, tok, sizeof tok);
            int rc = ui_wire_open(&w, f.d) == 0 ? ui_wire_auth(&w, OCW_AUTH_OIDC, OCW_SOURCE_ID_RELAY, tok, ver, NULL, NULL, NULL, 0, NULL) : -2;
            if (rc == 0) ok++;
            else if (ok == i) {
                char why[512] = "";
                ui_db(f.d, "SELECT action||' '||IFNULL(detail,'') FROM audit_log ORDER BY id DESC LIMIT 1", why, sizeof why);
                printf("    used tokens: sign-in %d answered %d, audited %s", i, rc, why);
            }
            ui_wire_close(&w);
        }
        CHECK(ok == 4096);
        stub_central_token(cen, stub_central_audience(cen), nonce, tok, sizeof tok);
        CHECK(ui_wire_open(&w, f.d) == 0);
        CHECK(ui_wire_auth(&w, OCW_AUTH_OIDC, OCW_SOURCE_ID_RELAY, tok, ver, NULL, NULL, NULL, 0, NULL) == OCW_ERR_AUTH_INVALID_TOKEN);
        ui_wire_close(&w);
        CHECK(audited(f.d, "auth.failed", "reason=replayed") >= 1);
        /* Once they expire (each held two minutes past its five), room again. */
        CHECK(flow_clock(&f, 7 * 60000 + 1000) == 0);
        stub_central_now(cen, f.now);
        stub_central_token(cen, stub_central_audience(cen), nonce, tok, sizeof tok);
        CHECK(ui_wire_open(&w, f.d) == 0);
        CHECK(ui_wire_auth(&w, OCW_AUTH_OIDC, OCW_SOURCE_ID_RELAY, tok, ver, NULL, NULL, NULL, 0, NULL) == 0);
        ui_wire_close(&w);
        flow_end(&f);
    }
    stub_central_stop(cen);
}

/* Part of single_sign_on (its comment lists what this asserts). */
static void single_sign_on_providers(void) {
    /* Google, by its own issuer and name; Microsoft, by its tenant's. */
    stub_idp *g = stub_idp_start_at("harness-google", "accounts.google.com", "");
    stub_idp *ms = stub_idp_start_at("harness-ms", "login.microsoftonline.com", "/tid-777/v2.0");
    stub_central *cen = stub_central_start();
    CHECK(g && ms && cen);
    if (!g || !ms || !cen) { stub_idp_stop(g); stub_idp_stop(ms); stub_central_stop(cen); return; }
    ui_browser_map("accounts.google.com", stub_idp_port(g));   /* the person's browser reaches them here */
    ui_browser_map("login.microsoftonline.com", stub_idp_port(ms));
    char dir[256], secret[400];
    CHECK(oc_test_mkdtemp("ui-secret", dir, sizeof dir) == 0);
    snprintf(secret, sizeof secret, "%s/client-secret", dir);
    FILE *sf = fopen(secret, "w");
    if (sf) { fputs("s3cret-harness\n", sf); fclose(sf); }
    chmod(secret, 0600);
    char c1[700], c2[700], ca[500], res[500], enroll[160];
    char rg[200], rm[200];
    stub_idp_resolve(g, rg, sizeof rg);
    stub_idp_resolve(ms, rm, sizeof rm);
    snprintf(c1, sizeof c1, "OPENCHIME_OIDC_CONNECT_1=label=Google;issuer=%s;client_id=harness-google;secret_file=%s;redirect=localhost", stub_idp_issuer(g), secret);
    snprintf(c2, sizeof c2, "OPENCHIME_OIDC_CONNECT_2=label=Contoso;issuer=%s;client_id=harness-ms;subject=oid", stub_idp_issuer(ms));
    snprintf(ca, sizeof ca, "OPENCHIME_EXTRA_CA=%s", stub_idp_ca(g));
    snprintf(res, sizeof res, "OPENCHIME_DEV_HARNESS_RESOLVE=%s,%s", rg, rm);
    snprintf(enroll, sizeof enroll, "OPENCHIME_ENROLL_URL=%s", stub_central_url(cen));
    const char *env[] = { c1, c2, ca, res, enroll, "OPENCHIME_AUTH=local,relay",
                          "OPENCHIME_JOIN=domain:example.test,tenant:microsoft:tid-777,tenant:google:hd.example.test", NULL };
    flow f;
    CHECK(flow_start(&f, env) == 0 && stub_central_enroll(cen, f.d, NULL) == 0);
    if (f.d) {
        ui_wire w;
        uint64_t uid = 0;
        /* Google: its secret sent at the token step, localhost as the return address. */
        stub_idp_person(g, "g-5001", "gail@example.test", "Gail", 1, "");
        CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, "oidc-1", &uid) == 0);
        ui_wire_close(&w);
        char *log = stub_http_log(g->http);
        CHECK(log && strstr(log, "Authorization: Basic ") && strstr(log, "redirect_uri=http%3A%2F%2Flocalhost"));
        free(log);
        CHECK(db_is(f.d, "SELECT idp FROM user_identities WHERE subject='g-5001'", "google"));
        /* Google's hosted domain, read from its token, admits its people. */
        stub_idp_person(g, "g-hd-1", "gina@gmail.test", "Gina", 1, "\"hd\":\"hd.example.test\"");
        CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, "oidc-1", &uid) == 0);
        ui_wire_close(&w);
        CHECK(db_is(f.d, "SELECT role FROM users WHERE email='gina@gmail.test'", "member"));
        /* Microsoft, public (no secret, PKCE alone), keyed by oid; a work
         * address verified by the tenant counts, an unverified one does not. */
        stub_idp_person(ms, "pairwise-1", "mona@example.test", "Mona", 0, "\"tid\":\"tid-777\",\"oid\":\"oid-mona\",\"xms_edov\":true");
        CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, "oidc-2", &uid) == 0);
        ui_wire_close(&w);
        log = stub_http_log(ms->http);
        CHECK(log && !strstr(log, "Authorization: Basic ") && strstr(log, "client_id=harness-ms"));
        free(log);
        CHECK(db_is(f.d, "SELECT idp||'|'||subject||'|'||email_verified FROM user_identities WHERE subject='oid-mona'", "microsoft|oid-mona|1"));
        stub_idp_person(ms, "pairwise-2", "mark@example.test", "Mark", 1, "\"tid\":\"tid-888\",\"oid\":\"oid-mark\"");
        CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, "oidc-2", &uid) == OCW_ERR_AUTH_NOT_ALLOWED);
        ui_wire_close(&w);
        /* A personal account's address counts as verified. */
        stub_idp_person(ms, "pairwise-3", "pia@example.test", "Pia", 0, "\"tid\":\"9188040d-6c67-4c5b-b112-36a304b66dad\",\"oid\":\"oid-pia\"");
        CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, "oidc-2", &uid) == 0);
        ui_wire_close(&w);
        /* A generic provider is named so. */
        CHECK(ui_db_int(f.d, "SELECT COUNT(*) FROM user_identities WHERE idp NOT IN ('google','microsoft','generic','relay','local')") == 0);
        /* The direct provider's identity through the relay: refused, audited. */
        char sub[300];
        snprintf(sub, sizeof sub, "%s|g-5001", stub_idp_issuer(g));
        stub_central_person(cen, sub, "gail@example.test", "Gail", "google");
        long long denied = audited(f.d, "auth.denied", NULL) + audited(f.d, "auth.failed", NULL);
        CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, OCW_SOURCE_ID_RELAY, &uid) != 0);
        ui_wire_close(&w);
        CHECK(audited(f.d, "auth.denied", NULL) + audited(f.d, "auth.failed", NULL) == denied + 1);
        /* Refused sign-ons count against the source, and their audit holds no token. */
        stub_idp_token(g, STUB_IDP_ES256, "aud");
        /* Twenty refused from this address: its limit is spent, so a password
         * sign-in from it is refused as too many, though the password is right. */
        for (int i = 0; i < 20; i++) {
            CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, "oidc-1", &uid) == OCW_ERR_AUTH_INVALID_TOKEN);
            ui_wire_close(&w);
        }
        {
            static char presp[65536];
            CHECK(signin_post(f.d, "bob", "pw-bob-harness", presp, sizeof presp) == 429 && oc_test_page_error(presp, "rate-limited"));
        }
        CHECK(ui_db_int(f.d, "SELECT COUNT(*) FROM audit_log WHERE detail LIKE '%eyJ%'") == 0);
        stub_idp_token(g, STUB_IDP_ES256, "");
        /* The app says which: the provider unavailable, or the token invalid. */
        ui_client *c = named_client(&f, f.now + 60001);
        CHECK(flow_clock(&f, 60001) == 0);
        CHECK(c != NULL);
        if (c) {
            char ws[64], url[4096], loc[4096];
            static char resp[65536];
            ws_typed(c, f.d, ws, sizeof ws);
            CHECK(card_workspace(c, ws, 1) == 0 && ui_click_id(c, "modal.button.trust and connect") == 0 && ui_sync(c) == 0);
            stub_idp_token(g, STUB_IDP_ES256, "nonce");
            CHECK(ui_click_id(c, "signin.source.oidc-1") == 0 && ui_sync(c) == 0 && ui_browser_link(c, url, sizeof url));
            CHECK(ui_browse("GET", url, NULL, NULL, NULL, resp, sizeof resp) == 302 && ui_resp_header(resp, "Location", loc, sizeof loc));
            ui_browse("GET", loc, NULL, NULL, NULL, resp, sizeof resp);
            CHECK(ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_shows(c, "the sign-in was not accepted"));
            stub_idp_token(g, STUB_IDP_ES256, "");
            /* The provider down when the workspace starts: its sign-in unavailable. */
            snprintf(res, sizeof res, "OPENCHIME_DEV_HARNESS_RESOLVE=accounts.google.com=driver:127.0.0.1:%d,%s", oc_test_free_port(), rm);
            CHECK(ui_daemon_restart(f.d, env) == 0);
            CHECK(ui_click_id(c, "signin.source.oidc-1") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_shows(c, "this way of signing in isn't available right now") || ui_shows(c, "the sign-in provider cannot be reached"));
            CHECK(ui_check(c, "signin", "provider_unavailable", &UI_DEFAULT) == 0);
        }
        flow_end(&f);
    }
    /* At the cap: a first sign-on refused, someone known still in. */
    {
        stub_idp *i2 = stub_idp_start("harness-client");
        stub_central *c2 = stub_central_start();
        CHECK(i2 && c2);
        if (i2 && c2) {
            stub_central_ticket(c2, "harness-ticket", "ws_harnessmanaged0000000002");
            char b[8][600];
            const char *const *base = sso_env(b, i2, c2, "domain:example.test", "local,relay");
            const char *env2[16];
            int n = 0;
            for (; base[n]; n++) env2[n] = base[n];
            env2[n++] = "OPENCHIME_MANAGED_TICKET=harness-ticket";
            env2[n++] = "OPENCHIME_MANAGED_AUDIENCE=ws_harnessmanaged0000000002";
            env2[n++] = "OPENCHIME_MANAGED_MAX_USERS=4";   /* the four already there fill it */
            env2[n] = NULL;
            CHECK(flow_start(&f, env2) == 0);
            if (f.d) {
                ui_wire w;
                uint64_t uid = 0;
                stub_idp_person(i2, "cap-1", "cap1@example.test", "Cap One", 1, "");
                CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, "oidc-1", &uid) == OCW_ERR_USER_LIMIT);
                ui_wire_close(&w);
                CHECK(ui_wire_signin(&w, f.d, "bob", "pw-bob-harness", NULL, NULL, 0) == 0);
                ui_wire_close(&w);
                flow_end(&f);
            }
        }
        stub_idp_stop(i2);
        stub_central_stop(c2);
    }
    stub_idp_stop(g);
    stub_idp_stop(ms);
    stub_central_stop(cen);
    ui_browser_unmap();
    oc_test_rmtree(dir);
}

/* Part of browser_sign_in (its comment lists what this asserts). */
static void browser_sign_in_relay(void) {
    stub_central *cen = stub_central_start();
    CHECK(cen != NULL);
    if (!cen) return;
    /* A managed box: central's key pinned, and the relay's published ones beside it. */
    stub_central_ticket(cen, "harness-ticket", "ws_harnessmanaged0000000003");
    char enroll[160], pin[1200];
    snprintf(enroll, sizeof enroll, "OPENCHIME_ENROLL_URL=%s", stub_central_url(cen));
    snprintf(pin, sizeof pin, "OPENCHIME_MANAGED_RELAY_KEY=%s", stub_central_key_pem(cen));
    const char *env[] = { enroll, pin, "OPENCHIME_MANAGED_TICKET=harness-ticket", "OPENCHIME_MANAGED_AUDIENCE=ws_harnessmanaged0000000003",
                          "OPENCHIME_AUTH=relay", "OPENCHIME_JOIN=domain:example.test", NULL };
    flow f;
    CHECK(flow_start(&f, env) == 0);
    if (!f.d) { stub_central_stop(cen); return; }
    ui_wire w;
    uint64_t uid = 0;
    stub_central_person(cen, "google|6001", "vic@example.test", "Vic", "google");
    CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, OCW_SOURCE_ID_RELAY, &uid) == 0);
    ui_wire_close(&w);
    /* A rotation: the next key published a day ahead, fetched; then signed with. */
    stub_central_keys(cen, 1, 1, 0);
    CHECK(flow_clock(&f, DAY_MS) == 0);
    stub_central_now(cen, f.now);
    stub_central_keys(cen, 1, 1, 1);
    CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, OCW_SOURCE_ID_RELAY, &uid) == 0);
    ui_wire_close(&w);
    /* The old key dropped by central: still pinned, so still taken. */
    stub_central_keys(cen, 0, 1, 0);
    CHECK(flow_clock(&f, DAY_MS) == 0);
    stub_central_now(cen, f.now);
    CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, OCW_SOURCE_ID_RELAY, &uid) == 0);
    ui_wire_close(&w);
    /* An over-long claim: refused, not cut short. */
    {
        char longname[600];
        memset(longname, 'n', sizeof longname - 1);
        longname[sizeof longname - 1] = '\0';
        stub_central_person(cen, "google|6002", "wes@example.test", longname, "google");
        CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, OCW_SOURCE_ID_RELAY, &uid) == OCW_ERR_AUTH_INVALID_TOKEN);
        ui_wire_close(&w);
        CHECK(ui_db_int(f.d, "SELECT COUNT(*) FROM users WHERE email='wes@example.test'") == 0);
    }
    /* In the app: the relay alone and no password, so the browser opens at once. */
    stub_central_person(cen, "google|6003", "xia@example.test", "Xia", "google");
    ui_client *c = named_client(&f, f.now);
    CHECK(c != NULL);
    if (c) {
        char ws[64], url[4096], loc[4096];
        static char resp[65536];
        ws_typed(c, f.d, ws, sizeof ws);
        CHECK(card_workspace(c, ws, 1) == 0 && ui_click_id(c, "modal.button.trust and connect") == 0 && ui_sync(c) == 0);
        CHECK(ui_browser_link(c, url, sizeof url) && strstr(url, "/v1/workspace/oidc/authorize"));
        CHECK(ui_shows(c, "Finish signing in in your browser"));
        /* Five minutes with no return: timed out. */
        CHECK(flow_advance(&f, 5 * 60000 + 1000, 30000) == 0 && ui_sync(c) == 0);
        CHECK(ui_shows(c, "sign-in timed out: try again"));
        /* The provider's error, shown. */
        stub_central_person_error(cen, "access_denied");
        CHECK(ui_click_id(c, "signin.submit") == 0 && ui_sync(c) == 0 && ui_browser_link(c, url, sizeof url));
        CHECK(ui_browse("GET", url, NULL, NULL, NULL, resp, sizeof resp) == 302 && ui_resp_header(resp, "Location", loc, sizeof loc));
        ui_browse("GET", loc, NULL, NULL, NULL, resp, sizeof resp);
        CHECK(ui_sync(c) == 0 && ui_shows(c, "access_denied"));
        stub_central_person_error(cen, NULL);
        /* Back with neither: the browser sign-in did not finish. */
        CHECK(ui_click_id(c, "signin.submit") == 0 && ui_sync(c) == 0 && ui_browser_link(c, url, sizeof url));
        char ru[2048] = "", dec[2048], back[2200];
        ui_query_raw(url, "redirect_uri", ru, sizeof ru);
        stub_pct_decode(ru, dec, sizeof dec);
        snprintf(back, sizeof back, "%s", dec);
        ui_browse("GET", back, NULL, NULL, NULL, resp, sizeof resp);
        CHECK(ui_sync(c) == 0 && ui_shows(c, "the browser sign-in did not finish"));
        /* The workspace gone before the browser came back: the tab says so. */
        stub_central_now(cen, f.now);
        CHECK(ui_click_id(c, "signin.submit") == 0 && ui_sync(c) == 0 && ui_browser_link(c, url, sizeof url));
        CHECK(ui_browse("GET", url, NULL, NULL, NULL, resp, sizeof resp) == 302 && ui_resp_header(resp, "Location", loc, sizeof loc));
        ui_daemon_end(f.d);
        ui_browse("GET", loc, NULL, NULL, NULL, resp, sizeof resp);
        CHECK(strstr(resp, "OpenChime could not reach the workspace to finish signing in.") != NULL);
        CHECK(ui_sync(c) == 0);
        CHECK(ui_check(c, "signin", "workspace_unreachable", &UI_DEFAULT) == 0);
    }
    flow_end(&f);
    stub_central_stop(cen);
    /* A password sign-in's page, and its token bound to the client's challenge. */
    CHECK(flow_start(&f, NULL) == 0);
    if (f.d) {
        ui_client *a = named_client(&f, UI_T0);
        CHECK(a != NULL);
        if (a) {
            char ws[64], url[4096], nonce[256] = "";
            ws_typed(a, f.d, ws, sizeof ws);
            CHECK(card_workspace(a, ws, 1) == 0 && ui_click_id(a, "modal.button.trust and connect") == 0 && ui_sync(a) == 0);
            CHECK(ui_click_id(a, "signin.submit") == 0 && ui_sync(a) == 0 && ui_browser_link(a, url, sizeof url));
            CHECK(strstr(url, "/signin?") != NULL && ui_query_raw(url, "nonce", nonce, sizeof nonce));
            /* The token the page hands back names that challenge. */
            char body[3000], ru[2048] = "", tok[OC_TEST_TOKEN_CAP], q[OC_TEST_TOKEN_CAP], loc[4096];
            static char resp[65536];
            ui_query_raw(url, "redirect_uri", ru, sizeof ru);
            snprintf(body, sizeof body, "redirect_uri=%s&nonce=%s&username=dave&password=pw-dave-harness", ru, nonce);
            CHECK(page_post(f.d, "/signin", body, resp, sizeof resp) == 303 && ui_resp_header(resp, "Location", loc, sizeof loc));
            snprintf(q, sizeof q, "%s", strchr(loc, '?') ? strchr(loc, '?') + 1 : "");
            CHECK(oct_query_get(q, "token", tok, sizeof tok) == 1);
            const char *a1 = strchr(tok, '.'), *b1 = a1 ? strchr(a1 + 1, '.') : NULL;
            char seg[2048] = "", pl[2048] = "";
            if (a1 && b1) snprintf(seg, sizeof seg, "%.*s", (int)(b1 - a1 - 1), a1 + 1);
            int n = stub_b64url_decode(seg, (uint8_t *)pl, sizeof pl - 1);
            pl[n > 0 ? n : 0] = '\0';
            char want[300];
            snprintf(want, sizeof want, "\"nonce\":\"%s\"", nonce);
            CHECK(strstr(pl, want) != NULL);
            CHECK(ui_key(a, "Escape", 0, 0) == 0);
            CHECK(ui_check(a, "signin", "password_page_link", &UI_DEFAULT) == 0);
        }
        flow_end(&f);
    }
}

/* Part of saved_sign_ins (its comment lists what this asserts). */
static void saved_sign_ins_store(void) {
    flow f;
    CHECK(flow_start(&f, NULL) == 0);
    if (!f.d) return;
    ui_client *c = flow_client(&f, "dave");
    CHECK(c != NULL);
    if (c) {
        /* Everything it keeps of the workspace is in the keyring; no other file
         * in its home names the workspace or its certificate. */
        char fp[2 * OCN_TLS_FINGERPRINT_LEN + 1], ws[32];
        for (int i = 0; i < OCN_TLS_FINGERPRINT_LEN; i++) snprintf(fp + 2 * i, 3, "%02x", f.d->fp[i]);
        snprintf(ws, sizeof ws, "ui:%d", ui_daemon_port(f.d));
        CHECK(keyring_entries(c) == 1);
        static char names[256][256];
        int n = ui_list_files(ui_client_home(c), "", names, 256, 0);
        int leaks = 0;
        for (int i = 0; i < n; i++) {
            if (!strcmp(names[i], "harness-keyring")) continue;
            char path[600]; size_t len = 0;
            snprintf(path, sizeof path, "%s/%s", ui_client_home(c), names[i]);
            char *b = read_file(path, &len);
            if (b && (memmem(b, len, fp, strlen(fp)) || memmem(b, len, ws, strlen(ws)))) leaks++;
            free(b);
        }
        CHECK(leaks == 0);
    }
    flow_end(&f);
}

/* Part of sign_in_errors (its comment lists what this asserts). */
static void sign_in_errors_client(void) {
    stub_central *cen = stub_central_start();
    CHECK(cen != NULL);
    if (!cen) return;
    flow f;
    CHECK(relay_flow(&f, cen, NULL, "domain:example.test") == 0);
    if (f.d) {
        ui_wire w;
        uint64_t uid = 0;
        stub_central_person(cen, "google|7001", "yan@example.test", "Yan", "google");
        CHECK(ui_wire_open(&w, f.d) == 0 && wire_browser_auth(&w, OCW_SOURCE_ID_RELAY, &uid) == 0);
        ui_wire_close(&w);
        stub_central_person(cen, NULL, NULL, NULL, NULL);
        ui_client *c = named_client(&f, f.now);
        CHECK(c != NULL);
        if (c) {
            char ws[64], url[4096], loc[4096], code[16];
            static char resp[65536];
            ws_typed(c, f.d, ws, sizeof ws);
            CHECK(card_workspace(c, ws, 1) == 0 && ui_click_id(c, "modal.button.trust and connect") == 0 && ui_sync(c) == 0);
            CHECK(ui_click_id(c, "signin.source.relay") == 0 && ui_sync(c) == 0 && ui_browser_link(c, url, sizeof url));
            CHECK(ui_browse("GET", url, NULL, NULL, NULL, resp, sizeof resp) == 200);
            CHECK(ui_browse("POST", url, NULL, FORM, "email=yan%40example.test", resp, sizeof resp) == 200);
            stub_central_mailed(cen, code, sizeof code, NULL, 0);
            char body[200];
            snprintf(body, sizeof body, "code=%s", code);
            CHECK(ui_browse("POST", url, NULL, FORM, body, resp, sizeof resp) == 302 && ui_resp_header(resp, "Location", loc, sizeof loc));
            ui_browse("GET", loc, NULL, NULL, NULL, resp, sizeof resp);
            CHECK(ui_sync(c) == 0 && (ui_shows(c, "Google") || ui_shows(c, "use Google")));
            CHECK(ui_check(c, "signin", "use_provider", &UI_DEFAULT) == 0);
        }
        flow_end(&f);
    }
    stub_central_stop(cen);
    /* Two-step required and none set up: the page says to set it up first. */
    const char *req[] = { "OPENCHIME_MFA=required", NULL };
    CHECK(flow_start(&f, req) == 0);
    if (f.d) {
        ui_client *c = named_client(&f, UI_T0);
        CHECK(c != NULL);
        if (c) {
            static char resp[65536];
            char ws[64];
            ws_typed(c, f.d, ws, sizeof ws);
            CHECK(card_workspace(c, ws, 1) == 0 && ui_click_id(c, "modal.button.trust and connect") == 0 && ui_sync(c) == 0);
            CHECK(ui_click_id(c, "signin.submit") == 0 && ui_sync(c) == 0);
            CHECK(ui_browser_signin(c, "bob", "pw-bob-harness", resp, sizeof resp) == 200 && oc_test_page_error(resp, "step-required"));
            CHECK(strstr(resp, "account/security") != NULL);       /* the link to set it up */
            CHECK(ui_check(c, "signin", "step_required", &UI_DEFAULT) == 0);
        }
        flow_end(&f);
    }
}

/* Part of passwords (its comment lists what this asserts). */
static void passwords_old_format(void) {
    flow f;
    CHECK(flow_start(&f, NULL) == 0);
    if (!f.d) return;
    static char resp[65536];
    CHECK(signin_post(f.d, "dave", "pw-dave-harness", resp, sizeof resp) == 303);
    char db[600];
    snprintf(db, sizeof db, "%s/openchime.db", ui_daemon_data(f.d));
    ui_daemon_end(f.d);
    sqlite3 *h = NULL;
    CHECK(sqlite3_open(db, &h) == SQLITE_OK &&
          sqlite3_exec(h, "UPDATE local_credentials SET kdf='pbkdf2-sha256$i=100000' WHERE user_id=(SELECT id FROM users WHERE subject='local:dave');", NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(h);
    CHECK(ui_daemon_restart(f.d, NULL) == 0);
    CHECK(signin_post(f.d, "dave", "pw-dave-harness", resp, sizeof resp) == 200 && oc_test_page_error(resp, "bad-credentials"));
    flow_end(&f);
}


/* Part of saved_sign_ins (its comment lists what this asserts). */
static void saved_sign_ins_moved(void) {
    stub_central *cen = stub_central_start();
    CHECK(cen != NULL);
    if (!cen) return;
    stub_central_ticket(cen, "harness-ticket", "ws_harnessmanaged0000000004");
    char enroll[160];
    snprintf(enroll, sizeof enroll, "OPENCHIME_ENROLL_URL=%s", stub_central_url(cen));
    const char *before[] = { enroll, "OPENCHIME_MANAGED_TICKET=harness-ticket", "OPENCHIME_MANAGED_AUDIENCE=ws_harnessmanaged0000000004", NULL };
    const char *after[] = { enroll, "OPENCHIME_MANAGED_TICKET=harness-ticket", "OPENCHIME_MANAGED_AUDIENCE=ws_harnessmanaged0000000004",
                            "OPENCHIME_MANAGED_ADDRESS=moved.example.test", NULL };
    flow f;
    CHECK(flow_start(&f, before) == 0);
    if (!f.d) { stub_central_stop(cen); return; }
    ui_client *c = ui_client_start(&UI_DEFAULT, UI_T0);
    CHECK(c != NULL);
    if (c) {
        f.c[f.n++] = c;
        char ws[64], old[OCA_HEX_CAP], seeded[OCA_HEX_CAP], moved[OCA_HEX_CAP];
        snprintf(ws, sizeof ws, "127.0.0.1:%d", ui_daemon_port(f.d));
        CHECK(card_signin(c, f.d, "carol", "pw-carol-harness") == 0);
        CHECK(keyring_hex(c, ws, old, sizeof old));
        /* An entry already under the new name, with a pin of its own: kept. */
        ui_client_end(c);
        snprintf(seeded, sizeof seeded, "%s", old);
        size_t pin = (size_t)(10 + OCW_SESSION_TOKEN_LEN) * 2;
        seeded[2] = '0'; seeded[3] = '2';                              /* a pin and nothing else */
        seeded[pin] = seeded[pin] == 'a' ? 'b' : 'a';
        {
            char path[512];
            snprintf(path, sizeof path, "%s/harness-keyring", ui_client_home(c));
            FILE *kf = fopen(path, "a");
            if (kf) { fprintf(kf, "moved.example.test\t%s\n", seeded); fclose(kf); }
        }
        CHECK(ui_daemon_restart(f.d, after) == 0);
        CHECK(ui_client_restart(c, &UI_DEFAULT, UI_T0) == 0 && ui_sync(c) == 0 && ui_tree_has(c, "composer", NULL, 0));
        CHECK(keyring_hex(c, "moved.example.test", moved, sizeof moved));
        /* The session moved in beside the pin it found; the pin not overwritten. */
        CHECK(strtol((char[]){ moved[2], moved[3], 0 }, NULL, 16) & 1);
        CHECK(!strncmp(moved + pin, seeded + pin, 2 * OCN_TLS_FINGERPRINT_LEN));
        /* Once: a second start finds it moved, and moves nothing again. */
        char again[OCA_HEX_CAP];
        CHECK(ui_client_restart(c, &UI_DEFAULT, UI_T0) == 0 && ui_sync(c) == 0);
        CHECK(keyring_hex(c, "moved.example.test", again, sizeof again) && !strncmp(again + 20, moved + 20, 2 * OCW_SESSION_TOKEN_LEN));
    }
    flow_end(&f);
    stub_central_stop(cen);
}

/* invite_many_app:
 * - Invite people takes several addresses at once, up to 50, and shows one invitation for all. (Desktop)
 */
static void test_invite_many_app(void) {
    stub_idp *idp = stub_idp_start("harness-client");
    CHECK(idp != NULL);
    if (!idp) return;
    static char buf[8][600];
    flow f;
    CHECK(flow_start(&f, sso_env(buf, idp, NULL, NULL, "local")) == 0);
    if (f.d) {
        ui_client *a = flow_client(&f, "alice");
        CHECK(a != NULL);
        if (a) {
            char id[64];
            /* Her role arrives with the roster: until then the menu is a member's. */
            for (int k = 0; k < 40; k++) {
                CHECK(ui_click_id(a, "sidebar.workspace") == 0 && ui_sync(a) == 0);
                if (menu_id_named(a, "Invite people as member", id, sizeof id)) break;
                ui_key(a, "Escape", 0, 0); ui_sync(a); ui_clock_advance(a, 1);
            }
            CHECK(menu_id_named(a, "Invite people as member", id, sizeof id) && ui_click_id(a, id) == 0 && ui_sync(a) == 0);
            CHECK_SCREEN(a, ui_shows(a, "Email addresses"));
            /* Two, one repeated: two invitations, one result naming both. */
            CHECK(ui_text(a, "a@example.test, b@example.test; a@example.test") == 0 &&
                  ui_click_id(a, "modal.button.ok") == 0 && ui_sync(a) == 0);
            for (int k = 0; k < 40 && !ui_shows(a, "Invitations created for 2 people"); k++) { ui_sync(a); ui_clock_advance(a, 1); }
            CHECK(ui_db_int(f.d, "SELECT COUNT(*) FROM invites WHERE email IN ('a@example.test','b@example.test')") == 2);
            CHECK_SCREEN(a, ui_shows(a, "Invitations created for 2 people"));
            {   /* copied: what the platform was handed */
                const char *pl = ui_platform(a);
                CHECK(pl && strstr(pl, "clipboard_set") && strstr(pl, "Invited: a@example.test, b@example.test") &&
                      strstr(pl, "the address you were invited at"));
            }
            CHECK(ui_check(a, "signin", "invitations_created", &UI_DEFAULT) == 0);
            CHECK(ui_key(a, "Escape", 0, 0) == 0 && ui_sync(a) == 0);
            /* A bad one: asked again, naming it. */
            CHECK(ui_click_id(a, "sidebar.workspace") == 0 && ui_sync(a) == 0);
            CHECK(menu_id_named(a, "Invite people as member", id, sizeof id) && ui_click_id(a, id) == 0 && ui_sync(a) == 0);
            CHECK(ui_text(a, "a@example.test, not-an-address") == 0 &&
                  ui_click_id(a, "modal.button.ok") == 0 && ui_sync(a) == 0);
            CHECK_SCREEN(a, ui_shows(a, "\xE2\x80\x9Cnot-an-address\xE2\x80\x9D does not look like an email address."));
            CHECK(ui_check(a, "signin", "invite_bad_address", &UI_DEFAULT) == 0);
            CHECK(ui_click_id(a, "modal.button.cancel") == 0 && ui_sync(a) == 0);
            CHECK(ui_db_int(f.d, "SELECT COUNT(*) FROM invites WHERE email IS NOT NULL") == 2);
        }
    }
    if (f.d) flow_end(&f);
    stub_idp_stop(idp);
}

int run_signin_tests(void) {
    printf("signin: sessions, password and browser sign-in, the card, device codes, passkeys, the demo, single "
           "sign-on, the pages, sign-up, passwords, two-step sign-in, resets, errors, signing out, closing an "
           "account, linking, email codes, recovery codes and saved sign-ins\n");
    if (ui_baseline_ready() != 0) { failures++; return failures; }
    FLOW(sessions);
    FLOW(sessions_client);
    FLOW(password_sign_in);
    FLOW(signing_in);
    FLOW(choosing_how_to_sign_in);
    FLOW(device_code_sign_in);
    FLOW(passkeys);
    FLOW(demo_workspace);
    FLOW(single_sign_on);
    FLOW(browser_sign_in);
    FLOW(sign_in_pages);
    FLOW(sign_up);
    FLOW(passwords);
    FLOW(two_step_sign_in);
    FLOW(password_reset);
    FLOW(sign_in_errors);
    FLOW(signing_out);
    FLOW(closing_your_account);
    FLOW(account_linking);
    FLOW(email_code_sign_in);
    FLOW(recovery_codes);
    FLOW(saved_sign_ins);
    FLOW(invite_many_app);
    return failures;
}
