/* Administration and moderation (docs/details/FEATURES.md): the harness daemon
 * and the harness clients, one flow per feature, each asserting the behaviours
 * its comment lists on what the daemon sent, stored, audited or logged, the
 * client's tree or the frame's pixels (docs/details/TESTING.md §2.2c). */
#include "check.h"
#include "driver.h"
#include "flowkit.h"
#include "roomkit.h"
#include "testsignin.h"
#include "stubacme.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ocw/protocol.h"
#include "ocd/apppkg.h"
#include "ocd/tgz.h"

#include <fcntl.h>
#include <sqlite3.h>
#include <sys/mman.h>
#include <unistd.h>

static uint8_t g_fr[OCW_MAX_FRAME_SIZE];

/* `buf` sent on `p`, read to a frame of `want`: 0 with it in `*rr`, or the
 * ERROR's code (its words into `why`), or -1. */
static int exch(person *p, const uint8_t *buf, size_t len, uint16_t want, ocw_rbuf *rr, char *why, size_t wcap) {
    if (why && wcap) why[0] = '\0';
    if (ui_wire_send(&p->w, buf, len) != 0) return -1;
    for (int i = 0; i < 2000; i++) {
        ocw_header h;
        int t = ui_wire_until(&p->w, 0, g_fr, sizeof g_fr, &h, rr);
        if (t < 0) return -1;
        if (t == OCW_MSG_ERROR) {
            ocw_error e;
            if (ocw_decode_error(rr, &e) != OCW_OK) return -1;
            if (why && wcap) snprintf(why, wcap, "%.*s", (int)e.message.len, (const char *)e.message.ptr);
            return (int)e.code;
        }
        if (t == want) return 0;
    }
    return -1;
}

/* INVITE_USER by `p`: 0 with the token and what came with it, or the ERROR's code. */
static int invite(person *p, uint8_t role, const char *email, uint16_t uses, char *tok, size_t cap, ocw_invite_created *out, char *why, size_t wcap) {
    uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_invite_user m = { role, ocw_slice_str(email ? email : ""), uses };
    if (ocw_encode_invite_user(&w, p->w.version, &m) != OCW_OK) return -1;
    ocw_rbuf rr;
    int rc = exch(p, buf, w.len, OCW_MSG_INVITE_CREATED, &rr, why, wcap);
    if (rc) return rc;
    ocw_invite_created ic;
    if (ocw_decode_invite_created(&rr, &ic) != OCW_OK) return -1;
    if (out) *out = ic;
    snprintf(tok, cap, "%.*s", (int)ic.token.len, (const char *)ic.token.ptr);
    return 0;
}

/* LIST_INVITES by `p`: the count, entries into `e`; or -1. */
static int invites_of(person *p, ocw_invite_entry *e, uint16_t cap) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    if (ocw_encode_list_invites(&w, p->w.version) != OCW_OK) return -1;
    ocw_rbuf rr;
    if (exch(p, buf, w.len, OCW_MSG_INVITE_LIST, &rr, NULL, 0) != 0) return -1;
    uint16_t n = 0;
    return ocw_decode_invite_list(&rr, e, cap, &n) == OCW_OK ? (int)n : -1;
}

/* Sign-up with invitation `tok` as `user`: 0, or -1 with the page's words in `why`. */
static int signup(ui_daemon *d, const char *tok, const char *user, char *why, size_t wcap) {
    static char t[OC_TEST_TOKEN_CAP], v[OC_TEST_VERIFIER_CAP];
    return oc_test_signup("127.0.0.1", ui_daemon_port(d), d->fp, tok, user, "a-long-newcomer-passphrase", t, sizeof t, v, sizeof v, why, wcap);
}

static long long audited_n(ui_daemon *d, const char *action) {
    char sql[300];
    snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM audit_log WHERE action='%s'", action);
    return ui_db_int(d, sql);
}

/* invitations:
 * - An admin can invite a person with a role, a number of uses and an optional email. (All clients)
 * - A new invitation gives its token, role, expiry and uses. (All clients)
 * - A new invitation's token is shown once, with role, expiry and uses. (All clients)
 * - Invite and webhook tokens are shown as lowercase hex. (All clients)
 * - An invitation token is shown once and stored only hashed. (Server)
 * - An admin can list invitations and revoke one. (All clients)
 * - Open invitations list soonest-expiring first, with role, expiry, creator and uses. (All clients)
 * - Open invitations list up to 64, without tokens. (All clients)
 * - Revoking deletes the invitation and is audited. (Server)
 * - Invitations are audited with role and address. (Server)
 * - An invitation must be redeemed within 7 days. (Server)
 * - An expired or used-up invitation cannot be redeemed. (Server)
 * - An invitation can have several uses, or unlimited when set to 0. (All clients)
 * - Links with several uses make members only. (All clients)
 * - An invitation with several uses is a shareable link. (All clients)
 * - Owners and admins invite; only an owner invites admins and owners. (All clients)
 * - Inviting by email where nobody signs in by email is refused with "invite with a token instead". (All clients)
 * - An email invitation is refused where no provider sign-in could redeem it. (All clients)
 * - An email invitation needs a plausible address; pasted whitespace is trimmed. (All clients)
 * - Forbidden actions say "you are not allowed to do that". (All clients)
 */
static void test_invitations(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char tok[200], why[200];
    ocw_invite_created ic;
    /* An owner's: one use, a member; its token 64 lowercase hex, seven days, kept only as a hash. */
    CHECK(invite(&r.alice, OCW_ROLE_MEMBER, NULL, 1, tok, sizeof tok, &ic, why, sizeof why) == 0);
    {
        int hex = strlen(tok) == 64;
        for (const char *k = tok; *k; k++) hex = hex && (isdigit((unsigned char)*k) || (*k >= 'a' && *k <= 'f'));
        CHECK(hex && ic.role == OCW_ROLE_MEMBER && ic.uses == 1 && ic.expires_at >= r.f.now + 7ull * 86400000 - 60000);
        char sql[300];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM invites WHERE hex(token_hash) LIKE '%%%s%%' COLLATE NOCASE", tok);
        CHECK(ui_db_int(r.f.d, sql) == 0);                                     /* not the token itself */
    }
    CHECK(audited_n(r.f.d, "user.invite") >= 1);
    /* Redeemed once; a second use refused. */
    CHECK(signup(r.f.d, tok, "newone", why, sizeof why) == 0);
    CHECK(signup(r.f.d, tok, "another", why, sizeof why) != 0);
    /* A link for three, a member's; for three admins refused: links make members only. */
    char link[200];
    CHECK(invite(&r.alice, OCW_ROLE_MEMBER, NULL, 3, link, sizeof link, &ic, why, sizeof why) == 0 && ic.uses == 3);
    CHECK(invite(&r.alice, OCW_ROLE_ADMIN, NULL, 3, tok, sizeof tok, &ic, why, sizeof why) > 0);   /* refused */
    int made = 0;
    for (int k = 0; k < 4; k++) { char u[16]; snprintf(u, sizeof u, "linked%d", k); made += signup(r.f.d, link, u, why, sizeof why) == 0; }
    CHECK(made == 3);
    /* Unlimited (0). */
    char open[200];
    CHECK(invite(&r.alice, OCW_ROLE_MEMBER, NULL, 0, open, sizeof open, &ic, why, sizeof why) == 0 && ic.uses == 0);
    for (int k = 0; k < 5; k++) { char u[16]; snprintf(u, sizeof u, "open%d", k); CHECK(signup(r.f.d, open, u, why, sizeof why) == 0); }
    /* An admin invites members, not admins; a member invites nobody. */
    CHECK(invite(&r.dave, OCW_ROLE_MEMBER, NULL, 1, tok, sizeof tok, &ic, why, sizeof why) == 0);
    CHECK_RC(invite(&r.dave, OCW_ROLE_ADMIN, NULL, 1, tok, sizeof tok, &ic, why, sizeof why), OCW_ERR_FORBIDDEN);
    CHECK(!strcmp(ocw_error_text(OCW_ERR_FORBIDDEN), "you are not allowed to do that"));   /* what a client says of it */
    CHECK_RC(invite(&r.bob, OCW_ROLE_MEMBER, NULL, 1, tok, sizeof tok, &ic, why, sizeof why), OCW_ERR_FORBIDDEN);
    /* By email, here where nobody signs in by email: refused, said. */
    int rc = invite(&r.alice, OCW_ROLE_MEMBER, "erin@example.test", 1, tok, sizeof tok, &ic, why, sizeof why);
    CHECK(rc == OCW_ERR_INVITE_UNREDEEMABLE && strstr(why, "invite with a token instead"));
    rc = invite(&r.alice, OCW_ROLE_MEMBER, "not an address", 1, tok, sizeof tok, &ic, why, sizeof why);
    CHECK(rc == OCW_ERR_FORBIDDEN);                                              /* not an address at all */
    /* Listed soonest-expiring first, with role, creator and uses; no tokens; revoked, gone, audited. */
    CHECK(r.f.d && ui_daemon_clock(r.f.d, 60000) == 0);
    char later[200];
    CHECK(invite(&r.alice, OCW_ROLE_ADMIN, NULL, 1, later, sizeof later, &ic, why, sizeof why) == 0);
    ocw_invite_entry e[64];
    int n = invites_of(&r.alice, e, 64);
    CHECK(n >= 3);
    int sorted = 1;
    for (int k = 1; k < n; k++) sorted = sorted && e[k - 1].expires_at <= e[k].expires_at;
    CHECK(sorted && e[n - 1].role == OCW_ROLE_ADMIN && e[n - 1].created_by == r.alice.id && e[n - 1].uses == 1);
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_revoke_invite rv = { e[n - 1].invite_id };
        ocw_rbuf rr;
        CHECK(ocw_encode_revoke_invite(&w, r.alice.w.version, &rv) == OCW_OK && exch(&r.alice, buf, w.len, OCW_MSG_INVITE_REVOKED, &rr, NULL, 0) == 0);
    }
    CHECK(invites_of(&r.alice, e, 64) == n - 1 && audited_n(r.f.d, "invite.revoke") == 1);
    CHECK(signup(r.f.d, later, "revoked", why, sizeof why) != 0);
    /* Seven days on: expired, refused. */
    char soon[200];
    CHECK(invite(&r.alice, OCW_ROLE_MEMBER, NULL, 1, soon, sizeof soon, &ic, why, sizeof why) == 0);
    CHECK(ui_daemon_clock(r.f.d, 7ull * 86400000 + 1000) == 0 && room_back(&r) == 0);
    CHECK(signup(r.f.d, soon, "toolate", why, sizeof why) != 0);
    room_close(&r);
}

/* SET_ROLE by `p`: 0 once USER_UPDATED comes, or the ERROR's code. */
static int set_role(person *p, uint64_t user, uint8_t role) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_role m = { user, role };
    ocw_rbuf rr;
    return ocw_encode_set_role(&w, p->w.version, &m) == OCW_OK ? exch(p, buf, w.len, OCW_MSG_USER_UPDATED, &rr, NULL, 0) : -1;
}

/* REMOVE_USER or ENABLE_USER by `p`: 0, or the ERROR's code. For ENABLE_USER the reset token into `tok`. */
static int remove_user(person *p, uint64_t user) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_remove_user m = { user };
    ocw_rbuf rr;
    return ocw_encode_remove_user(&w, p->w.version, &m) == OCW_OK ? exch(p, buf, w.len, OCW_MSG_USER_UPDATED, &rr, NULL, 0) : -1;
}

static int enable_user(person *p, uint64_t user, char *tok, size_t cap) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_enable_user m = { user };
    ocw_rbuf rr;
    tok[0] = '\0';
    if (ocw_encode_enable_user(&w, p->w.version, &m) != OCW_OK) return -1;
    int rc = exch(p, buf, w.len, OCW_MSG_CREDENTIAL_RESET, &rr, NULL, 0);
    if (rc) return rc;
    ocw_credential_reset cr;
    if (ocw_decode_credential_reset(&rr, &cr) != OCW_OK) return -1;
    snprintf(tok, cap, "%.*s", (int)cr.token.len, (const char *)cr.token.ptr);
    return 0;
}

/* roles_and_removal:
 * - An admin can set a person's role. (All clients)
 * - A role change takes effect on the person's devices at once. (All clients)
 * - Members cannot change roles. (All clients)
 * - Only an owner grants or removes the owner role, and can set any role. (All clients)
 * - An admin can only make or keep members, never touch admins or owners. (All clients)
 * - The last active owner cannot be demoted. (All clients)
 * - The person is told "@who made you an owner", "an admin" or "a member". (All clients)
 * - Role changes, and denied attempts, are audited. (Server)
 * - Only an active human owner or admin can perform admin actions. (Server)
 * - An admin can remove a person, and bring them back. (All clients)
 * - A removed person's connections are dropped, and everyone sees them deactivated. (All clients)
 * - A removed member cannot sign in by any route, but their messages keep their name. (Server)
 * - A removed member is refused as an invalid credential, so removal is not disclosed. (Server)
 * - A removed member's messages, files, reactions, pins and DMs are kept. (Server)
 * - Bringing a person back gives the admin a reset link for them to set a password. (All clients)
 * - Only an owner can bring back an admin or owner; it is audited. (All clients)
 * - A returning member gets back none of their channels, groups or drafts, only the default channel. (All clients)
 * - Owners and admins remove members; an admin cannot remove an admin or owner; the last owner cannot be removed; it is audited. (All clients)
 * - Owners and admins invite and remove members. (All clients)
 */
static void test_roles_and_removal(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[200];
    /* A member changes nothing; an admin makes members only; an owner anything. */
    CHECK_RC(set_role(&r.bob, r.carol.id, OCW_ROLE_ADMIN), OCW_ERR_FORBIDDEN);
    CHECK_RC(set_role(&r.dave, r.carol.id, OCW_ROLE_OWNER), OCW_ERR_FORBIDDEN);       /* owner: an owner's to give */
    CHECK_RC(set_role(&r.dave, r.alice.id, OCW_ROLE_MEMBER), OCW_ERR_FORBIDDEN);      /* not over an owner */
    CHECK(audited_n(r.f.d, "role.change.denied") >= 3);
    CHECK(set_role(&r.dave, r.carol.id, OCW_ROLE_ADMIN) == 0 && audited_n(r.f.d, "role.change") >= 1);   /* a member, made admin */
    CHECK_RC(set_role(&r.dave, r.carol.id, OCW_ROLE_MEMBER), OCW_ERR_FORBIDDEN);      /* now a peer: not his to touch */
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT) LIKE '%made you an admin.%'") == 1);   /* told, by name */
    /* At once on her own connection. */
    {
        ocw_header h; ocw_rbuf rr; ocw_user_updated u;
        CHECK(ui_wire_until(&r.carol.w, OCW_MSG_USER_UPDATED, g_fr, sizeof g_fr, &h, &rr) == OCW_MSG_USER_UPDATED &&
              ocw_decode_user_updated(&rr, &u) == OCW_OK && u.user_id == r.carol.id && u.role == OCW_ROLE_ADMIN);
    }
    /* The only owner: not demoted. */
    CHECK(set_role(&r.alice, r.alice.id, OCW_ROLE_ADMIN) != 0);
    /* Removed: dropped at once, refused as a wrong password, her messages still hers. */
    CHECK(chan_post(&r.bob, 1, "said before leaving") == 0);
    uint64_t said = newest_in(r.f.d, 1);
    ocw_channel_info side;
    CHECK(ch_create(&r.bob, "bobs", 1, &side) == 0);
    CHECK_RC(remove_user(&r.dave, r.carol.id), OCW_ERR_FORBIDDEN);                  /* an admin, not by an admin */
    CHECK(remove_user(&r.alice, r.bob.id) == 0);
    {
        static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf rr;
        int gone = 0;
        for (int i = 0; i < 2000 && !gone; i++) gone = ui_wire_until(&r.bob.w, 0, fr, sizeof fr, &h, &rr) < 0;
        CHECK(gone);
    }
    {
        char t[200], v[200], w2[200];
        int rc = oc_test_signin("127.0.0.1", ui_daemon_port(r.f.d), r.f.d->fp, "bob", "pw-bob-harness", t, sizeof t, v, sizeof v, w2, sizeof w2);
        char t2[200], v2[200], w3[200];
        int rc2 = oc_test_signin("127.0.0.1", ui_daemon_port(r.f.d), r.f.d->fp, "bob", "not-his-password", t2, sizeof t2, v2, sizeof v2, w3, sizeof w3);
        CHECK(rc != 0 && rc2 != 0 && !strcmp(w2, w3));                                   /* the same as a wrong password */
    }
    {
        char sql[200];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM messages WHERE id=%llu AND author_id=%llu", (unsigned long long)said, (unsigned long long)r.bob.id);
        CHECK(ui_db_int(r.f.d, sql) == 1);
    }
    CHECK(audited_n(r.f.d, "user.remove") >= 1);
    /* Back: a reset link for the admin to hand over; only the default channel. */
    char tok[200];
    CHECK(enable_user(&r.dave, r.bob.id, tok, sizeof tok) == 0 && strlen(tok) == 64);
    {
        char sql[300];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM channel_members WHERE user_id=%llu AND channel_id=%llu", (unsigned long long)r.bob.id, (unsigned long long)side.channel_id);
        CHECK(ui_db_int(r.f.d, sql) == 0);
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM channel_members WHERE user_id=%llu AND channel_id<>1", (unsigned long long)r.bob.id);
        CHECK(ui_db_int(r.f.d, sql) == 0);                                          /* none of his others */
    }
    /* An admin removed by the owner; brought back only by an owner. */
    CHECK(remove_user(&r.alice, r.carol.id) == 0);
    CHECK_RC(enable_user(&r.dave, r.carol.id, tok, sizeof tok), OCW_ERR_FORBIDDEN);
    CHECK(enable_user(&r.alice, r.carol.id, tok, sizeof tok) == 0);
    CHECK(audited_n(r.f.d, "user.enable") >= 2);
    (void)why;
    room_close(&r);
}

/* RESET_CREDENTIAL by `p`: 0 with the link's token, or the ERROR's code. */
static int reset_of(person *p, uint64_t user, uint8_t clear, char *tok, size_t cap) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_reset_credential m = { user, clear };
    ocw_rbuf rr;
    tok[0] = '\0';
    if (ocw_encode_reset_credential(&w, p->w.version, &m) != OCW_OK) return -1;
    int rc = exch(p, buf, w.len, OCW_MSG_CREDENTIAL_RESET, &rr, NULL, 0);
    if (rc) return rc;
    ocw_credential_reset cr;
    if (ocw_decode_credential_reset(&rr, &cr) != OCW_OK) return -1;
    snprintf(tok, cap, "%.*s", (int)cr.token.len, (const char *)cr.token.ptr);
    return 0;
}

static char g_resp[65536];
static int reset_page(ui_daemon *d, const char *tok, const char *pass) {
    char body[600];
    snprintf(body, sizeof body, "t=%s&password=%s&confirm=%s", tok, pass, pass);
    return page_post(d, "/account/reset", body, g_resp, sizeof g_resp) == 200 && strstr(g_resp, "data-oc-result=\"password-set\"") ? 0 : -1;   /* 0 once set */
}

static int signs_in(ui_daemon *d, const char *user, const char *pass) {
    static char t[OC_TEST_TOKEN_CAP], v[OC_TEST_VERIFIER_CAP], why[256];
    return oc_test_signin("127.0.0.1", ui_daemon_port(d), d->fp, user, pass, t, sizeof t, v, sizeof v, why, sizeof why) == 0;
}

/* resets:
 * - An admin can reset someone's password, optionally clearing their second step, and gets a reset link. (All clients)
 * - A reset link works once, for 24 hours. (All clients)
 * - A reset can also clear the account's second step. (All clients)
 * - Only an owner can reset an owner's or admin's password; admins reset members; denied attempts are audited. (Server)
 * - Issuing a reset is audited, and the link is stored only as a hash. (Server)
 * - A removed account can be reset for its return. (Server)
 */
static void test_resets(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char tok[200];
    /* An admin resets a member, not an owner; the owner an admin. */
    CHECK_RC(reset_of(&r.dave, r.alice.id, 0, tok, sizeof tok), OCW_ERR_FORBIDDEN);
    CHECK_RC(reset_of(&r.bob, r.carol.id, 0, tok, sizeof tok), OCW_ERR_FORBIDDEN);
    CHECK(reset_of(&r.alice, r.dave.id, 0, tok, sizeof tok) == 0 && strlen(tok) == 64);
    CHECK(reset_of(&r.dave, r.carol.id, 0, tok, sizeof tok) == 0);
    {
        char sql[300];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM audit_log WHERE detail LIKE '%%%s%%'", tok);
        CHECK(ui_db_int(r.f.d, sql) == 0);                                       /* never the link */
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action LIKE '%reset%'") >= 2);
    }
    /* Used once: the new password signs in, the old does not; the link again refused. */
    CHECK(reset_page(r.f.d, tok, "a+fresh+unrelated+passphrase") == 0);
    CHECK(signs_in(r.f.d, "carol", "a fresh unrelated passphrase") && !signs_in(r.f.d, "carol", "pw-carol-harness"));
    CHECK(reset_page(r.f.d, tok, "another+unrelated+passphrase") != 0);
    /* A day on: expired. */
    CHECK(reset_of(&r.dave, r.bob.id, 0, tok, sizeof tok) == 0);
    CHECK(ui_daemon_clock(r.f.d, 24ull * 3600 * 1000 + 1000) == 0);
    CHECK(reset_page(r.f.d, tok, "a+late+unrelated+passphrase") != 0);
    /* Removed, then reset for the return. */
    CHECK(remove_user(&r.alice, r.bob.id) == 0);
    CHECK(reset_of(&r.alice, r.bob.id, 1, tok, sizeof tok) == 0 && strlen(tok) == 64);
    room_close(&r);
}

/* alerts:
 * - A critical failure raises an alert; raising it again updates the same alert. (Server)
 * - Owners and admins get an alerts summary when they sign in. (All clients)
 * - Owners and admins see alert counts as soon as they sign in; nobody else does. (All clients)
 * - Owners and admins can list critical-failure alerts. (All clients)
 * - Each alert shows when it was first and last seen, how often, whether it is current or acknowledged, and its message. (All clients)
 * - Others are refused with "alerts are for owners and admins". (All clients)
 * - An alert can be acknowledged. (All clients)
 * - An admin can acknowledge one alert or all; acknowledging is audited. (All clients)
 * - Up to 100 alerts are listed; one or all can be acknowledged. (All clients)
 * - Alerts are listed newest first; access is judged on the role held now. (All clients)
 * - Every active owner and admin is told when alert counts change. (All clients)
 * - Owners and admins see the count of open and current alerts as it changes. (All clients)
 */
static void test_alerts(void) {
    stub_acme *acme = stub_acme_start();
    CHECK(acme != NULL);
    if (!acme) return;
    stub_acme_refuse(acme, 1);                                         /* the CA says no: certificates cannot be got */
    int port = oc_test_free_port();
    char tls[300], portv[48], ca[500], res[200], resv[260];
    snprintf(tls, sizeof tls, "OPENCHIME_TLS=acme:harness.example.test;directory=%s", stub_acme_directory(acme));
    snprintf(portv, sizeof portv, "OPENCHIME_PORT=%d", port);
    stub_acme_daemon(acme, port);
    snprintf(ca, sizeof ca, "OPENCHIME_EXTRA_CA=%s", stub_acme_ca(acme));
    stub_acme_resolve(acme, res, sizeof res);
    snprintf(resv, sizeof resv, "OPENCHIME_DEV_HARNESS_RESOLVE=%s", res);
    const char *env[] = { tls, portv, ca, resv, NULL };
    room r;
    CHECK(room_open(&r, env) == 0);
    if (r.f.d) {
        for (int k = 0; k < 400 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM alerts") == 0; k++) { synced(&r.alice); ui_daemon_clock(r.f.d, 5000); }
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM alerts") == 1);
        /* At sign-in: the counts for an admin, nothing for a member. */
        {
            ui_wire w; ocw_header h; ocw_rbuf rr; ocw_alerts_summary sm;
            CHECK(ui_wire_signin(&w, r.f.d, "dave", "pw-dave-harness", NULL, NULL, 0) == 0);
            CHECK(ui_wire_until(&w, OCW_MSG_ALERTS_SUMMARY, g_fr, sizeof g_fr, &h, &rr) == OCW_MSG_ALERTS_SUMMARY &&
                  ocw_decode_alerts_summary(&rr, &sm) == OCW_OK && sm.unacked == 1 && sm.current == 1);
            ui_wire_close(&w);
            CHECK(ui_wire_signin(&w, r.f.d, "bob", "pw-bob-harness", NULL, NULL, 0) == 0);
            CHECK(ui_wire_sync(&w, OCW_MSG_ALERTS_SUMMARY, g_fr, sizeof g_fr, &h, &rr) <= 0);
            ui_wire_close(&w);
        }
        /* Listed: when, how often, current, its words; a member refused. */
        uint8_t buf[64]; ocw_wbuf w; ocw_rbuf rr; ocw_alerts al; ocw_alert a[OCW_MAX_ALERTS];
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_alerts_list(&w, r.dave.w.version) == OCW_OK && exch(&r.dave, buf, w.len, OCW_MSG_ALERTS, &rr, NULL, 0) == 0 &&
              ocw_decode_alerts(&rr, &al, a, OCW_MAX_ALERTS) == OCW_OK && al.count == 1);
        CHECK(al.count == 1 && a[0].current && !a[0].acked && a[0].count >= 1 && a[0].first_ms <= a[0].last_ms && a[0].message.len > 0);
        uint32_t seen = al.count ? a[0].count : 0;
        char why[200];
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_alerts_list(&w, r.bob.w.version) == OCW_OK && exch(&r.bob, buf, w.len, OCW_MSG_ALERTS, &rr, why, sizeof why) == OCW_ERR_FORBIDDEN);
        CHECK(!strcmp(why, "alerts are for owners and admins"));
        /* Raised again: the same alert, counted on. */
        for (int k = 0; k < 400 && ui_db_int(r.f.d, "SELECT MAX(count) FROM alerts") <= (long long)seen; k++) { synced(&r.alice); ui_daemon_clock(r.f.d, 60000); }
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM alerts") == 1 && ui_db_int(r.f.d, "SELECT MAX(count) FROM alerts") > (long long)seen);
        /* Acknowledged: audited; every owner and admin told the new counts. */
        synced(&r.alice);
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_alert_ack ak = { 0 };                                          /* every one */
        CHECK(ocw_encode_alert_ack(&w, r.dave.w.version, &ak) == OCW_OK && exch(&r.dave, buf, w.len, OCW_MSG_ALERTS_SUMMARY, &rr, NULL, 0) == 0);
        {
            ocw_header h; ocw_alerts_summary sm;
            CHECK(ui_wire_until(&r.alice.w, OCW_MSG_ALERTS_SUMMARY, g_fr, sizeof g_fr, &h, &rr) == OCW_MSG_ALERTS_SUMMARY &&
                  ocw_decode_alerts_summary(&rr, &sm) == OCW_OK && sm.unacked == 0 && sm.current == 1);
        }
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action LIKE 'alert%'") >= 1);
        /* The role held now decides: carol made admin is answered. */
        CHECK(set_role(&r.alice, r.carol.id, OCW_ROLE_ADMIN) == 0);
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_alerts_list(&w, r.carol.w.version) == OCW_OK && exch(&r.carol, buf, w.len, OCW_MSG_ALERTS, &rr, NULL, 0) == 0);
        room_close(&r);
    }
    stub_acme_stop(acme);
}

/* blocks_audit_usage_storage:
 * - Owners and admins can see who has blocked whom; others are refused. (All clients)
 * - Owners and admins see every block, newest first, with blocker, blocked and since when. (All clients)
 * - Owners and admins can read the audit log, filtered by family, actor, action and time, 50 entries a page by default. (All clients)
 * - Each audit entry shows its time, actor, target, family, outcome, action, detail and channel. (All clients)
 * - Others are refused with "audit query denied". (All clients)
 * - The audit log pages by time, newest first, steady as new entries arrive. (All clients)
 * - An audit page holds 50 entries by default, at most 200. (All clients)
 * - Audit entries keep the actor's name, so they read correctly after the actor is removed. (Server)
 * - Fresh sign-ins are audited with how the person signed in; resuming a session is not. (Server)
 * - Usage only counts; it reads nothing anyone wrote. (Server)
 * - Signing in or resuming marks a member active for that UTC day. (Server)
 * - Usage covers 1 to 90 days. (All clients)
 * - Owners and admins can see usage over a number of days: daily and weekly counts and the busiest channels. (All clients)
 * - Others are refused with "usage is for owners and admins". (All clients)
 * - Usage shows active members per day over a chosen number of days. (All clients)
 * - Usage shows messages per day, not counting workspace notices or call events. (All clients)
 * - Usage shows active members per week. (All clients)
 * - Usage shows the ten busiest channels, never DMs. (All clients)
 * - A private channel's name appears in usage only to someone who is in it. (All clients)
 * - Owners and admins can delete others' messages. (All clients)
 * - Owners and admins can see disk space, attachment totals, what was reclaimed and when, the age limit, the reserve and whether eviction is on. (All clients)
 * - Others are refused with "storage status denied"; a role revoked mid-session takes effect at once. (All clients)
 * - Storage status shows live attachments and bytes, and counts reclaimed as orphaned, expired or evicted, with the last reclaim time. (All clients)
 */
static void test_blocks_audit_usage_storage(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    uint8_t buf[512]; ocw_wbuf w; ocw_rbuf rr; char why[200];
    /* Blocks: two, the newer first, for the admin; a member refused. */
    {
        ocw_set_block b1 = { r.carol.id, 1 }, b2 = { r.dave.id, 1 };
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_set_block(&w, r.bob.w.version, &b1) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
        CHECK(ui_daemon_clock(r.f.d, 1000) == 0);
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_set_block(&w, r.carol.w.version, &b2) == OCW_OK && quiet(&r.carol, buf, w.len) == 0);
        ocw_block_entry e[16]; uint16_t n = 0;
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_list_blocks(&w, r.dave.w.version) == OCW_OK && exch(&r.dave, buf, w.len, OCW_MSG_BLOCK_LIST, &rr, NULL, 0) == 0 &&
              ocw_decode_block_list(&rr, e, &n) == OCW_OK);
        CHECK(n == 2 && e[0].blocker_id == r.carol.id && e[0].blocked_id == r.dave.id && e[1].blocker_id == r.bob.id && e[0].since_ms >= e[1].since_ms);
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_list_blocks(&w, r.bob.w.version) == OCW_OK && exch(&r.bob, buf, w.len, OCW_MSG_BLOCK_LIST, &rr, NULL, 0) == OCW_ERR_FORBIDDEN);
    }
    /* The audit log: newest first, filtered; a page of 50 unless asked; at most 200; a member refused. */
    {
        static ocw_audit_entry e[OCW_AUDIT_PAGE_MAX]; uint16_t n = 0;
        ocw_audit_query q; memset(&q, 0, sizeof q);
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_audit_query(&w, r.alice.w.version, &q) == OCW_OK && exch(&r.alice, buf, w.len, OCW_MSG_AUDIT_PAGE, &rr, NULL, 0) == 0 &&
              ocw_decode_audit_page(&rr, e, OCW_AUDIT_PAGE_MAX, &n) == OCW_OK);
        int newest_first = n > 0;
        for (int k = 1; k < n; k++) newest_first = newest_first && e[k - 1].at_ms >= e[k].at_ms;
        CHECK(newest_first && n <= 50);
        int signin = 0;
        for (int k = 0; k < n; k++) if (e[k].action.len >= 4 && !memcmp(e[k].action.ptr, "auth", 4) && e[k].actor_name.len) signin = 1;
        CHECK(signin);                                                             /* the sign-ins, with how and by whom */
        q.family = 2;                                                              /* account */
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_audit_query(&w, r.alice.w.version, &q) == OCW_OK && exch(&r.alice, buf, w.len, OCW_MSG_AUDIT_PAGE, &rr, NULL, 0) == 0 &&
              ocw_decode_audit_page(&rr, e, OCW_AUDIT_PAGE_MAX, &n) == OCW_OK);
        int fam = 1;
        for (int k = 0; k < n; k++) fam = fam && e[k].family == 2;
        CHECK(fam);
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_audit_query(&w, r.bob.w.version, &q) == OCW_OK && exch(&r.bob, buf, w.len, OCW_MSG_AUDIT_PAGE, &rr, why, sizeof why) == OCW_ERR_FORBIDDEN && !strcmp(why, "audit query denied"));
    }
    /* Usage: active members today, messages by day, busiest channels; a private one she is not in unnamed. */
    {
        ocw_channel_info priv;
        CHECK(ch_create(&r.carol, "secret-plans", 0, &priv) == 0 && chan_post(&r.carol, priv.channel_id, "plans") == 0 && chan_post(&r.bob, 1, "hello") == 0);
        ocw_usage_req q = { 7 };
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_usage_req(&w, r.alice.w.version, &q) == OCW_OK && exch(&r.alice, buf, w.len, OCW_MSG_USAGE, &rr, NULL, 0) == 0);
        ocw_usage u; static ocw_usage_day d[OCW_USAGE_MAX_DAYS]; static ocw_usage_week wk[OCW_USAGE_MAX_WEEKS]; static ocw_usage_channel ch[OCW_USAGE_TOP_CHANNELS];
        CHECK(ocw_decode_usage(&rr, &u, d, wk, ch) == OCW_OK && u.days == 7 && u.n_days >= 1);
        CHECK(u.n_days >= 1 && d[u.n_days - 1].active >= 4 && d[u.n_days - 1].messages >= 2);
        int priv_unnamed = 0;
        for (int k = 0; k < u.n_channels; k++) if (ch[k].channel_id == priv.channel_id) priv_unnamed = ch[k].is_private && (ch[k].name.len == 0 || !memcmp(ch[k].name.ptr, "private channel", 15));
        CHECK(priv_unnamed);
        CHECK(u.n_weeks >= 1 && wk[u.n_weeks - 1].active >= 4 && u.n_channels <= 10);
        int dm_listed = 0;
        ocw_channel_info dm;
        CHECK(dm_with(&r.bob, r.carol.id, &dm) == 0 && chan_post(&r.bob, dm.channel_id, "a word in private") == 0);
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_usage_req(&w, r.alice.w.version, &q) == OCW_OK && exch(&r.alice, buf, w.len, OCW_MSG_USAGE, &rr, NULL, 0) == 0 && ocw_decode_usage(&rr, &u, d, wk, ch) == OCW_OK);
        for (int k = 0; k < u.n_channels; k++) dm_listed = dm_listed || ch[k].channel_id == dm.channel_id;
        CHECK(!dm_listed);
        /* Named for someone in it: carol, made admin. */
        CHECK(set_role(&r.alice, r.carol.id, OCW_ROLE_ADMIN) == 0);
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_usage_req(&w, r.carol.w.version, &q) == OCW_OK && exch(&r.carol, buf, w.len, OCW_MSG_USAGE, &rr, NULL, 0) == 0 && ocw_decode_usage(&rr, &u, d, wk, ch) == OCW_OK);
        int named = 0;
        for (int k = 0; k < u.n_channels; k++) if (ch[k].channel_id == priv.channel_id) named = ch[k].name.len == 12 && !memcmp(ch[k].name.ptr, "secret-plans", 12);
        CHECK(named);
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_usage_req(&w, r.bob.w.version, &q) == OCW_OK && exch(&r.bob, buf, w.len, OCW_MSG_USAGE, &rr, why, sizeof why) == OCW_ERR_FORBIDDEN && !strcmp(why, "usage is for owners and admins"));
        /* An admin deletes someone else's message. */
        uint64_t his = newest_in(r.f.d, 1);
        ocw_delete dl = { 1, his };
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_delete(&w, r.dave.w.version, &dl) == OCW_OK && quiet(&r.dave, buf, w.len) == 0);
        {
            char sql[160];
            snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM messages WHERE id=%llu AND deleted_at_ms IS NOT NULL", (unsigned long long)his);
            CHECK(ui_db_int(r.f.d, sql) == 1);
        }
        q.days = 91;                                                               /* past ninety: ninety */
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_usage_req(&w, r.alice.w.version, &q) == OCW_OK && exch(&r.alice, buf, w.len, OCW_MSG_USAGE, &rr, NULL, 0) == 0 &&
              ocw_decode_usage(&rr, &u, d, wk, ch) == OCW_OK && u.days == 90);
    }
    /* Storage: its figures for an admin; a member refused; an admin made member refused at once. */
    {
        uint64_t att = 0;
        CHECK(upload_as(&r.carol, 1, "a.txt", "text/plain", "hello", 5, &att) == 0);
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_storage_status_req(&w, r.dave.w.version) == OCW_OK && exch(&r.dave, buf, w.len, OCW_MSG_STORAGE_STATUS, &rr, NULL, 0) == 0);
        ocw_storage_status ss;
        CHECK(ocw_decode_storage_status(&rr, &ss) == OCW_OK && ss.attach_count >= 1 && ss.attach_bytes >= 5 && ss.total_bytes >= ss.avail_bytes);
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_storage_status_req(&w, r.bob.w.version) == OCW_OK && exch(&r.bob, buf, w.len, OCW_MSG_STORAGE_STATUS, &rr, why, sizeof why) == OCW_ERR_FORBIDDEN && !strcmp(why, "storage status denied"));
        CHECK(set_role(&r.alice, r.dave.id, OCW_ROLE_MEMBER) == 0);
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_storage_status_req(&w, r.dave.w.version) == OCW_OK && exch(&r.dave, buf, w.len, OCW_MSG_STORAGE_STATUS, &rr, why, sizeof why) == OCW_ERR_FORBIDDEN);
    }
    room_close(&r);
}

/* The first id in the tree starting `prefix`, into `id`: 1 when there is one. */
static int tree_prefix(ui_client *c, const char *prefix, char *id, size_t cap) {
    char *t = ui_tree(c), key[120];
    snprintf(key, sizeof key, "\"id\":\"%s", prefix);
    const char *k = t ? strstr(t, key) : NULL;
    if (k) snprintf(id, cap, "%.*s", (int)strcspn(k + 6, "\""), k + 6);
    free(t);
    return k != NULL;
}

/* A row's top in the tree, by id: -1 when absent. */
static int row_top(ui_client *c, const char *id) {
    int l, t, rr, b;
    return item_rect(c, id, &l, &t, &rr, &b) ? t : -1;
}

/* The members table's result line: "" when there is none. */
static const char *bulk_said(ui_client *c, char *nm, size_t cap) {
    nm[0] = '\0';
    for (int k = 0; k < 60; k++) {
        if (ui_tree_has(c, "admin.members.result", nm, cap) && strstr(nm, "changed") && !strstr(nm, "Changing")) return nm;
        ui_clock_advance(c, 100); ui_sync(c);
    }
    return nm;
}

/* The id of a toast's action `name` (named "<name>: <the toast>"), into `id`: 1 when one shows. */
static int toast_action_id(ui_client *c, const char *name, char *id, size_t cap) {
    char *t = ui_tree(c);
    int found = 0;
    for (const char *p = t; p && !found && (p = strstr(p, "\"id\":\"toast.")); p++) {
        const char *e = strchr(p + 6, '"');
        const char *nm = strstr(p, "\"name\":\"");
        if (!e || !nm || strncmp(e - 7, ".action", 7)) continue;
        if (!strncmp(nm + 8, name, strlen(name)) && nm[8 + strlen(name)] == ':') { snprintf(id, cap, "%.*s", (int)(e - (p + 6)), p + 6); found = 1; }
    }
    free(t);
    return found;
}

/* getting_started_app:
 * - An owner or admin sees "Set up your workspace" at the foot of the sidebar, its steps ticking themselves, with how many are done; it can be put away for good. (Desktop)
 * - A channel with no messages yet offers Add people, Add a description and Add a bookmark. (Desktop)
 * - When someone you invited joins, "<name> joined. Say hello?" offers Message, which opens a DM with them. (Desktop)
 */
static void test_getting_started_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *a = app_as(&r, "alice");
    CHECK(a != NULL);
    if (a) {
        char nm[300];
        for (int k = 0; k < 40 && !ui_tree_has(a, "checklist", nm, sizeof nm); k++) { ui_clock_advance(a, 100); ui_sync(a); }
        CHECK_SCREEN(a, ui_tree_has(a, "checklist", nm, sizeof nm) && strstr(nm, "Set up your workspace") &&
                        ui_tree_has(a, "checklist.step.0", nm, sizeof nm) && strstr(nm, "not done"));
        /* She makes a channel: its step ticks. */
        ocw_channel_info ch;
        CHECK(ch_create(&r.alice, "launch-plans", 1, &ch) == 0);
        for (int k = 0; k < 40 && !(ui_tree_has(a, "checklist.step.0", nm, sizeof nm) && strstr(nm, ", done")); k++) { ui_clock_advance(a, 100); ui_sync(a); }
        CHECK_SCREEN(a, ui_tree_has(a, "checklist.step.0", nm, sizeof nm) && strstr(nm, "Create a channel, done"));
        /* Empty, it offers what to set up first. */
        CHECK(open_conv(a, ch.channel_id) == 0);
        CHECK_SCREEN(a, ui_tree_has(a, "empty.add_people", NULL, 0) && ui_tree_has(a, "empty.description", NULL, 0) &&
                        ui_tree_has(a, "empty.bookmark", NULL, 0));
        CHECK(ui_check(a, "admin", "getting_started_new_channel", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(a, "empty.description") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_shows(a, "Channel description"));
        CHECK(ui_key(a, "Escape", 0, 0) == 0 && ui_sync(a) == 0);
        /* Someone she invites joins: she is asked to say hello, and Message opens the DM. */
        char tok[160], why[256];
        ocw_invite_created ic;
        CHECK(invite(&r.alice, OCW_ROLE_MEMBER, NULL, 1, tok, sizeof tok, &ic, why, sizeof why) == 0);
        int su = signup(r.f.d, tok, "dana", why, sizeof why);
        if (su != 0) printf("    sign-up refused: %s\n", why);
        CHECK(su == 0);
        char act[48] = "";
        for (int k = 0; k < 40 && !toast_action_id(a, "Message", act, sizeof act); k++) { ui_clock_advance(a, 100); ui_sync(a); }
        CHECK_SCREEN(a, act[0] && ui_shows(a, "dana joined. Say hello?"));
        CHECK(ui_check(a, "admin", "getting_started_hello", &UI_DEFAULT) == 0);
        CHECK(act[0] && ui_click_id(a, act) == 0 && ui_sync(a) == 0);
        long long dm = 0;
        for (int k = 0; k < 40 && (dm = ui_db_int(r.f.d, "SELECT COUNT(*) FROM channels c WHERE c.kind='dm' AND "
                     "EXISTS(SELECT 1 FROM channel_members m JOIN users u ON u.id=m.user_id WHERE m.channel_id=c.id AND u.subject='local:dana')")) < 1; k++) {
            ui_clock_advance(a, 100); ui_sync(a);
        }
        CHECK(dm == 1);
        /* Put away: gone, and for good. */
        CHECK(ui_click_id(a, "checklist.dismiss") == 0 && ui_sync(a) == 0);
        for (int k = 0; k < 40 && ui_tree_has(a, "checklist", NULL, 0); k++) { ui_clock_advance(a, 100); ui_sync(a); }
        CHECK_SCREEN(a, !ui_tree_has(a, "checklist", NULL, 0));
    }
    if (a) CHECK(ui_check(a, "admin", "getting_started_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* members_app:
 * - The admin console's Members tab lists everyone: name, email, role, status and last seen; each column sorts; the find box filters by name or email. (Desktop)
 * - Members select by click, Ctrl, Shift and select-all, and change role, deactivate or reactivate together, each by its own rules; the tab says how many changed and why any did not. (Desktop)
 * - The admin console's tabs wrap onto a second row when they do not fit, each keeping its label, so every tab can be reached. (Desktop)
 */
static void test_members_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *a = app_as(&r, "alice");
    CHECK(a != NULL);
    if (a) {
        char nm[300], ra[48], rb[48], rc[48], rd[48];
        snprintf(ra, sizeof ra, "admin.members.row.%llu", (unsigned long long)r.alice.id);
        snprintf(rb, sizeof rb, "admin.members.row.%llu", (unsigned long long)r.bob.id);
        snprintf(rc, sizeof rc, "admin.members.row.%llu", (unsigned long long)r.carol.id);
        snprintf(rd, sizeof rd, "admin.members.row.%llu", (unsigned long long)r.dave.id);
        CHECK(ui_click_id(a, "rail.admin") == 0 && ui_sync(a) == 0);
        /* Every tab in the window, Members among them. */
        static const char *const tabs[] = { "members", "storage", "audit", "invites", "groups", "alerts", "emoji", "usage", "blocks",
                                            "profile-fields", "agents", "connections", "webhooks" };
        int inside = 1;
        for (int k = 0; k < 13; k++) {
            char t[40]; int l, tp, rr, b;
            snprintf(t, sizeof t, "admin.tab.%s", tabs[k]);
            inside = inside && item_rect(a, t, &l, &tp, &rr, &b) && rr <= 1120 && rr > l;
        }
        CHECK_SCREEN(a, inside);
        CHECK(ui_click_id(a, "admin.tab.linkifiers") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_shows(a, "Linkifiers"));
        CHECK(ui_click_id(a, "admin.tab.members") == 0 && ui_sync(a) == 0);
        for (int k = 0; k < 40 && !ui_tree_has(a, rd, NULL, 0); k++) { ui_clock_advance(a, 100); ui_sync(a); }
        /* Everyone, by name; her own last seen known, as an owner's. */
        CHECK_SCREEN(a, ui_tree_has(a, ra, nm, sizeof nm) && strstr(nm, "Owner") && strstr(nm, "Active") && !strstr(nm, "Never"));
        CHECK(ui_tree_has(a, rd, nm, sizeof nm) && strstr(nm, "Admin"));
        CHECK(row_top(a, ra) < row_top(a, rb) && row_top(a, rb) < row_top(a, rc) && row_top(a, rc) < row_top(a, rd));
        CHECK(ui_check(a, "admin", "members", &UI_DEFAULT) == 0);
        /* Sorted again, reversed; by role, the owner first. */
        CHECK(ui_click_id(a, "admin.members.sort.name") == 0 && ui_sync(a) == 0);
        CHECK(row_top(a, rd) < row_top(a, ra));
        CHECK(ui_click_id(a, "admin.members.sort.role") == 0 && ui_sync(a) == 0);
        CHECK(row_top(a, ra) < row_top(a, rd) && row_top(a, rd) < row_top(a, rb));
        CHECK(ui_click_id(a, "admin.members.sort.name") == 0 && ui_sync(a) == 0);
        /* The find box: by name. */
        CHECK(ui_click_id(a, "admin.members.search") == 0 && ui_text(a, "car") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_tree_has(a, rc, NULL, 0) && !ui_tree_has(a, rb, NULL, 0));
        for (int k = 0; k < 3; k++) ui_key(a, "Backspace", 0, 0);
        CHECK(ui_sync(a) == 0 && ui_tree_has(a, rb, NULL, 0));
        /* Bob, then carol with Ctrl: both made admins, each by SET_ROLE. */
        CHECK(ui_click_id(a, rb) == 0 && ui_sync(a) == 0);
        {
            char cmd[160];
            snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"%s\",\"fx\":0.5,\"fy\":0.5,\"ctrl\":1}", rc);
            CHECK(ui_cmd(a, cmd, NULL, 0) == 0 && ui_sync(a) == 0);
        }
        CHECK_SCREEN(a, ui_shows(a, "2 selected"));
        CHECK(ui_check(a, "admin", "members_selected", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(a, "admin.members.make_admin") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, strcmp(bulk_said(a, nm, sizeof nm), "2 changed.") == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM users WHERE role='admin'") == 3);
        /* Shift: the range from bob to dave. */
        CHECK(ui_click_id(a, rb) == 0 && ui_sync(a) == 0);
        {
            char cmd[160];
            snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"%s\",\"fx\":0.5,\"fy\":0.5,\"shift\":1}", rd);
            CHECK(ui_cmd(a, cmd, NULL, 0) == 0 && ui_sync(a) == 0);
        }
        CHECK_SCREEN(a, ui_shows(a, "3 selected"));
        /* All, with herself, made members: she is the last owner, and is kept. */
        CHECK(ui_click_id(a, "admin.members.all") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_shows(a, "4 selected"));
        CHECK(ui_click_id(a, "admin.members.make_member") == 0 && ui_sync(a) == 0);
        bulk_said(a, nm, sizeof nm);
        CHECK_SCREEN(a, !strncmp(nm, "3 changed, 1 not:", 17));
        CHECK(ui_check(a, "admin", "members_refused", &UI_DEFAULT) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM users WHERE role='owner'") == 1 &&
              ui_db_int(r.f.d, "SELECT COUNT(*) FROM users WHERE role='admin'") == 0);
        /* Carol deactivated, then back. */
        CHECK(ui_click_id(a, "admin.members.all") == 0 && ui_sync(a) == 0 && ui_click_id(a, rc) == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_shows(a, "1 selected"));
        CHECK(ui_click_id(a, "admin.members.deactivate") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, strcmp(bulk_said(a, nm, sizeof nm), "1 changed.") == 0);
        char q[160];
        snprintf(q, sizeof q, "SELECT disabled FROM users WHERE id=%llu", (unsigned long long)r.carol.id);
        CHECK(ui_db_int(r.f.d, q) == 1);
        for (int k = 0; k < 20 && !(ui_tree_has(a, rc, nm, sizeof nm) && strstr(nm, "Deactivated")); k++) { ui_clock_advance(a, 100); ui_sync(a); }
        CHECK_SCREEN(a, ui_tree_has(a, rc, nm, sizeof nm) && strstr(nm, "Deactivated"));
        CHECK(ui_click_id(a, "admin.members.reactivate") == 0 && ui_sync(a) == 0);
        bulk_said(a, nm, sizeof nm);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, q) != 0; k++) { ui_clock_advance(a, 100); ui_sync(a); }
        CHECK(ui_db_int(r.f.d, q) == 0);
    }
    if (a) CHECK(ui_check(a, "admin", "members_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* console_app:
 * - Admin has tabs: Storage, Audit log, Invites, Groups, Alerts, Custom emoji, Usage, Blocks, Profile fields, Agents, AI clients, Webhooks. (Desktop)
 * - The admin view has tabs, including Usage. (Desktop)
 * - Each tab loads fresh when chosen. (Desktop)
 * - Invite people as member or admin. (Desktop)
 * - Password workspaces mint a link for One person, Up to 5, Up to 25, or Anyone with the link until it expires. (Desktop)
 * - The new invitation shows once. (Desktop)
 * - A new invitation copies the full text to send, with how to sign in, expiry and a web link. (Desktop)
 * - The invitation text names the workspace, how to sign in, the link then the token, how many uses, the expiry in UTC, and the role. (All clients)
 * - Each invite reads "Invite as <role>" or "Invite link, N of M used", with its expiry, creator and Revoke. (Desktop)
 * - Revoke asks "Revoke invite?" and warns it cannot be undone. (Desktop)
 * - Empty: "No invites outstanding. Workspace menu → Invite people." (Desktop)
 * - Filters: All, Admin, Account, Security, Moderation. (Desktop)
 * - Entries show time, actor or "system", action and target, failures in red. (Desktop)
 * - Disk shows "X free of Y", red under pressure, or "not measured (attachments in S3)", and "under pressure: uploads may be refused". (Desktop)
 * - Policy shows attachment expiry or "kept indefinitely", eviction, and the database reserve. (Desktop)
 * - "Reclaimed so far" counts abandoned, expired and evicted files, red after any eviction. (Desktop)
 * - Storage has Refresh and "Loading…". (Desktop)
 * - The storage panel has Refresh. (Desktop)
 * - Owners and admins see who blocks whom: "A blocks B — since <date>", or "Nobody has blocked anyone." (Desktop)
 * - Charts show active members by day and week and messages by day. (Desktop)
 * - Usage covers the last 7, 30 (default) or 90 days. (Desktop)
 * - Busiest channels show counts; private channels you are not in show as "private channel". (Desktop)
 */
static void test_console_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *a = app_as(&r, "alice");
    CHECK(a != NULL);
    if (a) {
        char id[64], clip[2000];
        /* The owner invites as member or admin; a link for up to five; shown once, its text copied. */
        CHECK(ui_click_id(a, "sidebar.workspace") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, menu_id_named(a, "Invite people as member", id, sizeof id) && menu_id_named(a, "Invite people as admin", id, sizeof id));
        CHECK(menu_id_named(a, "Invite people as member", id, sizeof id) && ui_click_id(a, id) == 0 && ui_sync(a) == 0);
        CHECK(ui_click_id(a, "form.0") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_shows(a, "One person") && ui_shows(a, "Up to 5") && ui_shows(a, "Up to 25") && ui_shows(a, "Anyone with the link"));
        CHECK(ui_click_id(a, "form.0.1") == 0 && ui_sync(a) == 0 && ui_click_id(a, "modal.button.ok") == 0 && ui_sync(a) == 0);
        CHECK(ui_check(a, "admin", "invite_shown_once", &UI_DEFAULT) == 0);
        CHECK(copied(a, clip, sizeof clip) && strstr(clip, "Harness") && strstr(clip, "UTC") && strstr(clip, "5"));
        CHECK(ui_key(a, "Escape", 0, 0) == 0 && ui_sync(a) == 0);
        /* The console: every tab; Invites lists the link with Revoke; revoked after asking; empty said. */
        CHECK(ui_click_id(a, "rail.admin") == 0 && ui_sync(a) == 0);
        static const char *const tabs[] = { "storage", "audit", "invites", "groups", "alerts", "emoji", "usage", "blocks", "profile-fields", "agents", "connections", "webhooks" };
        int all = 1;
        for (int k = 0; k < 12; k++) { char t[40]; snprintf(t, sizeof t, "admin.tab.%s", tabs[k]); all = all && ui_tree_has(a, t, NULL, 0); }
        CHECK_SCREEN(a, all && ui_shows(a, "Usage") && ui_shows(a, "AI clients"));
        CHECK(ui_click_id(a, "admin.tab.invites") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_shows(a, "Invite link, 0 of 5 used") && tree_prefix(a, "admin.invite.", id, sizeof id));
        CHECK(ui_check(a, "admin", "invites", &UI_DEFAULT) == 0);
        CHECK(tree_prefix(a, "admin.invite.", id, sizeof id) && ui_click_id(a, id) == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_shows(a, "Revoke invite?") && ui_tree_has(a, "modal.button.revoke", NULL, 0));
        CHECK(ui_click_id(a, "modal.button.revoke") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_shows(a, "No invites outstanding. Workspace menu \xE2\x86\x92 Invite people."));
        /* Audit: its filters and entries. */
        CHECK(ui_click_id(a, "admin.tab.audit") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_shows(a, "All") && ui_shows(a, "Admin") && ui_shows(a, "Account") && ui_shows(a, "Security") && ui_shows(a, "Moderation") && ui_shows(a, "invite.revoke"));
        CHECK(ui_check(a, "admin", "audit_log", &UI_DEFAULT) == 0);
        /* Usage: its charts, the last 30 days by default. */
        CHECK(ui_click_id(a, "admin.tab.usage") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_shows(a, "30 days"));
        CHECK(ui_check(a, "admin", "usage", &UI_DEFAULT) == 0);
        /* Storage: disk, policy, reclaimed, Refresh. */
        CHECK(ui_click_id(a, "admin.tab.storage") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_shows(a, "free of") && ui_shows(a, "kept indefinitely") && ui_shows(a, "Refresh") && ui_shows(a, "RECLAIMED SO FAR") && ui_shows(a, "abandoned"));
        /* Blocks: none; then one, as a sentence. */
        CHECK(ui_click_id(a, "admin.tab.blocks") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_shows(a, "Nobody has blocked anyone."));
        {
            uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_block bk = { r.carol.id, 1 };
            CHECK(ocw_encode_set_block(&w, r.bob.w.version, &bk) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
        }
        CHECK(ui_click_id(a, "admin.tab.storage") == 0 && ui_click_id(a, "admin.tab.blocks") == 0 && ui_sync(a) == 0);   /* fresh when chosen */
        CHECK_SCREEN(a, ui_shows(a, "bob blocks carol"));
        CHECK(ui_check(a, "admin", "blocks", &UI_DEFAULT) == 0);
    }
    /* An admin: members only. */
    ui_client *d = app_as(&r, "dave");
    CHECK(d != NULL);
    if (d) {
        char id[64];
        CHECK(ui_click_id(d, "sidebar.workspace") == 0 && ui_sync(d) == 0);
        CHECK_SCREEN(d, menu_id_named(d, "Invite people as member", id, sizeof id) && !menu_id_named(d, "Invite people as admin", id, sizeof id));
        CHECK(ui_key(d, "Escape", 0, 0) == 0 && ui_check(d, "admin", "console_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    }
    room_close(&r);
}

/* usage_heavy_app:
 * - The Usage tab shows the heavy work's memory, what of it is in use, and what waits for it by kind. (Desktop)
 * - OPENCHIME_HEAVY_MEMORY_MB sets the memory read-aloud, voice input, exports, call recordings and summaries may hold at once; 60% of the machine's by default, never under 256. (Operator)
 */
static void test_usage_heavy_app(void) {
    static const char *env[] = { "OPENCHIME_HEAVY_MEMORY_MB=300", NULL };
    room r;
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    ui_client *a = app_as(&r, "alice");
    CHECK(a != NULL);
    if (a) {
        CHECK(ui_click_id(a, "rail.admin") == 0 && ui_sync(a) == 0);
        CHECK(ui_click_id(a, "admin.tab.usage") == 0 && ui_sync(a) == 0);
        for (int k = 0; k < 40 && !ui_shows(a, "of 300 MB in use"); k++) { ui_clock_advance(a, 100); ui_sync(a); }
        CHECK_SCREEN(a, ui_shows(a, "Heavy work's memory") && ui_shows(a, "0 of 300 MB in use") &&
                        ui_shows(a, "Waiting for memory") && ui_shows(a, "nothing"));
        CHECK(ui_check(a, "admin", "usage_heavy", &UI_DEFAULT) == 0);
    }
    if (a) CHECK(ui_check(a, "admin", "usage_heavy_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* The WebAssembly app's module, built from tests/nightly/data/poc_wasm.c (tools/make/tests.mk). */
extern const unsigned char oc_poc_wasm[];
extern const size_t oc_poc_wasm_len;
#include "poc_wasm.h"

/* A package of `mf` (and `entry`, `code`, when given), signed with the workspace's own key as `openchimed
 * --sign-app` signs it on the server: its bytes (heap) and length. */
static uint8_t *apps_package(const char *data_dir, const char *mf, const char *entry, const void *code, size_t code_len, size_t *len) {
    char ident[700], pem[OCD_EXPORTKEY_PEM];
    snprintf(ident, sizeof ident, "%s/identity/identity.db", data_dir);
    sqlite3 *db = NULL;
    uint8_t *b = NULL;
    char *sql = sqlite3_mprintf("ATTACH %Q AS ident;", ident);
    int ok = sqlite3_open(":memory:", &db) == SQLITE_OK && sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK &&
             ocd_appkey_load(db, 0, 0, pem) == 0;
    sqlite3_free(sql);
    sqlite3_close(db);
    if (!ok) return NULL;
    int fd = memfd_create("pkg", MFD_CLOEXEC), out = memfd_create("signed", MFD_CLOEXEC);
    ocd_tgz *t = ocd_tgz_create(fd, 0);
    ocd_tgz_file(t, "manifest.json", strlen(mf));
    ocd_tgz_data(t, mf, strlen(mf));
    if (entry) { ocd_tgz_file(t, entry, code_len); ocd_tgz_data(t, code, code_len); }
    ocd_tgz_finish(t);
    ocd_tgz_free(t);
    lseek(fd, 0, SEEK_SET);
    ocd_apppkg p;
    if (ocd_apppkg_read(fd, &p, NULL, 0) == 0) {
        if (ocd_apppkg_write_signed(out, &p, pem, NULL, 0) == 0) {
            off_t n = lseek(out, 0, SEEK_END);
            lseek(out, 0, SEEK_SET);
            if (n > 0 && (b = malloc((size_t)n)) && read(out, b, (size_t)n) != (ssize_t)n) { free(b); b = NULL; }
            *len = b ? (size_t)n : 0;
        }
        ocd_apppkg_free(&p);
    }
    for (volatile char *z = pem; z < pem + sizeof pem; z++) *z = 0;
    close(fd); close(out);
    return b;
}

/* Admin > Apps (docs/details/APPS.md §9): empty, said; a package uploaded from
 * a file waits, told in words (what it may do, its commands) with Install
 * and Decline; installed, its secrets once, each copied, until Done; then
 * listed; uninstalled after asking, its bot off and the list empty again. */
static void test_apps_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *a = app_as(&r, "alice");
    CHECK(a != NULL);
    if (a) {
        static const char MF[] = "{\"schema\":1,\"id\":\"standup\",\"name\":\"Standup\",\"description\":\"Daily updates.\","
            "\"version\":\"1.0.0\",\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"external\","
            "\"delivery\":\"http\",\"urls\":{\"events\":\"https://me.example/events\",\"commands\":\"https://me.example/commands\"},"
            "\"scopes\":[\"chat:write\",\"commands\"],"
            "\"commands\":[{\"name\":\"standup\",\"description\":\"Post today's update\",\"scope\":\"workspace\"}]}";
        char data[700], id[96], clip[200];
        snprintf(data, sizeof data, "%s/data", r.f.d->dir);
        size_t n = 0;
        uint8_t *pkg = apps_package(data, MF, NULL, NULL, 0, &n);
        CHECK(pkg != NULL);
        const char *names[1] = { "standup-1.0.0.tar.gz" };
        const void *bodies[1] = { pkg };
        CHECK(pkg && ui_files(a, names, bodies, &n, 1) == 0);
        CHECK(ui_click_id(a, "rail.admin") == 0 && ui_sync(a) == 0 && ui_click_id(a, "admin.tab.apps") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, shows_soon(a, "No apps yet.", 20) && ui_tree_has(a, "admin.apps.upload", NULL, 0));
        CHECK(ui_click_id(a, "admin.apps.upload") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, shows_soon(a, "Standup 1.0.0: waiting for approval", 40) && ui_shows(a, "It may:") &&
                        ui_shows(a, "/standup: Post today's update"));
        long long up = ui_db_int(r.f.d, "SELECT id FROM app_pending WHERE app_key='standup'");
        CHECK(up > 0 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM app_installs") == 0);
        snprintf(id, sizeof id, "admin.upload.%lld.approve", up);
        CHECK(ui_click_id(a, id) == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, shows_soon(a, "Standup is installed", 40) && ui_shows(a, "they are not shown again") &&
                        ui_tree_has(a, "admin.apps.secret.bot", NULL, 0) && ui_tree_has(a, "admin.apps.secret.signing", NULL, 0) &&
                        !ui_tree_has(a, "admin.apps.secret.level", NULL, 0));
        CHECK(ui_click_id(a, "admin.apps.secret.bot") == 0 && ui_sync(a) == 0 && copied(a, clip, sizeof clip) && strncmp(clip, "ocpt_", 5) == 0);
        CHECK(ui_click_id(a, "admin.apps.secret.signing") == 0 && ui_sync(a) == 0 && copied(a, clip, sizeof clip) && strlen(clip) == 64);
        CHECK(ui_click_id(a, "admin.apps.secret.done") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, !ui_shows(a, "they are not shown again") && shows_soon(a, "Standup 1.0.0", 20) && ui_shows(a, "runs elsewhere"));
        long long inst = ui_db_int(r.f.d, "SELECT id FROM app_installs WHERE app_key='standup' AND uninstalled_at_ms=0");
        long long bot = ui_db_int(r.f.d, "SELECT bot_user_id FROM app_installs WHERE app_key='standup'");
        CHECK(inst > 0 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM users WHERE kind='bot' AND display_name='Standup' AND disabled=0") == 1);
        snprintf(id, sizeof id, "admin.app.%lld.uninstall", inst);
        CHECK(ui_click_id(a, id) == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_shows(a, "Uninstall Standup?") && ui_shows(a, "What it posted stays."));
        CHECK(ui_click_id(a, "modal.button.uninstall") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, shows_soon(a, "No apps yet.", 40));
        char q[160];
        snprintf(q, sizeof q, "SELECT disabled FROM users WHERE id=%lld", bot);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM app_installs WHERE uninstalled_at_ms>0") == 1 && ui_db_int(r.f.d, q) == 1);
        free(pkg);

        /* An in-workspace app in WebAssembly, written in C (tests/nightly/data/poc_wasm.c):
         * uploaded and installed the same way; asked into #general, its /ping
         * answered, and its bot's post there. */
        static const char PING[] = "{\"schema\":1,\"id\":\"ping\",\"name\":\"Ping\",\"description\":\"Answers /ping.\","
            "\"version\":\"1.0.0\",\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"in-workspace\","
            "\"entry\":\"main.wasm\",\"scopes\":[\"chat:write\",\"commands\"],"
            "\"commands\":[{\"name\":\"ping\",\"description\":\"Ask for a pong\",\"scope\":\"workspace\"}]}";
        n = 0;
        pkg = apps_package(data, PING, "main.wasm", oc_poc_wasm, oc_poc_wasm_len, &n);
        CHECK(pkg != NULL);
        const char *pnames[1] = { "ping-1.0.0.tar.gz" };
        const void *pbodies[1] = { pkg };
        CHECK(pkg && ui_files(a, pnames, pbodies, &n, 1) == 0);
        CHECK(ui_click_id(a, "admin.apps.upload") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, shows_soon(a, "Ping 1.0.0: waiting for approval", 40) && ui_shows(a, "/ping: Ask for a pong"));
        up = ui_db_int(r.f.d, "SELECT id FROM app_pending WHERE app_key='ping'");
        snprintf(id, sizeof id, "admin.upload.%lld.approve", up);
        CHECK(up > 0 && ui_click_id(a, id) == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, shows_soon(a, "Ping 1.0.0", 40));
        bot = ui_db_int(r.f.d, "SELECT bot_user_id FROM app_installs WHERE app_key='ping' AND uninstalled_at_ms=0");
        long long general = ui_db_int(r.f.d, "SELECT id FROM channels WHERE name='general'");
        CHECK(bot > 0 && general > 0);
        uint8_t buf[512];
        ocw_wbuf w;
        ocw_channel_info ci;
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_channel_member_op inv = { (uint64_t)general, (uint64_t)bot };
        CHECK(ocw_encode_invite_to_channel(&w, OCW_PROTOCOL_VERSION, &inv) == OCW_OK &&
              ask(&r.alice, buf, w.len, OCW_MSG_CHANNEL_INFO, (uint64_t)general, &ci) == 0);
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_app_run run = { (uint64_t)general, 0, 0, 0, OCW_APP_RUN_COMMAND, ocw_slice_str("/ping") };
        CHECK(ocw_encode_app_run(&w, OCW_PROTOCOL_VERSION, &run) == OCW_OK && ui_wire_send(&r.alice.w, buf, w.len) == 0);
        char said[300];
        snprintf(said, sizeof said, "SELECT COUNT(*) FROM messages WHERE channel_id=%lld AND author_id=%lld AND CAST(body AS TEXT)='Hello from WebAssembly'",
                 general, bot);
        int posted = 0;
        for (int k = 0; k < 200 && !posted; k++) { ui_clock_advance(a, 100); ui_sync(a); posted = ui_db_int(r.f.d, said) == 1; }
        CHECK(posted);
        free(pkg);
    }
    room_close(&r);
}

int run_admin_tests(void) {
    printf("admin: invitations, roles, removal, resets, alerts, blocks, audit, usage, storage, the console\n");
    if (ui_goldens_ready() != 0) { failures++; return failures; }
    FLOW(invitations);
    FLOW(roles_and_removal);
    FLOW(resets);
    FLOW(alerts);
    FLOW(blocks_audit_usage_storage);
    FLOW(console_app);
    FLOW(usage_heavy_app);
    FLOW(members_app);
    FLOW(getting_started_app);
    FLOW(apps_app);
    return failures;
}
