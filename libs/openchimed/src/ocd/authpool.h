/*
 * The auth pool (AUTH.md §2, ARCH-66): a few threads that check a password
 * against a stored credential, so the key derivation -- deliberately the
 * slowest thing a sign-in does -- runs on neither the database writer nor a
 * reader, and a burst of sign-ins holds up nobody's sends or reads.
 *
 * It knows nothing of the database. The caller fetches the credential, hands
 * the pool a check, and gets the same check back through `done`, called on a
 * pool thread, with `ok` filled in. A check that carries a new password -- a
 * password change -- also has the new one's key derived, once the old one has
 * matched. A check handed over is the pool's until it comes back; every check
 * handed over comes back exactly once.
 */
#ifndef OCD_AUTHPOOL_H
#define OCD_AUTHPOOL_H

#include <stddef.h>
#include <stdint.h>

#include "ocd/auth.h"

typedef struct ocd_authpool ocd_authpool;

typedef struct ocd_auth_check {
    const char   *password;               /* borrowed: the owner keeps it alive */
    size_t        pwlen;
    uint8_t       salt[64];
    size_t        slen;
    uint32_t      mem;      /* the stored hash's Argon2id memory, KiB */
    uint8_t       stored[OCD_PW_HASH_LEN];
    /* A password change: the new password (borrowed), and the salt and count to
     * derive it with. NULL for a sign-in. A check with no `password` derives
     * the new one only: a reset, whose one-time link stood in for the old. */
    const char   *new_password;
    size_t        new_pwlen;
    uint8_t       new_salt[OCD_PW_SALT_LEN];
    uint32_t      new_mem;
    int           ok;                     /* out: 1 matched, 0 did not, -1 never checked (stopping) */
    int           derived;                /* out: the new password's key is in new_hash */
    uint8_t       new_hash[OCD_PW_HASH_LEN];
    void         *owner;                  /* the caller's */
    struct ocd_auth_check *next;           /* queue linkage; not for callers */
} ocd_auth_check;

typedef void (*ocd_authpool_done)(ocd_auth_check *chk, void *ctx);

/* Start `nthreads` threads. With 0, none: checks wait until ocd_authpool_seam_step
 * makes them, on the caller's thread (a test's inline mode). NULL if a thread
 * would not start. */
ocd_authpool *ocd_authpool_start(int nthreads, ocd_authpool_done done, void *ctx);

/* Queue a check. Once the pool is stopping, the check comes straight back with
 * ok = -1, on the calling thread. */
void ocd_authpool_submit(ocd_authpool *p, ocd_auth_check *chk);

/* Hold (1) or release (0) the queue: while held, checks wait and none is
 * started. A test's knob, for putting something between a credential's fetch
 * and its check. How many are waiting, for the same. */
void   ocd_authpool_hold(ocd_authpool *p, int on);
size_t ocd_authpool_waiting(ocd_authpool *p);

#ifdef OC_TEST_SEAMS
/* Make the next queued check on the calling thread, `done` included: 1 if
 * one was made, 0 when none waits or the queue is held. */
int ocd_authpool_seam_step(ocd_authpool *p);
#endif

/* Stop: checks under way finish and come back; checks still queued come back
 * with ok = -1, on the calling thread. Then the threads are joined. */
void ocd_authpool_stop(ocd_authpool *p);

#endif /* OCD_AUTHPOOL_H */
