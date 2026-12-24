/*
 * Encrypted DMs on the client (PRIVATE-DM.md): the handshake and the ratchet of
 * each conversation this device is in, on the network thread, which is the only
 * place their keys exist. The conversation itself is an ordinary DM channel
 * marked e2e: its messages go out and come back as ordinary frames, whose
 * bodies are sealed here on the way out (oca_pdm_seal) and opened here on the
 * way in (oca_pdm_unseal). The UI is told what happens to the session
 * (OCA_EV_PDM) and asks for what it wants (OCA_CMD_PDM_*); it never sees a key,
 * and nothing here is written anywhere but the remembered fingerprint of each
 * peer's device key (store.h).
 */

#ifndef OCA_PDM_H
#define OCA_PDM_H

#include <stddef.h>
#include <stdint.h>

#include "oca/event.h"
#include "ocx/noise.h"
#include "ocw/protocol.h"
#include "oca/queue.h"
#include "ocx/ratchet.h"
#include "oca/store.h"

#define OCA_PDM_CLIENT_MAX   16
#define OCA_PDM_MAX_TEXT     16384u            /* the plaintext of one message */
#define OCA_PDM_LIMIT_MSGS   10000u            /* a session ends after this many messages... */
#define OCA_PDM_LIMIT_MS     (24ull * 60 * 60 * 1000)   /* ...or this long */
#define OCA_PDM_SAFETY_WORDS 7                 /* about 90 bits: above the 80-bit floor (PRIVATE-DM.md §5) */
#define OCA_PDM_SAFETY_LEN   72                /* 7 words of at most 9 letters, spaced, and the NUL */
#define OCA_PDM_E2E_MAX      256               /* encrypted DM channels remembered as such */

/* What an encrypted DM's message reads as on a device that cannot open it: one
 * that was not in the conversation, or after its keys are gone. */
#define OCA_PDM_UNREADABLE   "\xF0\x9F\x94\x92 Encrypted message: only the device that took part in this conversation can read it."

typedef int (*oca_pdm_write)(void *wctx, const uint8_t *buf, size_t len);

/* A body seen in the conversation and what it says, found by its digest: the
 * ratchet opens each message once, and a device cannot open its own, so every
 * body this device sealed or opened is kept, in memory, for when it comes again
 * (its own message coming back, a catch-up after a reconnect, an edit). */
typedef struct { uint8_t digest[16]; char *text; } oca_pdm_plain;

typedef struct {
    int           used;
    uint64_t      id;              /* the channel; 0 until the daemon names it (PDM_OPENED) */
    uint64_t      peer;
    int           initiator;
    int           state;           /* see pdm.c */
    ocx_noise_hs   hs;
    ocx_ratchet   *r;               /* once open; heap, wiped on the way out */
    uint8_t       hs1[OCW_PDM_MAX_HS];
    size_t        hs1_len;
    uint8_t       peer_pk[OCX_NOISE_DHLEN];
    uint32_t      msgs;
    uint64_t      opened_ms;
    oca_pdm_plain *plain;
    size_t        n_plain, cap_plain;
} oca_pdm_sess;

typedef struct {
    int         enabled;         /* the daemon offers it (CAPABILITIES: pdm) */
    uint64_t    self;
    oca_store   *store;
    char        workspace[288];
    int         have_key;
    uint8_t     sk[OCX_NOISE_DHLEN], pk[OCX_NOISE_DHLEN];
    oca_pdm_sess s[OCA_PDM_CLIENT_MAX];
    uint64_t    e2e[OCA_PDM_E2E_MAX]; /* channels known to be encrypted DMs */
    size_t      n_e2e;
} oca_pdm;

/* Signed in: who this is, and where the device key and the peers are kept. */
void oca_pdm_authed(oca_pdm *d, uint64_t self, oca_store *store, const char *workspace);

/* A frame from the daemon. 1 when it was a private DM's (handled), 0 when not,
 * -1 when the connection should be dropped. */
int oca_pdm_frame(oca_pdm *d, uint16_t type, ocw_rbuf *p, oca_pdm_write write, void *wctx, oca_queue *to_ui);

/* OCA_CMD_PDM_OPEN (channel_id: the person), _ACCEPT and _DECLINE (channel_id: the
 * DM), _CLOSE, _TRUST. */
void oca_pdm_command(oca_pdm *d, const oca_cmd *c, oca_pdm_write write, void *wctx, oca_queue *to_ui);

/* A channel the daemon described (CHANNEL_INFO, CHANNEL_LIST): remembered when
 * it is an encrypted DM, so its bodies are sealed and opened. */
void oca_pdm_channel(oca_pdm *d, uint64_t channel_id, int e2e);
int  oca_pdm_is_e2e(const oca_pdm *d, uint64_t channel_id);
/* 1 when this device has the session of encrypted DM `channel_id` (asked for
 * or accepted here); an encrypted DM it has not is another device's, and is
 * not shown here. */
int  oca_pdm_holds(const oca_pdm *d, uint64_t channel_id);

/* `text` sealed for the channel's session: the body to send instead (heap), or
 * NULL when this device cannot send in it now (no session here, not open yet,
 * the other device's key not trusted, too long). */
char *oca_pdm_seal(oca_pdm *d, uint64_t channel_id, const char *text);

/* A body that came in an encrypted DM, opened: its text (heap), or
 * OCA_PDM_UNREADABLE when this device cannot read it. An empty body (a deleted
 * message) stays empty. */
char *oca_pdm_unseal(oca_pdm *d, uint64_t channel_id, const uint8_t *body, size_t len);

/* The session limits (OCA_PDM_LIMIT_*). */
void oca_pdm_tick(oca_pdm *d, uint64_t now_ms, oca_pdm_write write, void *wctx, oca_queue *to_ui);

/* Leaving on purpose: every private DM is closed, so the other side is told now
 * rather than in 24 hours. */
void oca_pdm_quit(oca_pdm *d, oca_pdm_write write, void *wctx);

/* Forget everything, wiping every key and every text kept. */
void oca_pdm_free(oca_pdm *d);

/* The safety words of two devices (PRIVATE-DM.md §5): OCA_PDM_SAFETY_WORDS words of
 * the EFF large wordlist, spaced, the same on both sides. */
void oca_pdm_safety_words(uint64_t user_a, const uint8_t pk_a[32], uint64_t user_b, const uint8_t pk_b[32],
                         char out[OCA_PDM_SAFETY_LEN]);
/* The EFF large wordlist, in its published (dice) order: generated from
 * external/eff-wordlist/ by tools/build/eff_words.sh. */
#define OCA_EFF_WORDS 7776
extern const char *const oca_eff_words[OCA_EFF_WORDS];

#endif /* OCA_PDM_H */
