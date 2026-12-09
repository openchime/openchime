/*
 * OpenChime — the platform credential store (ARCH-74), one entry point for
 * every frontend.
 *
 * A tiny get/put/del vtable the client core uses to keep the session token in
 * the platform secret store (Keychain, Credential Manager, GNOME
 * Keyring/KWallet, …) instead of a plaintext file, and the one function that
 * opens this platform's, so a GUI and a TUI on the same platform cannot end up
 * with different credential storage:
 *
 *   Windows   Credential Manager  (libs/ocplat/src/ocp/secret.win32.c)
 *   Linux     libsecret / Secret Service  (libs/ocplat/src/ocp/secret.linux.c)
 *   Browser   memory only  (libs/ocplat/src/ocp/secret.web.c)
 *   macOS     Keychain  (later, same seam)
 *
 * Only the session TOKEN goes here; the (public) trusted fingerprint stays
 * with the workspace book. A NULL store means "no secure store" -- no
 * libsecret, no D-Bus session, a locked keychain -- and **then credentials
 * cannot be persisted at all**: the core refuses to write a session token
 * anywhere else (see oca_store_set_secret), so the user signs in again next
 * launch. A credential is never written to a plaintext file.
 */

#ifndef OCP_SECRET_H
#define OCP_SECRET_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

/* Enumeration callback: one `account` per stored entry for this service. */
typedef void (*ocp_secret_each_cb)(void *ud, const char *account);

typedef struct ocp_secret {
    /* Fill `out` (up to `cap`) with the secret bytes for `account`, set *len, and
     * return 1 if found; return 0 if absent or on error. */
    int  (*get)(void *ctx, const char *account, uint8_t *out, size_t cap, size_t *len);
    int  (*put)(void *ctx, const char *account, const uint8_t *val, size_t len);
    void (*del)(void *ctx, const char *account);
    /* List every account this service has stored. Optional (NULL = the backend
     * cannot enumerate); returns 1 if it did. This is what lets the workspace
     * book live in the credential store rather than a file — the list of
     * workspaces IS the list of credentials. */
    int  (*each)(void *ctx, ocp_secret_each_cb cb, void *ud);
    void (*close)(void *ctx);
    void *ctx;
} ocp_secret;

/* Null-tolerant wrappers (a NULL secret is "unavailable"). */
static inline int ocp_secret_get(ocp_secret *s, const char *a, uint8_t *o, size_t c, size_t *l) {
    return (s && s->get) ? s->get(s->ctx, a, o, c, l) : 0;
}
static inline int ocp_secret_put(ocp_secret *s, const char *a, const uint8_t *v, size_t n) {
    return (s && s->put) ? s->put(s->ctx, a, v, n) : 0;
}
static inline void ocp_secret_del(ocp_secret *s, const char *a) {
    if (s && s->del) s->del(s->ctx, a);
}
static inline int ocp_secret_each(ocp_secret *s, ocp_secret_each_cb cb, void *ud) {
    return (s && s->each) ? s->each(s->ctx, cb, ud) : 0;
}
static inline void ocp_secret_free(ocp_secret *s) {
    if (s) { if (s->close) s->close(s->ctx); free(s); }
}

/* Open the platform credential store for `service` ("openchime"), or NULL if
 * this machine has none. Free with ocp_secret_free(). */
ocp_secret *ocp_secret_open_os(const char *service);

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* The harness's credential store (secret.harness.c, TESTING.md §2.2c): the
 * stand-in for the desktop's keyring, kept in the file at `path` (the driven
 * client's own home), so a client started again finds what it stored. Every
 * get, put, delete and listing is recorded, account and outcome but never the
 * value, as a JSON object for the driver to read. NULL, as a machine with no
 * keyring answers, while ocp_secret_harness_unavailable(1). */
ocp_secret *ocp_secret_open_harness(const char *path);
void        ocp_secret_harness_unavailable(int on);
/* Every write refused from now on (1), as a locked keyring refuses them, or taken (0). */
void        ocp_secret_harness_refuse_writes(int on);
int         ocp_secret_harness_events(char *out, size_t cap);
void        ocp_secret_harness_clear(void);
#endif

#ifdef __EMSCRIPTEN__
/* One stored entry, handed over by the page's script as the store opens. */
void ocp_web_secret_load(const char *account, const uint8_t *val, int len);
#endif

#endif /* OCP_SECRET_H */
