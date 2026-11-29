/*
 * OpenChime client — the local store, which stores nothing locally (ARCH-88).
 *
 * Everything durable lives in ONE place: the OS credential store, one entry per
 * workspace holding the session token, the trusted fingerprint, and the book fields (the
 * address the user typed, the account, and a last-used stamp). Because there is
 * one credential per workspace, the *list* of credentials IS the workspace book —
 * enumeration replaces a file (oc_secret_each).
 *
 * Cached history and the offline outbox are deliberately NOT here. The daemon is
 * the source of truth for history and already remembers each user's read position
 * server-side (delivery_cursors, REQ-090), so a cold client asks the server where
 * it was rather than remembering — Slack's model. The outbox lives in RAM on the
 * net thread for the life of the process (REQ-102 asks for "queued locally, sent
 * on reconnect", not for surviving a process exit).
 *
 * So: no database, and no files at all. `path` is kept in the API only so a
 * caller can still say "persistence off" by passing NULL.
 */

#include "clock.h"
#include "store.h"
#include "resolve.h"

#include "e2e_hpke.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

struct oc_store { oc_secret *secret; };

static void put_u64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint64_t get_u64(const uint8_t *p) {
    uint64_t v = 0; for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i); return v;
}

/* ---- credential blob -------------------------------------------------------
 * One entry per workspace holding the token AND the pin. The pin is not secret,
 * but it is integrity-sensitive — rewriting a pin is how a MITM gets accepted
 * (ARCH-10) — so it belongs beside the credential, not in a file anyone can
 * edit. The book fields ride along so the credential IS the book entry. */
#define SEC_VER    OC_STORE_ENTRY_VERSION   /* store.h */
#define SEC_LABEL  128
#define SEC_USER   128
#define SEC_OWNER  128
/* [ver][flags][expiry u64][token 32][pin 32][last_used u64][label 128][user 128][owner 128]
 * [device key 32]
 *
 * `user` and `owner` are NOT the same fact, and conflating them was a real bug:
 *
 *   `user` is the BOOK's — the account a frontend means to sign in as, written
 *   when it is about to try, so the switcher can show something before there is
 *   an answer. Any caller may write it, and it may name an account that never
 *   authenticated.
 *
 *   `owner` is the TOKEN's — the account the stored session actually belongs to.
 *   It is written ONLY by oc_store_save_session, in the same write as the token,
 *   and cleared only by oc_store_clear_session. That single-writer rule is what
 *   makes it safe to answer "is this token mine?" with it; asking the book
 *   instead let a second client sign in as the first one's user.
 *
 * `owner` is appended at the END so a version 1 entry is a byte-exact prefix of
 * this one: sec_load zeroes the buffer first and every backend writes only the
 * bytes it holds, so an old entry migrates by being read. Insert a field anywhere
 * but the end and that stops being true.
 *
 * Version 3 appends the DEVICE KEY -- this device's X25519 private key for calls
 * in this workspace (ARCH-113, CALLS.md §5.2) -- by the same rule. It is the most
 * secret thing here and sits beside the token for the reason the token does: the
 * credential store is the one place this client keeps anything.
 *
 * Version 4 appends the PEERS of private DMs (PRIVATE-DM.md §5): for each person
 * this account has had one with, their user id and a 16-byte fingerprint of the
 * device key they used, so a later handshake with another key is noticed. 16 of
 * them, oldest dropped first; a user id of 0 is an empty slot.
 *
 * Version 5 appends the workspace's AUDIENCE id (WORKSPACE_INFO, CLIENT.md
 * "Links"), by the same rule: what an email link names the workspace by, so the
 * app can open the one it means without the link naming a server. */
#define SEC_AUD_LEN  132
#define SEC_PEER_N   16
#define SEC_PEER_LEN (8 + OC_STORE_PEER_FP)
#define SEC_BLOB_V1 (2 + 8 + OC_SESSION_TOKEN_LEN + OC_TLS_FINGERPRINT_LEN + 8 + SEC_LABEL + SEC_USER)
#define SEC_BLOB_V2 (SEC_BLOB_V1 + SEC_OWNER)
#define SEC_BLOB_V3 (SEC_BLOB_V2 + OC_X25519_LEN)
#define SEC_BLOB_V4 (SEC_BLOB_V3 + SEC_PEER_N * SEC_PEER_LEN)
#define SEC_BLOB    (SEC_BLOB_V4 + SEC_AUD_LEN)
enum { SEC_HAS_TOKEN = 1, SEC_HAS_PIN = 2, SEC_HAS_BOOK = 4, SEC_HAS_OWNER = 8, SEC_HAS_DEVKEY = 16,
       SEC_HAS_PEERS = 32, SEC_HAS_AUD = 64 };
#define SEC_EXPIRY(b) ((b) + 2)
#define SEC_TOKEN(b)  ((b) + 10)
#define SEC_PIN(b)    ((b) + 10 + OC_SESSION_TOKEN_LEN)
#define SEC_USED(b)   ((b) + 10 + OC_SESSION_TOKEN_LEN + OC_TLS_FINGERPRINT_LEN)
#define SEC_LBL(b)    ((char *)((b) + 18 + OC_SESSION_TOKEN_LEN + OC_TLS_FINGERPRINT_LEN))
#define SEC_USR(b)    (SEC_LBL(b) + SEC_LABEL)
#define SEC_OWN(b)    (SEC_USR(b) + SEC_USER)
#define SEC_DEVKEY(b) ((uint8_t *)SEC_OWN(b) + SEC_OWNER)
#define SEC_PEER(b, i) (SEC_DEVKEY(b) + OC_X25519_LEN + (size_t)(i) * SEC_PEER_LEN)
#define SEC_AUD(b)    ((char *)SEC_PEER(b, SEC_PEER_N))

static int sec_load(oc_store *s, const char *ws, uint8_t *blob) {
    size_t got = 0;
    memset(blob, 0, SEC_BLOB);
    if (!oc_secret_get(s->secret, ws, blob, SEC_BLOB, &got)) { memset(blob, 0, SEC_BLOB); return 0; }
    /* Version 1 is read as well as version 2: it is this layout without the
     * owner, and the zeroed tail says "owner unknown", which is exactly what an
     * entry written before tokens recorded their account means. Refusing it
     * instead would drop that workspace's trusted fingerprint along with its token, and a
     * dropped pin is a silent re-pin on the next connect (ARCH-10). The first
     * write of any kind upgrades the entry in place, because sec_store stamps
     * the current version. */
    int v1 = (got == SEC_BLOB_V1 && blob[0] == 1);
    int v2 = (got == SEC_BLOB_V2 && blob[0] == 2);
    int v3 = (got == SEC_BLOB_V3 && blob[0] == 3);
    int v4 = (got == SEC_BLOB_V4 && blob[0] == 4);
    if (!v1 && !v2 && !v3 && !v4 && (got != SEC_BLOB || blob[0] != SEC_VER)) { memset(blob, 0, SEC_BLOB); return 0; }
    if (v1) blob[1] &= (uint8_t)~SEC_HAS_OWNER;   /* bits that did not exist then */
    if (v1 || v2) blob[1] &= (uint8_t)~SEC_HAS_DEVKEY;
    if (v1 || v2 || v3) blob[1] &= (uint8_t)~SEC_HAS_PEERS;
    if (v1 || v2 || v3 || v4) blob[1] &= (uint8_t)~SEC_HAS_AUD;
    SEC_LBL(blob)[SEC_LABEL - 1] = '\0';   /* fixed-width fields; never trust the tail */
    SEC_USR(blob)[SEC_USER - 1]  = '\0';
    SEC_OWN(blob)[SEC_OWNER - 1] = '\0';
    SEC_AUD(blob)[SEC_AUD_LEN - 1] = '\0';
    return 1;
}
/* Returns 0 when the backend refused the write. A store that quietly declines
 * loses the token, the pin and the book entry at once, and every caller here
 * would carry on as though it had saved -- so the failure is reported even
 * though today's callers have nothing better to do than log it. */
static int sec_store(oc_store *s, const char *ws, uint8_t *blob) {
    blob[0] = SEC_VER;
    if (!(blob[1] & (SEC_HAS_TOKEN | SEC_HAS_PIN | SEC_HAS_BOOK | SEC_HAS_OWNER | SEC_HAS_DEVKEY | SEC_HAS_PEERS))) {
        oc_secret_del(s->secret, ws);
        return 1;
    }
    return oc_secret_put(s->secret, ws, blob, SEC_BLOB);
}

int oc_store_adopt(oc_store *s, const char *key, const char *legacy) {
    if (!s || !s->secret || !key || !legacy || !key[0] || !legacy[0] || strcmp(key, legacy) == 0) return 0;
    uint8_t from[SEC_BLOB], to[SEC_BLOB];
    if (!sec_load(s, legacy, from)) return 0;
    sec_load(s, key, to);   /* absent is all zeroes, which is "has nothing" */

    /* The token travels with its expiry and its owner, or not at all: a token
     * whose owner was left behind is one any account could be handed. */
    if (!(to[1] & SEC_HAS_TOKEN) && (from[1] & SEC_HAS_TOKEN)) {
        memcpy(SEC_EXPIRY(to), SEC_EXPIRY(from), 8);
        memcpy(SEC_TOKEN(to), SEC_TOKEN(from), OC_SESSION_TOKEN_LEN);
        memcpy(SEC_OWN(to), SEC_OWN(from), SEC_OWNER);
        to[1] = (uint8_t)((to[1] & ~SEC_HAS_OWNER) | SEC_HAS_TOKEN | (from[1] & SEC_HAS_OWNER));
    }
    if (!(to[1] & SEC_HAS_PIN) && (from[1] & SEC_HAS_PIN)) {
        memcpy(SEC_PIN(to), SEC_PIN(from), OC_TLS_FINGERPRINT_LEN);
        to[1] |= SEC_HAS_PIN;
    }
    if (!(to[1] & SEC_HAS_DEVKEY) && (from[1] & SEC_HAS_DEVKEY)) {
        memcpy(SEC_DEVKEY(to), SEC_DEVKEY(from), OC_X25519_LEN);
        to[1] |= SEC_HAS_DEVKEY;
    }
    if (!(to[1] & SEC_HAS_BOOK) && (from[1] & SEC_HAS_BOOK)) {
        memcpy(SEC_USED(to), SEC_USED(from), 8);
        memcpy(SEC_LBL(to), SEC_LBL(from), SEC_LABEL);
        memcpy(SEC_USR(to), SEC_USR(from), SEC_USER);
        to[1] |= SEC_HAS_BOOK;
    }
    int ok = sec_store(s, key, to);
    /* Only once the new entry is written: losing both is the one outcome worse
     * than keeping the old key. */
    if (ok) oc_secret_del(s->secret, legacy);
    memset(from, 0, sizeof from);
    memset(to, 0, sizeof to);
    return ok;
}

int oc_workspace_move(oc_store *s, const char *from_key, const char *address,
                      char *new_key, size_t cap) {
    char key[288];
    if (!address || !address[0] || !new_key || !cap ||
        oc_workspace_key(address, oc_default_suffix(), key, sizeof key) != 0 || !key[0])
        return 0;
    if (from_key && strcmp(key, from_key) == 0) return 0;
    if (s && from_key && from_key[0]) {
        oc_store_adopt(s, key, from_key);
        /* The book says what to dial next: the address the workspace has now, not
         * the one typed before it moved. The username stays as it was. */
        oc_store_workspace_remember(s, key, address, NULL, oc_clock_wall_ms());
    }
    snprintf(new_key, cap, "%s", key);
    return 1;
}

/* ---- open / close ---------------------------------------------------------- */

oc_store *oc_store_open(const char *path) {
    /* Nothing is opened: the store writes no files. `path` only distinguishes
     * "persistence on" from NULL ("off"), which callers already use for the
     * sign-in screen's Remember-me. */
    if (!path || !path[0]) return NULL;
    return calloc(1, sizeof(oc_store));
}

void oc_store_close(oc_store *s) { free(s); }

void oc_store_set_secret(oc_store *s, oc_secret *secret) {
    if (s) s->secret = secret;
}

/* ---- session token + trusted fingerprint (credential store) --------------------------- */

int oc_store_load_session(oc_store *s, const char *workspace,
                          uint8_t token[OC_SESSION_TOKEN_LEN], uint64_t *expiry,
                          uint64_t now_ms) {
    if (!s || !workspace || !s->secret) return 0;   /* no OS store -> no session */
    uint8_t b[SEC_BLOB];
    if (!sec_load(s, workspace, b) || !(b[1] & SEC_HAS_TOKEN)) return 0;
    uint64_t exp = get_u64(SEC_EXPIRY(b));
    if (now_ms != 0 && exp != 0 && exp <= now_ms) return 0;   /* expired */
    memcpy(token, SEC_TOKEN(b), OC_SESSION_TOKEN_LEN);
    if (expiry) *expiry = exp;
    return 1;
}

void oc_store_save_session(oc_store *s, const char *workspace,
                           const uint8_t token[OC_SESSION_TOKEN_LEN], uint64_t expiry,
                           const char *account) {
    if (!s || !workspace || !s->secret) return;     /* never persisted elsewhere */
    uint8_t b[SEC_BLOB];
    sec_load(s, workspace, b);                      /* keep any pin already stored */
    b[1] |= SEC_HAS_TOKEN;
    put_u64(SEC_EXPIRY(b), expiry);
    memcpy(SEC_TOKEN(b), token, OC_SESSION_TOKEN_LEN);
    /* The token and whose it is, in ONE write: "owner = alice, token = bob's" is
     * the state that would let a client sign in as somebody else again, and two
     * writes are two chances to end up there. A caller with no account to name --
     * a silent reconnect, which carries no credential -- keeps what is recorded. */
    if (account && account[0]) {
        b[1] |= SEC_HAS_OWNER;
        snprintf(SEC_OWN(b), SEC_OWNER, "%s", account);
    }
    sec_store(s, workspace, b);
}

void oc_store_clear_session(oc_store *s, const char *workspace) {
    if (!s || !workspace || !s->secret) return;
    uint8_t b[SEC_BLOB];
    if (!sec_load(s, workspace, b)) { oc_secret_del(s->secret, workspace); return; }
    b[1] &= (uint8_t)~(SEC_HAS_TOKEN | SEC_HAS_OWNER | SEC_HAS_DEVKEY | SEC_HAS_PEERS);
    memset(SEC_TOKEN(b), 0, OC_SESSION_TOKEN_LEN);
    /* The people this account had private DMs with are its own to know. */
    memset(SEC_PEER(b, 0), 0, (size_t)SEC_PEER_N * SEC_PEER_LEN);
    memset(SEC_OWN(b), 0, SEC_OWNER);               /* the owner goes with the token */
    /* And the device key with them: it was this account's on this machine, and
     * whoever signs in next makes their own (CALLS.md §5.2). */
    oc_e2e_wipe(SEC_DEVKEY(b), OC_X25519_LEN);
    put_u64(SEC_EXPIRY(b), 0);
    sec_store(s, workspace, b);                     /* the pin survives a logout */
    oc_e2e_wipe(b, sizeof b);
}

int oc_store_session_user(oc_store *s, const char *workspace, char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    if (!s || !workspace || !s->secret) return 0;
    uint8_t b[SEC_BLOB];
    /* Both bits: a token with no recorded owner (an entry written by an older
     * client) is "unknown", not "nobody", and the caller must tell those apart. */
    if (!sec_load(s, workspace, b)) return 0;
    if ((b[1] & (SEC_HAS_TOKEN | SEC_HAS_OWNER)) != (SEC_HAS_TOKEN | SEC_HAS_OWNER)) return 0;
    if (!SEC_OWN(b)[0]) return 0;
    snprintf(out, cap, "%s", SEC_OWN(b));
    return 1;
}

int oc_store_load_pin(oc_store *s, const char *workspace,
                      uint8_t pin[OC_TLS_FINGERPRINT_LEN]) {
    if (!s || !workspace || !s->secret) return 0;
    uint8_t b[SEC_BLOB];
    if (!sec_load(s, workspace, b) || !(b[1] & SEC_HAS_PIN)) return 0;
    memcpy(pin, SEC_PIN(b), OC_TLS_FINGERPRINT_LEN);
    return 1;
}

void oc_store_save_pin(oc_store *s, const char *workspace,
                       const uint8_t pin[OC_TLS_FINGERPRINT_LEN]) {
    if (!s || !workspace || !s->secret) return;
    uint8_t b[SEC_BLOB];
    sec_load(s, workspace, b);
    b[1] |= SEC_HAS_PIN;
    memcpy(SEC_PIN(b), pin, OC_TLS_FINGERPRINT_LEN);
    sec_store(s, workspace, b);
}

void oc_store_clear_pin(oc_store *s, const char *workspace) {
    if (!s || !workspace || !s->secret) return;
    uint8_t b[SEC_BLOB];
    if (!sec_load(s, workspace, b) || !(b[1] & SEC_HAS_PIN)) return;
    b[1] &= (uint8_t)~SEC_HAS_PIN;
    memset(SEC_PIN(b), 0, OC_TLS_FINGERPRINT_LEN);
    sec_store(s, workspace, b);
}


/* ---- the device key (ARCH-113) ---------------------------------------------- */

int oc_store_device_key(oc_store *s, const char *workspace,
                        uint8_t sk[OC_X25519_LEN], uint8_t pk[OC_X25519_LEN]) {
    uint8_t b[SEC_BLOB];
    int have = s && workspace && s->secret && sec_load(s, workspace, b) && (b[1] & SEC_HAS_DEVKEY);
    if (have) {
        memcpy(sk, SEC_DEVKEY(b), OC_X25519_LEN);
        oc_e2e_wipe(b, sizeof b);
        if (oc_x25519_public(sk, pk) == 0) return 1;
    }
    if (oc_x25519_keypair(sk, pk) != 0) return -1;
    if (!s || !workspace || !s->secret) return 0;     /* this session's alone */
    sec_load(s, workspace, b);
    b[1] |= SEC_HAS_DEVKEY;
    memcpy(SEC_DEVKEY(b), sk, OC_X25519_LEN);
    int ok = sec_store(s, workspace, b);
    oc_e2e_wipe(b, sizeof b);
    return ok ? 1 : 0;
}

/* ---- the workspace book (credential enumeration) ---------------------------
 * No file: one credential per workspace, so listing the credentials IS listing
 * the book. The address/account/last-used ride in the same blob as the token and
 * pin, which is what makes "forget" a single delete with nothing left behind. */

int oc_store_peer_check(oc_store *s, const char *workspace, uint64_t user,
                        const uint8_t fp[OC_STORE_PEER_FP]) {
    uint8_t b[SEC_BLOB];
    if (!s || !workspace || !s->secret || !user) return -1;
    sec_load(s, workspace, b);
    for (int i = 0; i < SEC_PEER_N; i++) {
        if (get_u64(SEC_PEER(b, i)) != user) continue;
        int same = memcmp(SEC_PEER(b, i) + 8, fp, OC_STORE_PEER_FP) == 0;
        oc_e2e_wipe(b, sizeof b);
        return same ? 1 : 2;
    }
    oc_e2e_wipe(b, sizeof b);
    oc_store_peer_accept(s, workspace, user, fp);
    return 0;
}

void oc_store_peer_accept(oc_store *s, const char *workspace, uint64_t user,
                          const uint8_t fp[OC_STORE_PEER_FP]) {
    uint8_t b[SEC_BLOB];
    if (!s || !workspace || !s->secret || !user) return;
    sec_load(s, workspace, b);
    int at = -1;
    for (int i = 0; i < SEC_PEER_N && at < 0; i++) if (get_u64(SEC_PEER(b, i)) == user) at = i;
    if (at < 0) {
        /* The newest goes last; with every slot taken the oldest makes room. */
        for (int i = 0; i < SEC_PEER_N && at < 0; i++) if (get_u64(SEC_PEER(b, i)) == 0) at = i;
        if (at < 0) {
            memmove(SEC_PEER(b, 0), SEC_PEER(b, 1), (size_t)(SEC_PEER_N - 1) * SEC_PEER_LEN);
            at = SEC_PEER_N - 1;
        }
    }
    put_u64(SEC_PEER(b, at), user);
    memcpy(SEC_PEER(b, at) + 8, fp, OC_STORE_PEER_FP);
    b[1] |= SEC_HAS_PEERS;
    sec_store(s, workspace, b);
    oc_e2e_wipe(b, sizeof b);
}

void oc_store_workspace_remember(oc_store *s, const char *workspace,
                                 const char *label, const char *username,
                                 uint64_t now_ms) {
    if (!s || !workspace || !workspace[0] || !s->secret) return;
    uint8_t b[SEC_BLOB];
    sec_load(s, workspace, b);          /* keep the token/pin already stored */
    b[1] |= SEC_HAS_BOOK;
    put_u64(SEC_USED(b), now_ms);
    /* A NULL label/username preserves what is stored, so a silent reconnect —
     * which carries no credential — never blanks the switcher. */
    if (label && label[0])       snprintf(SEC_LBL(b), SEC_LABEL, "%s", label);
    if (username && username[0]) snprintf(SEC_USR(b), SEC_USER, "%s", username);
    sec_store(s, workspace, b);
}

void oc_store_workspace_note_audience(oc_store *s, const char *workspace, const char *audience) {
    if (!s || !workspace || !workspace[0] || !audience || !s->secret) return;
    uint8_t b[SEC_BLOB];
    /* Only beside a book entry: the audience is what finds a workspace this
     * device already knows, and is never the reason to keep an entry. */
    if (!sec_load(s, workspace, b) || !(b[1] & SEC_HAS_BOOK)) { oc_e2e_wipe(b, sizeof b); return; }
    int same = (b[1] & SEC_HAS_AUD) && !strcmp(SEC_AUD(b), audience);
    if (!same) {
        memset(SEC_AUD(b), 0, SEC_AUD_LEN);
        if (audience[0] && strlen(audience) < SEC_AUD_LEN) {
            memcpy(SEC_AUD(b), audience, strlen(audience));
            b[1] |= SEC_HAS_AUD;
        } else {
            b[1] &= (uint8_t)~SEC_HAS_AUD;
        }
        sec_store(s, workspace, b);
    }
    oc_e2e_wipe(b, sizeof b);
}

typedef struct { oc_store *s; const char *aud; char *ws; size_t cap; uint64_t used; int found; } afind;

static void audience_find(void *ud, const char *account) {
    afind *f = ud;
    uint8_t b[SEC_BLOB];
    if (sec_load(f->s, account, b) && (b[1] & SEC_HAS_BOOK) && (b[1] & SEC_HAS_AUD) &&
        !strcmp(SEC_AUD(b), f->aud)) {
        uint64_t used = get_u64(SEC_USED(b));
        /* Two entries for one workspace (it moved, both kept): the one used last. */
        if (!f->found || used > f->used) {
            snprintf(f->ws, f->cap, "%s", account);
            f->used = used;
            f->found = 1;
        }
    }
    oc_e2e_wipe(b, sizeof b);
}

int oc_store_workspace_by_audience(oc_store *s, const char *audience, char *ws, size_t cap) {
    if (!s || !s->secret || !audience || !audience[0] || !ws || cap == 0) return 0;
    afind f = { s, audience, ws, cap, 0, 0 };
    if (!oc_secret_each(s->secret, audience_find, &f)) return 0;
    return f.found;
}

void oc_store_workspace_forget(oc_store *s, const char *workspace) {
    if (!s || !workspace || !s->secret) return;
    oc_secret_del(s->secret, workspace);   /* token, pin and book in one delete */
}

/* Enumeration hands back accounts in no particular order, so collect and sort
 * most-recently-used first — the order the switcher renders. */
typedef struct { char ws[256]; char label[SEC_LABEL]; char user[SEC_USER]; uint64_t used; } bentry;
typedef struct { oc_store *s; bentry *v; size_t n, cap; } bcollect;

static void book_collect(void *ud, const char *account) {
    bcollect *c = ud;
    uint8_t b[SEC_BLOB];
    if (!sec_load(c->s, account, b) || !(b[1] & SEC_HAS_BOOK)) return;
    if (c->n == c->cap) {
        size_t want = c->cap ? c->cap * 2 : 8;
        bentry *q = realloc(c->v, want * sizeof *q);
        if (!q) return;
        c->v = q; c->cap = want;
    }
    bentry *e = &c->v[c->n++];
    snprintf(e->ws,    sizeof e->ws,    "%.*s", (int)sizeof e->ws - 1, account);
    snprintf(e->label, sizeof e->label, "%.*s", SEC_LABEL - 1, SEC_LBL(b));
    snprintf(e->user,  sizeof e->user,  "%.*s", SEC_USER - 1,  SEC_USR(b));
    e->used = get_u64(SEC_USED(b));
}

static int bentry_cmp(const void *a, const void *b) {
    uint64_t x = ((const bentry *)a)->used, y = ((const bentry *)b)->used;
    return x > y ? -1 : x < y ? 1 : 0;
}

void oc_store_workspace_each(oc_store *s, oc_store_workspace_cb cb, void *ctx) {
    if (!s || !cb || !s->secret) return;
    bcollect c = { s, NULL, 0, 0 };
    if (!oc_secret_each(s->secret, book_collect, &c)) { free(c.v); return; }
    if (c.n > 1) qsort(c.v, c.n, sizeof c.v[0], bentry_cmp);
    for (size_t i = 0; i < c.n; i++)
        cb(ctx, c.v[i].ws, c.v[i].label, c.v[i].user, c.v[i].used);
    free(c.v);
}
