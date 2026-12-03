/*
 * OpenChime incremental frame reassembler (ARCH-9, ARCH-22).
 *
 * TCP delivers a boundary-less byte stream; TLS records fragment it further.
 * This buffer accumulates bytes as they arrive (from ocn_tls_read) and yields
 * complete protocol frames one at a time, applying the two-phase length
 * discipline and the size limits from PROTOCOL.md §2. It is pure logic — no
 * sockets — so it is unit-tested directly (docs/details/TESTING.md §2.2).
 */

#ifndef OCW_FRAMEBUF_H
#define OCW_FRAMEBUF_H

#include <stddef.h>
#include <stdint.h>

/* Max bytes handed to ocw_framebuf_push in one call (a single TLS read). The
 * buffer is sized so a maximal partial frame plus one read always fits, so a
 * caller that drains frames after each push never overflows. */
#define OCW_READ_CHUNK 16384u

typedef struct {
    uint8_t *buf;
    size_t   cap;   /* OCW_MAX_FRAME_SIZE + OCW_READ_CHUNK */
    size_t   len;   /* bytes written into buf */
    size_t   pos;   /* bytes already yielded (consumed) */
} ocw_framebuf;

/* Allocate the backing buffer. Returns 0 on success, -1 on allocation failure. */
int  ocw_framebuf_init(ocw_framebuf *fb);
void ocw_framebuf_free(ocw_framebuf *fb);

/* Append `len` freshly-read bytes. Returns 0, or -1 if the bytes would overflow
 * the buffer (only possible if the caller pushes more than OCW_READ_CHUNK
 * without draining). */
int  ocw_framebuf_push(ocw_framebuf *fb, const uint8_t *data, size_t len);

/* Yield the next complete frame. Returns 1 with frame/flen set to a view valid
 * until the next ocw_framebuf_push; 0 if more bytes are needed; or a negative
 * ocw_result (OCW_E_TOO_LARGE / OCW_E_MALFORMED) for a frame that can never be
 * valid, after which the connection should be dropped. */
int  ocw_framebuf_next(ocw_framebuf *fb, const uint8_t **frame, size_t *flen);

#endif /* OCW_FRAMEBUF_H */
