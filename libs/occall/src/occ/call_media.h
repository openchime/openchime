/*
 * The call media seam (ARCH-113, docs/details/CALLS.md §4-§5): what the
 * client core's call signaling (oca/callsig.h) tells a media engine, and the
 * engine answers. The engine -- capture, Opus, SFrame, the relay socket,
 * jitter buffers, the mixer -- is behind it, so the core links no codec (the
 * TUI has no calls) and a frontend that does calls plugs one in
 * (occ/engine.h).
 */

#ifndef OCC_CALL_MEDIA_H
#define OCC_CALL_MEDIA_H

#include <stddef.h>
#include <stdint.h>

#include "ocw/protocol.h"

#define OCC_CALL_KEY_LEN 16u   /* an SFrame base key */

/* What the core tells a media engine. Every call comes from the network thread;
 * an engine does its own locking. */
typedef struct {
    /* In a call: the relay at host:port, this device's media token and slot.
     * 0 on success. */
    int  (*start)(void *ctx, const char *host, uint16_t port, const uint8_t *token, size_t token_len,
                  uint64_t self_user, uint8_t self_slot);
    /* The participants now, and the epoch: an engine forgets senders no longer
     * here and knows which slot is whose. */
    void (*roster)(void *ctx, uint32_t epoch, const ocw_call_part *parts, int n);
    /* This device's key for `epoch`: encrypt with it once the grace has passed
     * (CALLS.md §5.3). */
    void (*tx_key)(void *ctx, uint32_t epoch, uint8_t slot, const uint8_t key[OCC_CALL_KEY_LEN]);
    /* A sender's key for `epoch`. */
    void (*rx_key)(void *ctx, uint64_t user, uint8_t slot, uint32_t epoch,
                   const uint8_t key[OCC_CALL_KEY_LEN]);
    /* Out of the call. */
    void (*stop)(void *ctx);
    /* Whose shared screen this device shows, 0 for none (REQ-161): of everyone
     * sharing, the one the viewer chose, or whoever began last. An engine
     * starts showing it from a keyframe, which it asks the sharer for. */
    void (*sharer)(void *ctx, uint64_t user);
    /* The video codecs it can decode, OCW_CALL_CODEC_* bits, told on joining. */
    uint8_t codecs;
    /* The connection transport (PROTOCOL.md §5.17), for when UDP cannot reach
     * the relay. Before start, the core hands the engine `send` -- which queues
     * one packet ({seq, stream, ciphertext}) to go out as CALL_MEDIA, from any thread,
     * never blocking -- or NULL when the daemon offers no such transport. The
     * core hands the engine every CALL_MEDIA that comes back through `rx_tcp`.
     * Either may be NULL in an engine that has no use for them. */
    void (*tcp)(void *ctx, int (*send)(void *sctx, uint16_t seq, uint8_t stream, const uint8_t *ct, size_t len),
                void *sctx);
    void (*rx_tcp)(void *ctx, uint64_t sender, uint16_t seq, uint8_t stream, const uint8_t *ct, size_t len);
    /* Nonzero once UDP that worked has gone quiet (AUDIO.md §4): the path has
     * most likely moved to an address the relay will not take for this token,
     * and the core rejoins for a fresh one. NULL in an engine that cannot tell. */
    int  (*lost)(void *ctx);
    /* Whether the daemon lists this device among those sharing (REQ-161): an
     * engine sends its share only once it does, and stops when it no longer
     * does. NULL in an engine that never shares. */
    void (*sharing)(void *ctx, int on);
} occ_call_media;

#endif
