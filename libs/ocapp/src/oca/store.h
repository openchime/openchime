/*
 * OpenChime client — the local store (ARCH-58/88, CLIENT.md §5). Persists across
 * process restarts the bits a silent relaunch needs: the session token (so we
 * reconnect with OCW_AUTH_SESSION instead of a password), the per-host trusted fingerprint,
 * the cached history, the offline outbox, and the workspace book. Keyed by
 * `workspace` — the workspace as named (oca_workspace_key), not the address it
 * resolved to — so one store holds several servers' state.
 *
 * **No local storage at all (ARCH-88).** Everything durable is one credential per
 * workspace in the OS credential store: session token, trusted fingerprint, and the book
 * fields. There is no database and no file. Cached history is gone — the daemon
 * is the source of truth and remembers each user's read position server-side
 * (REQ-090) — and the offline outbox lives in RAM on the net thread. With no OS
 * credential store nothing is persisted and the client runs in-memory only.
 */

#ifndef OCA_STORE_H
#define OCA_STORE_H

#include <stdint.h>

#include "ocn/tls.h"        /* OCN_TLS_FINGERPRINT_LEN */
#include "ocw/protocol.h"   /* OCW_SESSION_TOKEN_LEN */
#include "ocp/secret.h"     /* optional OS keyring backend for the session token */

typedef struct oca_store oca_store;

/* The version of the credential entry this client writes (store.c, "credential
 * blob"). An entry of an older version is read, and upgraded to this one by the
 * next write; one of a newer version is not read. Public so the tests compare
 * against it, and so move with the next version rather than pinning this one. */
#define OCA_STORE_ENTRY_VERSION 5

/* Create a store handle. `path` is vestigial — nothing is written to disk — and
 * only distinguishes "persistence on" from NULL ("off", which the sign-in
 * screen's Remember-me uses). NULL on failure. */
oca_store *oca_store_open(const char *path);
void      oca_store_close(oca_store *s);

/* Attach the OS credential store (borrowed). The session token AND the trusted fingerprint
 * live there and NOWHERE else, so with NULL neither is persisted — the user signs
 * in again next launch and is asked about a self-signed certificate again. Set once, right after
 * open, and before any load_session/load_pin probe. */
void      oca_store_set_secret(oca_store *s, ocp_secret *secret);

/* Session token (ARCH-58). load returns 1 and fills `token`/`expiry` iff a
 * non-expired token is stored for `workspace` (`now_ms` = current time in ms; use
 * 0 to skip the expiry check). save upserts; clear drops it (logout / expiry).
 *
 * `account` is WHOSE token it is, and save is the only thing that ever writes it:
 * a workspace holds one credential, so without it a client asked to sign in as
 * somebody else rides in on whoever signed in last. NULL or "" preserves what is
 * recorded, which is what a silent reconnect (no credential) means. It is not the
 * book's `username` below -- that one is written before an answer is known, by
 * whoever is about to try. */
int  oca_store_load_session(oca_store *s, const char *workspace,
                           uint8_t token[OCW_SESSION_TOKEN_LEN], uint64_t *expiry,
                           uint64_t now_ms);
/* 1 when it was kept (or there is no keyring to keep it in), 0 when the
 * keyring refused the write. */
int  oca_store_save_session(oca_store *s, const char *workspace,
                           const uint8_t token[OCW_SESSION_TOKEN_LEN], uint64_t expiry,
                           const char *account);
void oca_store_clear_session(oca_store *s, const char *workspace);

/* The account the stored token belongs to. Returns 1 and fills `out`, or 0 when
 * there is no token, or one an older client stored before tokens recorded an
 * account -- "unknown" and "nobody" are different answers, and a caller deciding
 * whether a token is its own must not read the first as the second. */
int  oca_store_session_user(oca_store *s, const char *workspace, char *out, size_t cap);

/* A certificate the person has explicitly trusted (ARCH-10): the SHA-256 of a
 * daemon's own, self-signed certificate, accepted though no root vouches for
 * it. A certificate a trusted root does vouch for needs none, and clears it.
 * load returns 1 and fills `pin` iff one is stored. */
int  oca_store_load_pin(oca_store *s, const char *workspace,
                       uint8_t pin[OCN_TLS_FINGERPRINT_LEN]);
/* 1 when it was kept (with no keyring, kept for this run), 0 when the keyring
 * refused the write. */
int  oca_store_save_pin(oca_store *s, const char *workspace,
                       const uint8_t pin[OCN_TLS_FINGERPRINT_LEN]);
void oca_store_clear_pin(oca_store *s, const char *workspace);

/* This device's key pair for calls in `workspace` (ARCH-113, CALLS.md §5.2): the
 * X25519 private key kept in the credential store beside the token, made the
 * first time it is asked for. Returns 1 when it is stored (found or made and
 * saved), 0 when it was made for this session only -- no credential store, or it
 * refused the write -- and -1 when no key could be made at all. A logout
 * (clear_session) forgets it. */
int  oca_store_device_key(oca_store *s, const char *workspace,
                         uint8_t sk[32], uint8_t pk[32]);

/* The device key a person used in a private DM with this account (PRIVATE-DM.md
 * §5), remembered by a 16-byte fingerprint so the next handshake can be held to
 * it. oca_store_peer_check: 0 the first time (it is now remembered), 1 the same
 * key as before, 2 a different one (nothing is changed: the person decides),
 * -1 with no credential store. oca_store_peer_accept remembers `fp` for `user`,
 * the oldest of 16 dropped to make room. A logout forgets them all. */
#define OCA_STORE_PEER_FP 16
int  oca_store_peer_check(oca_store *s, const char *workspace, uint64_t user,
                         const uint8_t fp[OCA_STORE_PEER_FP]);
void oca_store_peer_accept(oca_store *s, const char *workspace, uint64_t user,
                          const uint8_t fp[OCA_STORE_PEER_FP]);

/* Move what is filed under `legacy` — an entry keyed by the address resolution
 * once produced — to `key`, the workspace as named (oca_workspace_key). Token with
 * its owner and expiry, pin, device key and book fields each move only where
 * `key` has none, so an entry already made under the name keeps what it has; then
 * `legacy` is deleted. A no-op when the two are the same or `legacy` holds
 * nothing. Returns 1 if anything moved. */
int  oca_store_adopt(oca_store *s, const char *key, const char *legacy);

/* The workspace book (REQ-012): the list of workspaces this machine knows about,
 * so a frontend can offer a switcher without the user retyping an address. One
 * row per workspace, holding the `label` the user typed (`acme.example.com` —
 * friendlier than the normalised key) and the `username` they signed
 * in as, ordered most-recently-used first.
 *
 * The book is not stored separately: there is one credential per workspace, so
 * enumerating the credential store IS the book (ocp_secret_each). These three are
 * safe from a SECOND oca_store handle outside the net thread — the OS credential
 * store serializes its own access — which is how the switcher lists workspaces
 * that have no running client.
 *
 * remember() upserts and stamps last-used; a NULL label/username preserves the
 * stored one, so re-login never blanks the switcher. forget() deletes the whole
 * credential — token, pin and book entry in one go, leaving nothing behind. */
void oca_store_workspace_remember(oca_store *s, const char *workspace,
                                 const char *label, const char *username,
                                 uint64_t now_ms);
void oca_store_workspace_forget(oca_store *s, const char *workspace);

/* The workspace's audience id (WORKSPACE_INFO), kept beside its book entry: what
 * an email link names it by (CLIENT.md, "Links"). Written only where the book
 * already has the workspace; "" clears it. by_audience finds the workspace key a
 * link means among those this device knows: 1 with it in `ws`, else 0. */
void oca_store_workspace_note_audience(oca_store *s, const char *workspace, const char *audience);
int  oca_store_workspace_by_audience(oca_store *s, const char *audience, char *ws, size_t cap);

typedef void (*oca_store_workspace_cb)(void *ctx, const char *workspace,
                                      const char *label, const char *username,
                                      uint64_t last_used_ms);
void oca_store_workspace_each(oca_store *s, oca_store_workspace_cb cb, void *ctx);

/* A workspace that moved (WORKSPACE_ADDRESS): file what is kept under `from_key`
 * under the key of `address` instead (oca_store_adopt), and show the new address in
 * the book, so the next connection dials it and nothing is lost when the old one
 * stops answering. `s` may be NULL (nothing kept). Writes the new key to `new_key`
 * and returns 1 when the address is another workspace key than `from_key`; 0, and
 * nothing done, when it is the same or unusable. */
int oca_workspace_move(oca_store *s, const char *from_key, const char *address,
                      char *new_key, size_t cap);

#endif /* OCA_STORE_H */
