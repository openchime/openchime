/*
 * The call media relay (REQ-150/151, ARCH-18/73), run by the net loop.
 *
 * It forwards opaque payloads between the participants of a call -- an SFU that
 * never decodes, and cannot: every payload is an SFrame ciphertext whose keys
 * only the participants' devices hold (ARCH-113). The net loop owns the UDP
 * socket, watches it with the rest of its descriptors, and calls
 * ocd_relay_on_readable when it is readable; it authorizes and revokes
 * participants as calls change, and calls ocd_relay_sweep on its tick. Nothing
 * here blocks, allocates per packet, or takes a lock: it is the loop's.
 *
 * A participant is found by its token, which leads every packet it sends, and a
 * call's participants are a list, so neither the lookup nor the fan-out walks
 * the table (ARCH-22). Each forwarded packet goes to the call's other
 * participants in one sendmmsg.
 *
 * Every packet names its stream (audio.h). A camera's packets go only while the
 * net loop says that participant's camera is on, and only to those whose
 * subscription takes them: every camera, until a participant names whose it
 * wants (CALL_VIDEO_SUB). Audio and a shared screen go to everyone.
 *
 * A participant whose network passes no UDP sends and receives over its
 * connection instead (CALL_MEDIA, PROTOCOL.md §5.17): the loop hands such a
 * packet to ocd_relay_from_tcp, and the relay hands packets for such a
 * participant back through hooks.tcp_send. A participant is on whichever
 * transport its latest packet came by, so one can move either way mid-call.
 *
 * A call being recorded (CALLS.md §8) has a Recorder in it, which the net loop
 * runs: every packet any participant of that call sends is handed to it
 * through hooks.record, as it would be relayed to a participant who takes
 * every camera -- still SFrame, which the Recorder opens with the keys sealed
 * to it -- and what it says back (a NACK, a keyframe request) is put into the
 * call with ocd_relay_inject, as from its own user.
 */

#ifndef OCD_RELAY_H
#define OCD_RELAY_H

#include <stddef.h>
#include <stdint.h>

#include "ocd/audio.h"

typedef struct ocd_relay ocd_relay;

typedef struct {
    /* The silence sweep dropped this participant (no packet for the silence
     * interval): the loop takes them out of their call. Called after the sweep
     * has finished, so it may authorize and revoke. */
    void (*gone)(void *ctx, const uint8_t *token, size_t len);
    /* A packet for a participant on the connection transport: `sender`'s
     * `seq` and ciphertext, for the loop to write as CALL_MEDIA to connection
     * `conn_id`, or to drop if that connection is backed up. */
    void (*tcp_send)(void *ctx, uint64_t conn_id, uint64_t sender, uint16_t seq, uint8_t stream,
                     const uint8_t *ct, size_t len);
    /* A packet of a call being recorded (ocd_relay_set_recorded): `sender`'s
     * `seq`, stream and ciphertext, for the Recorder. Never one it injected
     * itself, nor a keep-alive. NULL: nothing is recorded. */
    void (*record)(void *ctx, uint64_t call_id, uint64_t sender, uint16_t seq, uint8_t stream,
                   const uint8_t *ct, size_t len);
} ocd_relay_hooks;

/* Relay over an already-bound UDP socket, which the caller keeps and closes.
 * Sets it non-blocking, asks for large buffers (a screen share's keyframe is a
 * burst of a hundred packets or more), and turns on the reporting of each
 * packet's destination address, so each participant is answered from the
 * address it wrote to. NULL on allocation failure. */
ocd_relay *ocd_relay_open(int udp_fd, const ocd_relay_hooks *hooks, void *ctx);
void      ocd_relay_close(ocd_relay *r);

/* Register a participant: `token` (OCD_AUDIO_TOKEN_RAND..OCD_AUDIO_TOKEN_MAX bytes)
 * becomes theirs, in call `call_id`, speaking as `user_id` from connection
 * `conn_id`. Re-authorizing a known token moves it. 0, or -1 when the table is
 * full or the token is not a usable length. */
int  ocd_relay_authorize(ocd_relay *r, uint64_t call_id, uint64_t user_id, uint64_t conn_id,
                        const uint8_t *token, size_t len);

/* A packet connection `conn_id` sent as CALL_MEDIA: relayed as a UDP one from
 * that participant would be, and the participant is now on the connection
 * transport. 0, or -1 if the connection is no participant. */
int  ocd_relay_from_tcp(ocd_relay *r, uint64_t conn_id, uint16_t seq, uint8_t stream,
                       const uint8_t *ct, size_t len);

/* The camera of the participant on connection `conn_id` is on (1) or off (0):
 * its camera stream is relayed only while on. A participant starts with it off,
 * and authorizing a token again turns it off. 0, or -1 if the connection is no
 * participant. */
int  ocd_relay_set_camera(ocd_relay *r, uint64_t conn_id, int on);
/* Whose cameras the participant on connection `conn_id` receives: every one
 * (`all`), or the `n` users named (at most OCW_MAX_CALL_PARTICIPANTS). A
 * participant starts with every one. 0, or -1 if the connection is no
 * participant or `n` is too many. */
int  ocd_relay_subscribe(ocd_relay *r, uint64_t conn_id, int all, const uint64_t *users, int n);
/* Whose shared screen the participant on connection `conn_id` receives:
 * `sharer`'s, or every one with 0 -- where a participant starts (REQ-161). A
 * share's packets on OCW_CALL_STREAM_SHARE are its frames only (its viewers'
 * control packets travel on the audio stream), so this filters nothing else.
 * 0, or -1 if the connection is no participant. */
int  ocd_relay_share_subscribe(ocd_relay *r, uint64_t conn_id, uint64_t sharer);
void ocd_relay_revoke(ocd_relay *r, const uint8_t *token, size_t len);

/* Call `call_id` is being recorded (1) or no longer (0): while it is, each of
 * its packets also goes to hooks.record. 0, or -1 when the table is full. */
int  ocd_relay_set_recorded(ocd_relay *r, uint64_t call_id, int on);

/* Put a packet into call `call_id` as from user `sender` -- the Recorder's
 * control packets, on the audio stream -- to each of its participants by its
 * own transport, as one of theirs would be relayed. Not a camera's, nor
 * empty. 0, or -1 when there is no such call or the packet is not one to send. */
int  ocd_relay_inject(ocd_relay *r, uint64_t call_id, uint64_t sender, uint16_t seq, uint8_t stream,
                     const uint8_t *ct, size_t len);

/* Relay up to `max_packets` waiting datagrams. 1 if it stopped at that bound
 * (more may be waiting: call again next turn), 0 once the socket is drained. */
int  ocd_relay_on_readable(ocd_relay *r, int max_packets);

/* Drop every participant silent for longer than the silence interval, then
 * report each through hooks.gone. */
void ocd_relay_sweep(ocd_relay *r);

/* The silence interval: OCD_AUDIO_SILENCE_MS unless a test shortens it (0 restores). */
void ocd_relay_set_silence_ms(ocd_relay *r, uint64_t ms);

/* The clock, in milliseconds, that silence is measured on: the monotonic clock
 * unless a test drives its own, so a sweep's verdict is the test's to decide
 * rather than the scheduler's (NULL restores). Set it before authorizing anyone. */
void ocd_relay_set_clock(ocd_relay *r, uint64_t (*now_ms)(void));

/* How many datagrams have been taken off the socket, relayed or dropped; the
 * loop's thread. */
uint64_t ocd_relay_received(const ocd_relay *r);

/* What has crossed the relay's UDP socket since it opened: datagrams and their
 * bytes taken in (every one, relayed or dropped), and sent out (each copy
 * forwarded, the keepalive answers among them). What goes by the connection
 * is not counted. The loop's thread. */
typedef struct {
    uint64_t in_datagrams, in_bytes, out_datagrams, out_bytes;
} ocd_relay_traffic;
void ocd_relay_traffic_of(const ocd_relay *r, ocd_relay_traffic *out);

/* How many participants are registered; for tests. */
size_t ocd_relay_count(const ocd_relay *r);

#endif /* OCD_RELAY_H */
