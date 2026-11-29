/*
 * OpenChime wire protocol v1 — frame codec.
 *
 * Pure encode/decode of the core-messaging-path frames defined in
 * docs/details/PROTOCOL.md. No sockets, no threads, no SQLite: this is the leaf the
 * event loop and DB writer are built on top of, and it is the first thing to
 * be exhaustively unit-tested (docs/details/TESTING.md §2.2).
 *
 * Encoding is explicit and field-by-field (ARCH-7); nothing is memcpy'd over a
 * struct. All integers are big-endian on the wire, converted at the edges
 * (ARCH-9). Decoders return zero-copy views (oc_slice) into the caller's frame
 * buffer, so that buffer must outlive any use of the decoded strings.
 */

#ifndef OPENCHIME_PROTOCOL_H
#define OPENCHIME_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

/* --- Constants (PROTOCOL.md §2.1, §7) ----------------------------------- */

/* The only version this codec speaks. Both sides send it as min AND max, so a
 * mismatched pair is rejected at the handshake with VERSION_TOO_OLD/TOO_NEW
 * rather than discovering the disagreement halfway through a frame.
 *
 * **Bump this whenever a frame's LAYOUT changes** — a new field, a reordering, a
 * field that stops being optional — not only when a frame is added. Adding a
 * frame is safe (an old peer never sends or expects it); changing a layout is
 * not, because both sides still claim the same number while disagreeing about
 * what it means. That is not hypothetical: version 1 was left alone while
 * CHANNEL_INFO and CHANNEL_LIST both grew fields, and the result was a client
 * and daemon that connected happily and then dropped the link on a decode
 * failure, reported as "connection lost — reconnecting" with nothing pointing at
 * the real cause.
 *
 * v2 (2026-07-29): CHANNEL_INFO gained topic/archived and made peer_id
 * unconditional; CHANNEL_LIST gained topic/archived/created_at/preview/
 * preview_author. Shipping client and daemon together (ARCH-61) means there is
 * no compatibility window to preserve — only a mismatch to detect loudly. */
/* 20: sign-in sources and the browser (AUTH.md §8). AUTH_CHALLENGE lists the
 * deployment's sources -- each its id, kind and label -- where it carried a
 * methods byte; AUTH carries the source it signs in through and a proof (the
 * verifier the relay's nonce is the hash of); INVITE_USER carries the address an
 * invite is bound to. AUTH_BEGIN, AUTH_REDIRECT and AUTH_CONTINUE (0x0015-0x0017)
 * are new. Every changed frame is one a client sends or reads before it is
 * signed in, where a mismatch must be a clean refusal, not a misread sign-in.
 *
 * 19: LIST_FILES pages (REQ-143). The request carries a keyset cursor -- the
 * created-at and id of the last row a client already has, 0/0 for the first page
 * -- and FILES says whether more remain. The list was capped at 200 with no way
 * to ask for the next ones, so a channel older than a few hundred files could
 * not be browsed past them; search has had a keyset cursor since it was built,
 * and this is the same shape. Both frames change layout, so the version moves.
 *
 * 18: screen sharing in calls (REQ-161, ARCH-86/87). CALL_JOIN carries the
 * video codecs the joiner can decode, and so does each participant on
 * CALL_JOINED and CALL_ROSTER; CALL_STATE carries who is sharing; CALL_SHARE
 * (0x00AA) is new.
 *
 * 17: calls (REQ-301-305, ARCH-113). CALL_JOIN carries the joiner's device key
 * and whom a start invites; CALL_JOINED and CALL_ROSTER carry each participant's
 * slot and device key and the call's epoch, and CALL_JOINED its starter and start;
 * CALL_INVITE, CALL_DECLINE, CALL_END, CALL_STATE, CALL_KEY and CALL_KEY_FOR
 * (0x00A4-0x00A9) are new. BROADCAST carries the message's kind, so a missed
 * call reads as one rather than as something its starter said. WORKSPACE_INFO
 * carries the call cap.
 *
 * 16: VOICE_PREVIEW_GET (0x00E2) is new -- hear a voice say the audition
 * sentence before choosing it (REQ-292). The answer is the ordinary
 * AUDIO_INFO/CHUNK/END download with message_id 0, which no message has.
 *
 * 15: CAPABILITIES (0x00E1) is new -- the features this daemon offers, by name,
 * told at auth beside WORKSPACE_INFO -- and TTS_INFO loses its `available` byte,
 * which the "tts" capability now answers, so there is one source of truth rather
 * than two that could disagree. Read-aloud's data became files beside the daemon
 * that can be absent (ARCH-111), which is what made a general answer to "does
 * this daemon offer X" worth having; speech-to-text is the second name.
 *
 * 14: every voice on TTS_INFO carries the language it speaks (REQ-291-295,
 * ARCH-111). The voices are a repeated list, so the added field shifts every
 * voice after the first. Read-aloud was English and said so nowhere a program
 * could read; one language still ships, and now it is named.
 *
 * 13: read-aloud (REQ-291-295, ARCH-111). SET_PROFILE, PROFILE_INFO and every
 * USER_LIST entry carry the speaking voice; a USER_LIST entry is inside a
 * repeated list, so the added field shifts every entry after the first.
 * TTS_INFO and AUDIO_GET/INFO/CHUNK/END (0x00DC-0x00E0) are new.
 *
 * 12: every attachment entry — on BROADCAST, THREAD_REPLY, and everything that
 * replays them — carries a media kind, and for a video message its duration,
 * size and poster (REQ-162/165, ARCH-110); FILE_ENTRY carries the kind and
 * duration. An entry sits inside a repeated list, so one added byte shifts every
 * entry after the first. ATTACH_MEDIA_SET/OK (0x00DA/0x00DB) are new.
 *
 * 11: THREAD_REPLY carries whether the recipient is a PARTICIPANT in the thread
 * (REQ-061, ARCH-104). Participation is derived from message rows the client
 * does not hold — it keeps at most one thread's replies, and only while that
 * thread is open — so the client cannot compute its own, and without being told
 * it passed 0 for the evaluator's thread_reply input and never raised a toast
 * for a reply the daemon had already decided was worth one. The byte rides the
 * fixed part rather than the tail, which already holds the optional attachment
 * list. It carries the INPUT, not the verdict: the recipient still asks
 * oc_notify_decide with its own mute, level, priority people, schedule and
 * pause, because a second thing deciding is what ARCH-103 exists to prevent.
 *
 * 10: SEND carries an optional forward SOURCE (channel + message), and FORWARD
 * (0x00D9) carries the reference the daemon resolves from it (REQ-057). The
 * source rides SEND's fixed part rather than its tail: that tail already holds
 * an optional attachment list, BROADCAST's holds two optional fields, and a
 * third sharing one is how a decoder loses its place.
 *
 * 9: SET_PROFILE moves to 0x00D8, off the opcode it shared with SET_PRESENCE,
 * and the profile frames grow. Both halves are wire changes the version exists
 * to make loud: the two types were both C->S, so the dispatch chain reached
 * presence first and a profile payload was decoded as a presence one; and
 * SET_PROFILE, PROFILE_INFO and USER_LIST all gain fields, USER_LIST being a
 * repeated list where one added field shifts every entry after the first.
 *
 * 8: TYPING and TYPING_UPDATE move to 0x007E/0x007F, off the two opcodes they
 * shared with PROFILE_INFO and LIST_FILE_CHANNELS. No frame's layout changed, so
 * this is the one case the rule above does not cover — but it is a wire change
 * of exactly the kind the version exists to make loud: a v7 peer's TYPING is a
 * v8 peer's PROFILE_INFO, decoded as a different struct rather than rejected.
 *
 * 7: USER_LIST carries title, timezone and custom status (REQ-289) — a repeated
 * list, so an added field shifts every entry after the first.
 *
 * 6: NOTIFY_PREFS drops the three DND-window fields — the recurring schedule is
 * its own frame (REQ-136), and SET_DND is retired with them.
 *
 * 5: PRESENCE_UPDATE carries the do-not-disturb FACT beside the status byte
 * (REQ-122/278). One byte appended to a fixed frame is still a layout change,
 * and the rule above has no exception for small ones.
 *
 * 21: every call participant (CALL_JOINED, CALL_ROSTER) carries a flags byte
 * after its codecs: OC_CALL_PART_AWAY marks one whose connection went and whose
 * seat is held for its rejoin, so the others can say so. A repeated entry, so
 * the byte shifts every participant after the first.
 *
 * 22: AUTH carries `state` after its proof: a direct connection's sign-in
 * (AUTH.md §8.5) comes back from the provider with a code and a state, and the
 * daemon matches the state to the sign-in it began. A field appended to AUTH
 * is a layout change like any other.
 *
 * 4: USER_LIST carries each user's avatar attachment id. A frame LAYOUT
 * change, not merely a new frame, so the version must move — a v3 client decoding a
 * v4 user list reads the next entry's fields shifted by eight bytes and reports only
 * "connection lost" (ARCH-61 ships the two together).
 *
 * 23: actions (REQ-058, ARCH-115). ACTION (0x00FC) is a new frame, which alone
 * would need no bump; but every excerpt the daemon builds now says whether its
 * message is an action -- CHANNEL_LIST's preview_action, SEARCH_RESULTS,
 * ACTIVITY_ENTRY, THREAD_SUMMARY, PINNED_MSG, SAVED_MSG and FORWARD's
 * src_action -- and each is a byte appended to a layout.
 *
 * 24: an invite more than one person may redeem (REQ-026, a shareable link).
 * INVITE_USER carries `uses`, INVITE_CREATED `uses`, and each INVITE_LIST
 * entry `uses` and `used`: fields appended to three layouts.
 *
 * 25: WORKSPACE_INFO carries the workspace's `mode` (OPENCHIME_MODE: normal,
 * development, demo), so a client can say it is in a public demo (AUTH.md
 * §8.12). A byte appended to a layout.
 *
 * 26: CHANNEL_INFO and each CHANNEL_LIST entry carry `e2e`: 1 for a DM whose
 * messages are encrypted end to end (PRIVATE-DM.md), whose bodies the daemon
 * cannot read. A byte appended to two layouts.
 *
 * 27: WORKSPACE_INFO carries `max_video_size`, the daemon's cap on a video
 * message (OPENCHIME_MAX_VIDEO_SIZE), which a client's recorder stays within
 * (REQ-164). A u64 appended to a layout.
 *
 * 28: SEARCH carries `sort` and `cursor_rank`, and each SEARCH_RESULTS entry its
 * `rank`, so search can be ordered oldest first or by relevance and still be
 * paged by a keyset (REQ-080). Fields appended to two layouts, one of them a
 * repeated entry.
 *
 * 30: each USER_LIST entry carries `flags`, OC_USER_SYSTEM marking the
 * workspace's own sender (the welcome a new member is sent), which a client
 * draws as the workspace and keeps out of its people lists. A byte appended
 * to a repeated entry. (29 was set aside and not used.)
 *
 * 31: BROADCAST (and MSG_RESTORED, its layout) and THREAD_REPLY carry
 * `broadcast_held`, 1 when the body's @here, @channel or @everyone got no
 * mention row and so notifies nobody (REQ-221): the daemon's answer, which a
 * client reads instead of guessing the channel's size. A byte in each fixed
 * part, ahead of the body.
 *
 * 32: the byte is `broadcast_stored` instead, 1 when the send stored a
 * broadcast mention row for the message, whatever its body says now; a
 * client counts a broadcast the current body holds only when it is 1. Held
 * depended on the body, which an edit changes without storing mentions, so a
 * client had to guess it from the text before the edit, and history loaded
 * after an edit could not say a row existed. Same layout, a new meaning.
 *
 * 33: AUDIT_QUERY carries `family`, `actor_id` and `action`, filters the daemon
 * applies, so a page holds only matching entries however sparse they are and
 * paging back by `before_ms` keeps the filter (REQ-251). Fields appended to a
 * fixed layout.
 *
 * 34: THREAD_META carries `n_repliers` (u8, at most 3) and that many u64 user
 * ids, the thread's most recent distinct repliers, newest first, and is sent
 * live to the channel's members when a reply is posted or deleted, not only in
 * backfill (REQ-060). Fields appended to a fixed layout.
 *
 * 35: TYPING and TYPING_UPDATE carry `thread_root` (u64, 0 for the main
 * scroll), so typing shows in the thread it is in (REQ-121). Fields appended to
 * fixed layouts.
 *
 * 36: SEND_REPLY and THREAD_REPLY carry `also_channel` (u8) and BROADCAST
 * carries `parent_id` (u64, 0 for an ordinary message), each in the fixed part
 * ahead of the body: a thread reply can also be posted to the channel's main
 * scroll (REQ-062).
 *
 * 37: each NOTIFY_PREFS entry carries `follow_threads` (u8), every thread in
 * the conversation followed (REQ-282). Fields appended to a repeated entry.
 *
 * 38: SAVE_ITEM, SAVED_UPDATED and SAVED_MSG carry `remind_at_ms` (u64, 0 for
 * none), a saved item's reminder (REQ-283), and activity has a new kind,
 * OC_ACT_REMINDER, for one that fired. Fields appended to fixed layouts.
 *
 * 39: an attachment entry may be a snippet (media kind 2, REQ-226), which
 * carries `title` and `language` where a video carries its facts, and
 * ATTACH_MEDIA_SET marks one with them and its searchable text. A client of 38
 * would refuse a message carrying the new kind, so the version moves.
 *
 * 40: PROFILE_INFO carries the person's values for the workspace's own profile
 * fields: a count (u8) and that many { field_id (u64), value (str) }. Fields
 * appended to a fixed layout. SET_PROFILE_FIELD, PROFILE_FIELDS and
 * SET_PROFILE_FIELD_VALUE (0x0137-0x0139) are new.
 *
 * 41: out of office (REQ-122). Each USER_LIST entry and PROFILE_INFO (after its field list) carry
 * `ooo_start` (u64), `ooo_end` (u64) and `ooo_message` (str): fields appended to
 * a repeated entry and to a fixed layout. SET_OUT_OF_OFFICE (0x013A) is new.
 *
 * 42: channel managers (REQ-036b). CHANNEL_INFO carries `creator_id` (u64) and
 * `n_managers` (u16) with that many u64 user ids: fields appended to a fixed
 * layout. CHANNEL_ADD_MANAGER and CHANNEL_REMOVE_MANAGER (0x013B, 0x013C) are
 * new.
 *
 * 43: each EMOJI_LIST entry carries `created_at` (u64), `n_aliases` (u8) and
 * that many old names (str), which a rename keeps resolving (REQ-072). Fields
 * appended to a repeated entry. RENAME_EMOJI (0x013D) is new.
 *
 * 44: UPLOAD_BEGIN carries `media_kind` (u8), so a snippet's text past
 * OC_SNIPPET_MAX_SIZE is refused before its bytes are sent (REQ-226). A field
 * appended to a fixed layout.
 *
 * 45: WORKSPACE_INFO carries `audience` (str), the workspace's audience id
 * with OpenChime's services, empty when it is not enrolled: an email link names
 * a workspace by it (CLIENT.md, "Links"). A field appended to a fixed layout.
 *
 * 46: each AUDIT_PAGE entry carries `channel_id` (u64, 0 for none), the channel
 * the entry happened in: a channel's own changes, and a moderated message or
 * member in it, so a reader can go there (REQ-251). A field appended to a
 * repeated entry.
 *
 * 47: camera video in calls (REQ-160). CALL_MEDIA carries `stream` (u8) after
 * `seq` both ways, as the relay's datagrams now do; a participant's flags byte
 * gains OC_CALL_PART_CAMERA; CALL_CAMERA and CALL_VIDEO_SUB (0x00AC, 0x00AD) are
 * new. A field inserted in a fixed layout.
 *
 * 48: the export of a video message (ARCH-135). EXPORT_GET, EXPORT_INFO,
 * EXPORT_CHUNK and EXPORT_END (0x013E-0x0141) are new, as is the error
 * EXPORT_UNAVAILABLE (3074) and the capability `h264-export`.
 *
 * 52: a mute for a set time (REQ-137). SET_MUTE carries `minutes` (u32) after
 * `muted`, and each NOTIFY_PREFS entry `muted_until_ms` (u64) after
 * `follow_threads`: a field appended to a fixed layout and one to a repeated
 * entry.
 *
 * 53: SEARCH carries `channel_id` (u64) after `cursor_rank`, a search limited
 * to one conversation by id, a DM's included (REQ-080). A field appended to a
 * fixed layout.
 *
 * 54: SYNC and SYNC_DONE (0x015C, 0x015D), a test harness's barrier: the daemon
 * answers SYNC once everything the connection sent before it has been done and
 * sent, and only with its test hooks enabled. New frames. */
#define OC_PROTOCOL_VERSION 54u

/* The version stamped on HELLO, WELCOME and REJECT, forever. Negotiation cannot
 * be allowed to depend on its own outcome: if the handshake frames carried the
 * current version, then the frames that exist to *discover* a version mismatch
 * would themselves be a version mismatch. Freezing them at 1 is what makes
 * "your peer is too old" expressible rather than undecodable — so their layout
 * can never change either, and a new handshake field means a new frame. */
#define OC_HANDSHAKE_VERSION 1u

/* Transport conventions (see PROTOCOL.md §1). The binary protocol shares TLS
 * port 443 with the future HTTP/webhook surface, demultiplexed by ALPN: a
 * client offers OC_ALPN_PROTO, and the daemon routes that to the binary
 * handler (anything else is HTTP). Clients dial OC_DEFAULT_PORT unless a SRV
 * record or .well-known metadata overrides the port. */
#define OC_ALPN_PROTO   "oc/1"     /* ALPN id for the binary protocol */
/* The daemon also advertises HTTP/1.1, because a webhook sender is an ordinary
 * HTTPS client that always offers an ALPN list: advertising oc/1 alone makes the
 * server abort every such handshake with `no_application_protocol` before the
 * HTTP handler is reached. Second in the server's preference order, so a peer
 * offering both still lands on the binary protocol. */
#define OC_ALPN_HTTP11  "http/1.1" /* ALPN id for the HTTP/webhook surface */
#define OC_DEFAULT_PORT 443        /* default client connect port */
#define OC_HEADER_SIZE      8u     /* length(4) + version(2) + msg_type(2) */
#define OC_LENGTH_MIN       4u     /* version(2) + msg_type(2), empty payload */
#define OC_MAX_FRAME_SIZE   66560u /* 65 KiB, total on wire (4 + length) */
#define OC_MAX_BODY_SIZE    65536u /* 64 KiB, message body cap (REQ-054) */
#define OC_IDEM_SIZE        16u    /* 128-bit idempotency token, fixed width */
/* Attachment transfer (REQ-140, ARCH-69). A chunk's data must leave room for the
 * frame header + the chunk's fixed fields under OC_MAX_FRAME_SIZE. */
#define OC_ATTACH_CHUNK_SIZE   65024u /* 63.5 KiB data per UPLOAD/DOWNLOAD chunk  */
#define OC_MAX_ATTACHMENT_SIZE (200ull * 1024 * 1024) /* 200 MiB cap, fixed       */

/* --- Message types (PROTOCOL.md §9) ------------------------------------- */

typedef enum {
    OC_MSG_HELLO            = 0x0001, /* C->S, frozen@v1 */
    OC_MSG_WELCOME          = 0x0002, /* S->C, frozen@v1 */
    OC_MSG_REJECT           = 0x0003, /* S->C, frozen@v1, fatal */
    OC_MSG_AUTH             = 0x0010, /* C->S */
    OC_MSG_AUTH_OK          = 0x0011, /* S->C */
    OC_MSG_AUTH_CHALLENGE   = 0x0012, /* S->C */
    OC_MSG_LOGOUT           = 0x0013, /* C->S */
    OC_MSG_WORKSPACE_INFO   = 0x0014, /* S->C, pushed after AUTH_OK */
    OC_MSG_AUTH_BEGIN       = 0x0015, /* C->S, pre-auth: start a browser sign-in (AUTH.md §8.1) */
    OC_MSG_AUTH_REDIRECT    = 0x0016, /* S->C: the authorize URL the daemon built */
    OC_MSG_AUTH_CONTINUE    = 0x0017, /* S->C: a first step that is correct but not sufficient */
    OC_MSG_AUTH_DEVICE_BEGIN = 0x0018, /* C->S, pre-auth: ask for a device code (AUTH.md §8.11) */
    OC_MSG_AUTH_DEVICE      = 0x0019, /* S->C: the user code, where to enter it, and the device code */
    OC_MSG_AUTH_DEVICE_POLL = 0x001A, /* C->S, pre-auth: has the code been approved? */
    OC_MSG_AUTH_DEVICE_TOKEN = 0x001B, /* S->C: approved -- the token to present on AUTH */
    OC_MSG_WORKSPACE_ADDRESS = 0x001C, /* S->C, after WORKSPACE_INFO: the workspace's address now */
    OC_MSG_RESET_CREDENTIAL  = 0x001D, /* C->S, owner/admin: a one-time link to set a local password */
    OC_MSG_CREDENTIAL_RESET  = 0x001E, /* S->C: the link's token, for the person it is for */
    OC_MSG_ENABLE_USER       = 0x001F, /* C->S, owner/admin: bring a removed member back */
    OC_MSG_SEND             = 0x0020, /* C->S */
    OC_MSG_SEND_ACK         = 0x0021, /* S->C */
    OC_MSG_BROADCAST        = 0x0022, /* S->C */
    OC_MSG_CLIENT_ACK       = 0x0023, /* C->S */
    OC_MSG_EDIT             = 0x0024, /* C->S (REQ-051) */
    OC_MSG_DELETE           = 0x0025, /* C->S (REQ-052) */
    OC_MSG_MSG_EDITED       = 0x0026, /* S->C, edit fan-out */
    OC_MSG_MSG_DELETED      = 0x0027, /* S->C, tombstone fan-out */
    OC_MSG_REACT            = 0x0028, /* C->S (REQ-070) */
    OC_MSG_REACTION_UPDATED = 0x0029, /* S->C, reaction fan-out */
    OC_MSG_LIST_REACTIONS   = 0x002A, /* C->S (REQ-071) */
    OC_MSG_REACTIONS        = 0x002B, /* S->C */
    OC_MSG_SEND_REPLY       = 0x002C, /* C->S (REQ-060), a threaded reply */
    OC_MSG_THREAD_REPLY     = 0x002D, /* S->C, reply fan-out (not in main scroll) */
    OC_MSG_LIST_THREAD      = 0x002E, /* C->S, open a thread */
    OC_MSG_THREAD           = 0x002F, /* S->C, a thread's replies */
    OC_MSG_THREAD_META      = 0x0032, /* S->C, a parent's reply count and repliers (backfill, live) */
    OC_MSG_READ_CURSOR      = 0x0033, /* S->C, a member's read cursor advanced (REQ-090 seen-by) */
    OC_MSG_HISTORY_REQUEST  = 0x0034, /* C->S, page BACKWARDS through a channel (§6.3) */
    OC_MSG_HISTORY_AROUND   = 0x006A, /* C->S (REQ-232), the messages AROUND an id */
    OC_MSG_PIN              = 0x0035, /* C->S (REQ-230), pin/unpin a message */
    OC_MSG_PIN_UPDATED      = 0x0036, /* S->C, pin fan-out to every channel member */
    OC_MSG_LIST_PINS        = 0x0037, /* C->S, a channel's pinned messages */
    OC_MSG_PINNED_MSG       = 0x0038, /* S->C, one pinned message (streamed, body included) */
    OC_MSG_PINS             = 0x0039, /* S->C, terminator of a LIST_PINS response */
    OC_MSG_LIST_MEMBERS     = 0x003A, /* C->S (REQ-031), a channel's members */
    OC_MSG_MEMBER_ENTRY     = 0x003B, /* S->C, one channel member (streamed) */
    OC_MSG_MEMBERS          = 0x003C, /* S->C, terminator of a LIST_MEMBERS response */
    OC_MSG_LIST_FILES       = 0x003D, /* C->S (REQ-143), files in a channel (0 = everywhere) */
    OC_MSG_FILE_ENTRY       = 0x003E, /* S->C, one shared file (streamed) */
    OC_MSG_FILES            = 0x003F, /* S->C, terminator of a LIST_FILES response */
    OC_MSG_CREATE_CHANNEL     = 0x0050, /* C->S (REQ-050) */
    OC_MSG_CHANNEL_INFO       = 0x0051, /* S->C, ack for create/join/leave/invite/remove */
    OC_MSG_LIST_CHANNELS      = 0x0052, /* C->S */
    OC_MSG_CHANNEL_LIST       = 0x0053, /* S->C */
    OC_MSG_JOIN_CHANNEL       = 0x0054, /* C->S */
    OC_MSG_LEAVE_CHANNEL      = 0x0055, /* C->S */
    OC_MSG_INVITE_TO_CHANNEL  = 0x0056, /* C->S (REQ-033, channel-level) */
    OC_MSG_REMOVE_FROM_CHANNEL= 0x0057, /* C->S (REQ-033, channel-level) */
    OC_MSG_OPEN_DM            = 0x0058, /* C->S, open/get a 1:1 DM (REQ-050) */
    OC_MSG_CREATE_WEBHOOK     = 0x0059, /* C->S, mint an incoming-webhook token (REQ-170) */
    OC_MSG_WEBHOOK_INFO       = 0x005A, /* S->C, the minted webhook id + token (shown once) */
    OC_MSG_LIST_WEBHOOKS      = 0x005B, /* C->S, list a channel's webhooks (REQ-170) */
    OC_MSG_WEBHOOK_LIST       = 0x005C, /* S->C, the webhook list (no tokens) */
    OC_MSG_DELETE_WEBHOOK     = 0x005D, /* C->S, remove a webhook */
    OC_MSG_WEBHOOK_DELETED    = 0x005E, /* S->C, ack for DELETE_WEBHOOK */
    OC_MSG_UPDATE_CHANNEL     = 0x005F, /* C->S (REQ-034/035/036), mutate a channel */
    /* Webhook lifecycle. `webhooks.disabled` already existed and nothing
     * could set it. **Reveal is impossible and deliberately absent**: only the
     * token's SHA-256 is stored, so a lost token can be rotated but never shown
     * again — the UI has to say so rather than offer a button that cannot work. */
    /* Mute (REQ-137) and mark-unread (REQ-235). SET_READ_CURSOR is
     * deliberately NOT the ack path: CLIENT_ACK only ever advances (the daemon takes
     * MAX), because a replayed ack must not rewind anyone's cursor. Marking unread is
     * an explicit act and gets an explicit op. */
    /* Custom status (REQ-241/122) and profile fields (REQ-240).
     * PROFILE carries everything a client shows about a person, so a roster needs one
     * frame per user rather than one per field. */
    /* which channels hold files, and how many. The Files view's left column
     * was built from the 200-row page, so a channel whose last upload was older than
     * that simply did not appear. One aggregate query answers it exactly. */
    /* REQ-182: the caller's own active sessions. `sessions` has carried device_label
     * and last_seen_ms since migration 0001 and only REVOKE could reach them, so you
     * could sign out everywhere without ever seeing what "everywhere" was. */
    /* REQ-134: the level for channels with no per-channel override. Rides the
     * NOTIFY_PREFS frame back, so a client learns it with the rest. */
    OC_MSG_SET_NOTIFY_DEFAULT = 0x0077,
    OC_MSG_SET_AVATAR         = 0x0078, /* C->S, my avatar attachment id */
    OC_MSG_OPEN_GROUP_DM      = 0x0079, /* C->S, open/create a group DM (REQ-056) */
    OC_MSG_ADD_EMOJI          = 0x007A, /* C->S, name + attachment id (REQ-072) */
    OC_MSG_DELETE_EMOJI       = 0x007B, /* C->S, name */
    OC_MSG_LIST_EMOJI         = 0x007C, /* C->S, ask for the catalogue */
    OC_MSG_EMOJI_LIST         = 0x007D, /* S->C, the catalogue (also a push) */ /* C->S */
    OC_MSG_LIST_SESSIONS      = 0x0075, /* C->S */
    OC_MSG_SESSION_LIST       = 0x0076, /* S->C, never the tokens */
    OC_MSG_LIST_FILE_CHANNELS = 0x0073, /* C->S */
    OC_MSG_FILE_CHANNELS      = 0x0074, /* S->C, (channel_id, count) pairs */
    OC_MSG_SET_STATUS         = 0x006F, /* C->S, my custom status (empty text clears) */
    OC_MSG_SET_PROFILE        = 0x00D8, /* C->S, my profile fields (REQ-240) */
    OC_MSG_PROFILE_INFO       = 0x0072, /* S->C, a user's full profile (also a push) */
    OC_MSG_SET_MUTE           = 0x006D, /* C->S, mute/unmute a conversation */
    OC_MSG_SET_READ_CURSOR    = 0x006E, /* C->S, set the cursor (may move BACK) */
    OC_MSG_SET_WEBHOOK_STATE  = 0x006B, /* C->S, enable/disable one */
    OC_MSG_ROTATE_WEBHOOK     = 0x006C, /* C->S, mint a new token for it */
    /* Saved items + activity feed (REQ-231/139, ARCH-95). 0x0060-0x0061 are
     * taken; this family starts at the next free run. */
    OC_MSG_SAVE_ITEM        = 0x0062, /* C->S, save/unsave a message (private) */
    OC_MSG_SAVED_UPDATED    = 0x0063, /* S->C, ack to the actor only */
    OC_MSG_LIST_SAVED       = 0x0064, /* C->S, my saved items */
    OC_MSG_SAVED_MSG        = 0x0065, /* S->C, one saved message (streamed) */
    OC_MSG_SAVED            = 0x0066, /* S->C, terminator */
    OC_MSG_LIST_ACTIVITY    = 0x0067, /* C->S (REQ-139), what involved me — or what I have not read */
    OC_MSG_ACTIVITY_ENTRY   = 0x0068, /* S->C, one activity item (streamed) */
    OC_MSG_ACTIVITY         = 0x0069, /* S->C, terminator + the seen watermark */
    OC_MSG_SET_PRESENCE     = 0x0070, /* C->S, set own presence (REQ-120) */
    OC_MSG_PRESENCE_UPDATE  = 0x0071, /* S->C, a user's presence changed */
    /* Moved off 0x0072/0x0073 in v8: those two values were each carried by a
     * second message type (PROFILE_INFO, LIST_FILE_CHANNELS). Each pair was
     * direction-disjoint, so nothing misdecoded — but the safety came from the
     * dispatch chains happening to hold one branch per value, which is a
     * property the next inbound branch silently removes. Typing moves rather
     * than the other two because it is the only contiguous pair among them, so
     * two values buy back both collisions. Every opcode now carries exactly one
     * message type, which is what scripts/test/suite/opcodes.sh enforces with no
     * exceptions. */
    OC_MSG_TYPING           = 0x007E, /* C->S, "I am typing" in a channel (REQ-121) */
    OC_MSG_TYPING_UPDATE    = 0x007F, /* S->C, relay of a typing signal */
    OC_MSG_UPLOAD_BEGIN     = 0x0080, /* C->S, declare an attachment upload (REQ-140) */
    OC_MSG_UPLOAD_READY     = 0x0081, /* S->C, id + chunk size + in-flight window */
    OC_MSG_UPLOAD_CHUNK     = 0x0082, /* C->S, one upload chunk */
    OC_MSG_UPLOAD_ACK       = 0x0083, /* S->C, window advance */
    OC_MSG_UPLOAD_END       = 0x0084, /* C->S, finish the upload */
    OC_MSG_UPLOAD_OK        = 0x0085, /* S->C, upload finalized (id + size + sha256) */
    OC_MSG_DOWNLOAD_BEGIN   = 0x0086, /* C->S, request an attachment (REQ-141) */
    OC_MSG_DOWNLOAD_INFO    = 0x0087, /* S->C, metadata preceding the bytes */
    OC_MSG_DOWNLOAD_CHUNK   = 0x0088, /* S->C, one download chunk */
    OC_MSG_DOWNLOAD_END     = 0x0089, /* S->C, all bytes sent */
    OC_MSG_TRANSFER_CANCEL  = 0x008A, /* C->S, abort an in-progress transfer */
    /* Catch-up in one round trip (REQ-238). CLIENT_ACK is per channel,
     * so "mark everything read" cost one frame per conversation and a workspace
     * with sixty of them paid sixty round trips for one menu item. Carries
     * nothing: the caller is the session, and the cursor each channel advances
     * to is that channel's newest message AT THE DAEMON -- which is the only
     * definition of "everything" that is true when the request arrives rather
     * than when it was sent. Not a replacement for CLIENT_ACK, which says
     * something narrower and is still what entering a conversation sends. */
    OC_MSG_MARK_ALL_READ    = 0x008B, /* C->S, advance every membership's cursor */
    /* A channel's long-form description (REQ-034, ARCH-93), on frames of its own.
     * The topic rides every CHANNEL_LIST entry; a description up to
     * OC_MAX_DESCRIPTION bytes on every entry is what would make the list of a
     * large workspace stop fitting one frame, so it is asked for when a
     * conversation's About is opened instead. CHANNEL_DESCRIPTION is both the
     * answer to that and the fan-out when UPDATE_CHANNEL changes it, the way
     * MSG_EDITED is both the edit's ack and its broadcast. */
    OC_MSG_GET_CHANNEL_DESCRIPTION = 0x008C, /* C->S {channel_id} */
    OC_MSG_CHANNEL_DESCRIPTION     = 0x008D, /* S->C {channel_id, description} */
    OC_MSG_REVOKE_SESSION          = 0x008E, /* C->S {session_id}: sign one of your devices out */
    OC_MSG_SET_NOTIFY_PREF  = 0x0090, /* C->S, set a channel's notification level (REQ-130) */
    /* 0x0091 was SET_DND, REQ-131's single quiet window. REQ-136 replaced it
     * with a schedule (0x00CC) that states ALLOWED hours, so the op is retired
     * rather than redefined: the same number meaning the opposite thing is how a
     * client and a daemon agree loudly and behave differently. */
    OC_MSG_LIST_NOTIFY_PREFS= 0x0092, /* C->S, request all notification settings */
    OC_MSG_NOTIFY_PREFS     = 0x0093, /* S->C, DND + per-channel levels (also a sync push) */
    OC_MSG_SET_CLIENT_SETTING  = 0x0094, /* C->S, upsert a synced client setting (empty value = delete) */
    OC_MSG_LIST_CLIENT_SETTINGS= 0x0095, /* C->S, request a client_type bucket's settings */
    OC_MSG_CLIENT_SETTINGS     = 0x0096, /* S->C, a bucket snapshot (also a device-sync push) */
    OC_MSG_STORAGE_STATUS_REQ  = 0x0097, /* C->S, owner/admin: ask for storage usage (REQ-214) */
    OC_MSG_STORAGE_STATUS      = 0x0098, /* S->C, usage + policy + what maintenance reclaimed */
    OC_MSG_AUDIT_QUERY         = 0x0099, /* C->S, owner/admin: page the audit log (REQ-251) */
    OC_MSG_AUDIT_PAGE          = 0x009A, /* S->C, a page of entries, newest first */
    OC_MSG_CALL_JOIN        = 0x00A0, /* C->S, join a call this user is invited to (REQ-150/301) */
    OC_MSG_CALL_LEAVE       = 0x00A1, /* C->S, leave the call */
    OC_MSG_CALL_JOINED      = 0x00A2, /* S->C, to the joiner: UDP endpoint/token, slot, epoch, roster */
    OC_MSG_CALL_ROSTER      = 0x00A3, /* S->C, to participants: roster and epoch changed */
    OC_MSG_CALL_INVITE      = 0x00A4, /* C->S, a participant invites more people (REQ-302) */
    OC_MSG_CALL_DECLINE     = 0x00A5, /* C->S, an invitee declines */
    OC_MSG_CALL_END         = 0x00A6, /* C->S, the starter ends the call for everyone */
    OC_MSG_CALL_STATE       = 0x00A7, /* S->C, a call as the Calls section lists it (REQ-303) */
    OC_MSG_CALL_KEY         = 0x00A8, /* C->S, a participant's media key sealed to each other (ARCH-113) */
    OC_MSG_CALL_KEY_FOR     = 0x00A9, /* S->C, one sealed media key, from its sender */
    OC_MSG_CALL_SHARE       = 0x00AA, /* C->S, start or stop sharing a screen in the call (REQ-161) */
    OC_MSG_CALL_MEDIA       = 0x00AB, /* both ways: a media packet over the connection, when UDP cannot reach the relay */
    OC_MSG_CALL_CAMERA      = 0x00AC, /* C->S, turn this participant's camera on or off in the call (REQ-160) */
    OC_MSG_CALL_VIDEO_SUB   = 0x00AD, /* C->S, whose cameras the relay sends this participant (REQ-160) */
    OC_MSG_CALL_START       = 0x00AE, /* C->S, start a call with a subject and invitees, and join it (CALLS.md §1) */
    OC_MSG_CALL_SUBJECT     = 0x00AF, /* C->S, rename the call (CALLS.md §1) */
    OC_MSG_REGISTER_DEVICE_TOKEN   = 0x00B0, /* C->S, register a mobile push token (REQ-132) */
    OC_MSG_UNREGISTER_DEVICE_TOKEN = 0x00B1, /* C->S, drop a push token (logout / token change) */
    OC_MSG_DEVICE_TOKEN_ACK        = 0x00B2, /* S->C, register/unregister acknowledged */
    OC_MSG_CALL_HISTORY     = 0x00B4, /* C->S, a page of this user's calls, newest first (CALLS.md §1) */
    OC_MSG_CALL_HISTORY_PAGE = 0x00B5, /* S->C, the page */
    OC_MSG_CALL_DETAIL      = 0x00B6, /* C->S, one call's page, for its invitees */
    OC_MSG_CALL_PAGE        = 0x00B7, /* S->C, the call's page: people, times, timeline, recordings, transcript */
    OC_MSG_CALL_DELETE      = 0x00B8, /* C->S, delete a call's transcript (an admin) or a recording (its starter, an admin) */
    OC_MSG_CALL_DELETED     = 0x00B9, /* S->C, it is gone */
    OC_MSG_CALL_RECORD      = 0x00BA, /* C->S, start or stop recording the call (CALLS.md §8) */
    /* S->C, to the SENDER ONLY: names in the message that are people here but
     * are not in this channel, so the mention notified nobody (REQ-287). Not an
     * ERROR frame: nothing failed, the message was accepted and stored — it is a
     * notice about a consequence the sender cannot otherwise see, because the
     * highlight is syntactic and renders the same either way. */
    OC_MSG_MENTION_UNRESOLVED      = 0x00B3,
    /* Drafts (REQ-223, ARCH-101). DRAFT is deliberately BOTH the streamed list
     * entry and the device-sync push, exactly as CLIENT_SETTINGS doubles as
     * snapshot and push: one frame the client folds the same way whatever
     * prompted it, rather than two that can disagree. */
    OC_MSG_SET_DRAFT        = 0x00C0, /* C->S, upsert a draft (empty body = delete) */
    OC_MSG_LIST_DRAFTS      = 0x00C1, /* C->S, all of my drafts */
    OC_MSG_DRAFT            = 0x00C2, /* S->C, one draft: a list entry AND the sync push */
    OC_MSG_DRAFTS           = 0x00C3, /* S->C, terminator */
    /* Scheduled messages (REQ-224, ARCH-102). SCHEDULED is the list entry AND
     * the push, as DRAFT is — same reasoning, one frame the client folds one
     * way. `state` carries the outcome, including a failure the author must be
     * told about rather than a row that quietly disappears. */
    OC_MSG_SCHEDULE_MESSAGE = 0x00C4, /* C->S, hold this until send_at_ms */
    OC_MSG_LIST_SCHEDULED   = 0x00C5, /* C->S, everything I have waiting */
    OC_MSG_CANCEL_SCHEDULED = 0x00C6, /* C->S, drop one before it fires */
    OC_MSG_UPDATE_SCHEDULED = 0x00C7, /* C->S, change its time or its text */
    OC_MSG_SCHEDULED        = 0x00C8, /* S->C, one row: list entry AND push */
    OC_MSG_SCHEDULED_LIST   = 0x00C9, /* S->C, terminator */
    /* Pausing notifications (REQ-278). Slack's `dnd.setSnooze` — the MANUAL,
     * one-shot half — deliberately named apart from the recurring schedule at
     * 0x0091: two mechanisms, two ways to cancel, and cancelling one has never
     * cancelled the other. A separate frame rather than a field on NOTIFY_PREFS
     * because that frame ends in a repeated list, so anything added to its fixed
     * part shifts every entry. */
    OC_MSG_SET_SNOOZE       = 0x00CA, /* C->S, pause for N minutes from now (0 = end it) */
    OC_MSG_SNOOZE           = 0x00CB, /* S->C, to that user's own connections: when it ends */
    /* The recurring SCHEDULE (REQ-136), the pause's opposite number: planned
     * rather than manual, and stating when notifications are ALLOWED. */
    OC_MSG_SET_SCHEDULE     = 0x00CC, /* C->S, mode + base window + per-weekday rows */
    OC_MSG_SCHEDULE         = 0x00CD, /* S->C, self only: the same, as stored */
    /* Keywords and priority people (REQ-135) — the recipient's own lists. */
    OC_MSG_SET_KEYWORDS     = 0x00CE, /* C->S, replace my keyword list wholesale */
    OC_MSG_SET_PRIORITY     = 0x00CF, /* C->S, replace my priority-people list */
    OC_MSG_ALERT_PREFS      = 0x00D0, /* S->C, self only: both lists, as stored */
    /* Threads I am in, across channels (REQ-062, ARCH-104). Every existing thread
     * op is scoped to ONE parent; this is the aggregate Slack's Threads view
     * needs, and the only one that can answer "what have I missed" without
     * visiting every channel. */
    OC_MSG_LIST_THREADS     = 0x00D1, /* C->S, {filter} 0 all / 1 unread only */
    OC_MSG_THREAD_SUMMARY   = 0x00D2, /* S->C, one thread (streamed) */
    OC_MSG_THREADS          = 0x00D3, /* S->C, terminator */
    OC_MSG_SET_THREAD_FOLLOW= 0x00D4, /* C->S, follow/unfollow one thread */
    OC_MSG_MARK_THREAD_READ = 0x00D5, /* C->S, its replies are read up to here */
    /* The client's current UTC offset, sent on every connect (ARCH-103). A
     * per-weekday quiet-hours schedule is evaluated on the user's local calendar
     * day, and only the client knows the zone — but the offset it implies moves
     * with travel and with daylight saving, so it cannot be captured once when
     * the schedule is edited and then trusted. Its own frame rather than a field
     * on SET_SCHEDULE because refreshing the offset must not require, or rewrite,
     * a schedule. */
    OC_MSG_SET_TZ_OFFSET    = 0x00D6, /* C->S, minutes east of UTC, right now */
    /* A link unfurl (REQ-222, ARCH-105): the fetched title + description of a
     * URL in a message. Arrives asynchronously after the BROADCAST — when the
     * fetch completes, or never — and is REPLAYED on backfill, because state
     * that only travels on a live fan-out disappears on reload (the defect
     * class the reaction and pin replays exist to prevent). Adding a frame
     * needs no protocol-version bump: a peer that does not know it never
     * sends or expects it. */
    OC_MSG_UNFURL           = 0x00D7, /* S->C, a URL's fetched preview */
    OC_MSG_FORWARD          = 0x00D9, /* S->C, a forwarded message's source (REQ-057) */
    /* An action (REQ-058, ARCH-115): the daemon's record that a message
     * describes what its author is doing. Follows the BROADCAST, THREAD_REPLY,
     * MSG_EDITED or MSG_RESTORED it belongs to, and is replayed on backfill,
     * history and LIST_THREAD, as FORWARD is. text_len 0 says the message is
     * not (or no longer) an action. */
    OC_MSG_ACTION           = 0x00FC, /* S->C, a message's action */
    /* A video message's media facts (REQ-162, ARCH-110): after both uploads and
     * before the SEND that links the video, the client names the poster and
     * reports the duration and size. The daemon checks what it can — owner,
     * type, byte cap, bounds — and stores the rest as display facts. */
    OC_MSG_ATTACH_MEDIA_SET = 0x00DA, /* C->S, mark an upload as a video message */
    OC_MSG_ATTACH_MEDIA_OK  = 0x00DB, /* S->C, accepted */
    /* Read-aloud (REQ-291-295, ARCH-111, docs/details/READ-ALOUD.md §6). TTS_INFO after
     * authentication says whether this daemon speaks messages and in which
     * voices; a client that never receives it shows nothing of the feature.
     * AUDIO_* then fetch one message's speech, on the shape of the attachment
     * download (ARCH-69) — the same gate, backpressure and chunking, over a
     * rendering the daemon made and cached rather than a file someone uploaded. */
    OC_MSG_TTS_INFO         = 0x00DC, /* S->C, read-aloud availability and voices */
    OC_MSG_AUDIO_GET        = 0x00DD, /* C->S, the speech of one message */
    OC_MSG_AUDIO_INFO       = 0x00DE, /* S->C, its duration and size */
    OC_MSG_AUDIO_CHUNK      = 0x00DF, /* S->C, a slice of the rendering */
    OC_MSG_AUDIO_END        = 0x00E0, /* S->C, the whole rendering is sent */
    OC_MSG_CAPABILITIES     = 0x00E1, /* S->C, the features this daemon offers, by name */
    OC_MSG_VOICE_PREVIEW_GET = 0x00E2, /* C->S, hear a voice say its sample sentence */
    /* Voice input (REQ-296-300, ARCH-112). The client sends a segment of speech it
     * has cut at a pause; in push to talk the daemon answers with the words, in
     * free talk it posts them as the speaker through the ordinary send path. */
    OC_MSG_STT_INFO         = 0x00E3, /* S->C, the recognizer, its language and segment cap */
    OC_MSG_STT_BEGIN        = 0x00E4, /* C->S, a segment: mode, target, token, length */
    OC_MSG_STT_CHUNK        = 0x00E5, /* C->S, a slice of its samples */
    OC_MSG_STT_END          = 0x00E6, /* C->S, the whole segment is sent */
    OC_MSG_STT_TEXT         = 0x00E7, /* S->C, what was said, and the message it became */
    /* User groups (REQ-307-309, ARCH-114): a named set of people with an
     * @handle. Owners and admins manage them; everyone sees them, since a
     * composer offers them and a profile lists them. A channel can take a group
     * as a member -- by reference, so the group's later changes follow. */
    OC_MSG_LIST_GROUPS          = 0x00E8, /* C->S, every group, as GROUP_INFO frames then GROUPS_END */
    OC_MSG_CREATE_GROUP         = 0x00E9, /* C->S, owner/admin */
    OC_MSG_UPDATE_GROUP         = 0x00EA, /* C->S, owner/admin: handle, name, description */
    OC_MSG_DELETE_GROUP         = 0x00EB, /* C->S, owner/admin */
    OC_MSG_GROUP_ADD_MEMBERS    = 0x00EC, /* C->S, owner/admin */
    OC_MSG_GROUP_REMOVE_MEMBERS = 0x00ED, /* C->S, owner/admin */
    OC_MSG_GROUP_INFO           = 0x00EE, /* S->C, one group whole: listed, and pushed to all on a change */
    OC_MSG_GROUP_DELETED        = 0x00EF, /* S->C, pushed to all */
    OC_MSG_GROUPS_END           = 0x00F0, /* S->C, terminator of a LIST_GROUPS answer */
    OC_MSG_CHANNEL_ADD_GROUP    = 0x00F1, /* C->S, any member of the channel */
    OC_MSG_CHANNEL_REMOVE_GROUP = 0x00F2, /* C->S, any member of the channel */
    OC_MSG_CHANNEL_GROUPS       = 0x00F3, /* S->C, the groups a channel has, beside its CHANNEL_INFO */
    OC_MSG_CHANNEL_VIA_GROUP    = 0x00F4, /* S->C, after a LIST_MEMBERS answer: who is in only through a group */
    /* S->C, to the SENDER ONLY, right after MENTION_UNRESOLVED when a message
     * reached fewer people than it named -- a group larger than the notice's
     * eight names: how many it could not reach in all (REQ-308). */
    OC_MSG_MENTION_UNRESOLVED_MORE = 0x00F5,
    /* The daemon's critical failures, for owners and admins only (REQ-263):
     * how many are unacknowledged and how many still hold, pushed at sign-in and
     * on every change; the entries, asked for; and an acknowledgement. */
    OC_MSG_ALERTS_SUMMARY       = 0x00F6, /* S->C, owner/admin */
    OC_MSG_ALERTS_LIST          = 0x00F7, /* C->S, owner/admin */
    OC_MSG_ALERTS               = 0x00F8, /* S->C, the answer: newest first */
    OC_MSG_ALERT_ACK            = 0x00F9, /* C->S, owner/admin: one entry, or 0 for every one */
    /* A delete taken back (REQ-052): the person who deleted a message asks, for
     * a short while after, and every member is told it is back -- the message
     * whole, in BROADCAST's layout, replacing its tombstone. */
    OC_MSG_RESTORE              = 0x00FA, /* C->S { channel_id, message_id } */
    OC_MSG_MSG_RESTORED         = 0x00FB, /* S->C, BROADCAST's layout */
    /* A summary of a channel or DM (REQ-310, ARCH-116, SUMMARIES.md): the
     * client names the span -- unread, the last seven days, a range, the daily
     * recap -- and the daemon answers once it is built, which on a small
     * machine may take minutes. Only when the "summarize" capability was sent. */
    OC_MSG_SUMMARIZE            = 0x00FD, /* C->S */
    OC_MSG_SUMMARY              = 0x00FE, /* S->C, the answer to one SUMMARIZE */
    OC_MSG_SUMMARY_QUEUED       = 0x0100, /* S->C, where one SUMMARIZE is in the queue */
    /* A summary is the asker's, not the connection's: they may stop watching
     * it (DETACH: "notify me", or the pane closed) and be told when it is
     * ready (READY, on every connection they have, and again at sign-in until
     * seen), or cancel it. A notice is opened (OPEN, answered by SUMMARY with
     * the summary as it was made) or dismissed. */
    OC_MSG_SUMMARY_DETACH       = 0x0101, /* C->S { req_id } */
    OC_MSG_SUMMARY_CANCEL       = 0x0102, /* C->S { req_id } */
    OC_MSG_SUMMARY_READY        = 0x0103, /* S->C, a notice */
    OC_MSG_SUMMARY_OPEN         = 0x0104, /* C->S { req_id, notice_id } */
    OC_MSG_SUMMARY_DISMISS      = 0x0105, /* C->S { notice_id } */
    /* The daemon's build id, so a client can say which build it is talking to
     * (a person reporting a problem reads both off one screen). After
     * WORKSPACE_INFO, signed in only: an address does not learn a build. */
    OC_MSG_SERVER_BUILD         = 0x0106, /* S->C { build } */
    /* Private DMs (PRIVATE-DM.md): a Noise handshake and then ratchet messages
     * between two devices, relayed as bytes the daemon cannot read. Sent only to
     * a daemon that offers OC_CAP_PDM. */
    OC_MSG_PDM_OPEN             = 0x0107, /* C->S { peer, handshake 1 } */
    OC_MSG_PDM_OPENED           = 0x0108, /* S->C { pdm, peer }, to the opener */
    OC_MSG_PDM_INVITE           = 0x0109, /* S->C { pdm, from, handshake 1 }, to the peer's devices */
    OC_MSG_PDM_HS               = 0x010A, /* C->S { pdm, handshake 2 or 3 } */
    OC_MSG_PDM_HS_FOR           = 0x010B, /* S->C { pdm, handshake 2 or 3 }, to the other device */
    OC_MSG_PDM_SEND             = 0x010C, /* C->S { pdm, header, ciphertext } */
    OC_MSG_PDM_MSG              = 0x010D, /* S->C { pdm, header, ciphertext }, to the other device */
    OC_MSG_PDM_END              = 0x010E, /* C->S and S->C { pdm, reason } */
    /* Polls (REQ-225, ARCH-119). A poll is a message whose body is its
     * question; POST_POLL makes both at once and is answered as SEND (or
     * SEND_REPLY, with a parent) is. POLL follows the message's ACTION live,
     * goes out again on every vote, and is replayed on backfill and history. */
    OC_MSG_POST_POLL            = 0x010F, /* C->S, a new poll in a channel, DM or thread */
    OC_MSG_VOTE                 = 0x0110, /* C->S, my whole selection, replacing what I had */
    OC_MSG_POLL                 = 0x0111, /* S->C, a poll's definition and tallies */
    OC_MSG_LIST_POLL_VOTERS     = 0x0112, /* C->S, who picked what */
    OC_MSG_POLL_VOTERS          = 0x0113, /* S->C, the answer; refused for an anonymous poll */
    OC_MSG_EDIT_POLL            = 0x0114, /* C->S, the author changes a poll: options and settings until the first vote */
    OC_MSG_DEACTIVATE_SELF      = 0x0115, /* C->S, no payload: deactivate my own account, as a removal does */
    OC_MSG_GET_PROFILE          = 0x0116, /* C->S, a member's whole profile, 0 for mine: answered with PROFILE_INFO */
    OC_MSG_SET_COLLAPSED        = 0x0117, /* C->S, fold a message away for me, or open it again */
    OC_MSG_COLLAPSED_UPDATED    = 0x0118, /* S->C, to my connections: a message folded or opened; and replayed */
    OC_MSG_WORKSPACE_SETTINGS   = 0x0119, /* S->C, read-only: the workspace settings clients act on, after WORKSPACE_INFO */
    OC_MSG_READ_RECEIPTS        = 0x011A, /* both: whether I share my read receipts; C->S sets or asks, S->C tells */
    /* Follow every thread in a conversation (REQ-282): the answer is the
     * setter's NOTIFY_PREFS, to each of their connections. */
    OC_MSG_SET_CHANNEL_THREAD_FOLLOW = 0x011B, /* C->S {channel_id, on} */
    /* Moving a message, or a whole thread, to another channel or into a
     * thread (REQ-053). Its id, history and replies go with it. */
    OC_MSG_MOVE_MESSAGE         = 0x011C, /* C->S {message_id, dest_channel_id, dest_parent_id, leave_marker} */
    OC_MSG_MESSAGE_MOVED        = 0x011D, /* S->C {message_id, from_channel, to_channel, to_parent, count} */
    OC_MSG_FIND_AT_TIME         = 0x011E, /* C->S, the message at a time in a conversation or thread */
    OC_MSG_FOUND_AT_TIME        = 0x011F, /* S->C, its answer: the first at or after it, else the last before */
    OC_MSG_USAGE_REQ            = 0x0120, /* C->S, owner/admin: the workspace's usage over the last days */
    OC_MSG_USAGE                = 0x0121, /* S->C, active members by day and week, messages by day, busiest channels */
    OC_MSG_SET_USER_MUTE        = 0x0130, /* C->S, mute or unmute one person, for me alone */
    OC_MSG_MUTED_USERS          = 0x0131, /* S->C, to my connections: everyone I have muted, at sign-in and on change */
    OC_MSG_SET_BLOCK            = 0x0132, /* C->S, block or unblock one person, for me alone */
    OC_MSG_BLOCKS               = 0x0133, /* S->C, to my connections: whom I block, and who may start a DM with me */
    OC_MSG_LIST_BLOCKS          = 0x0134, /* C->S, owner/admin: every block in the workspace */
    OC_MSG_BLOCK_LIST           = 0x0135, /* S->C, the answer: blocker, blocked and since, per block */
    OC_MSG_SET_DM_PRIVACY       = 0x0136, /* C->S, who may start a new direct conversation with me */
    OC_MSG_SET_PROFILE_FIELD    = 0x0137, /* C->S, owner/admin: add, rename or delete one of the workspace's profile fields */
    OC_MSG_PROFILE_FIELDS       = 0x0138, /* S->C, the workspace's profile fields: at sign-in, and to everyone on a change */
    OC_MSG_SET_PROFILE_FIELD_VALUE = 0x0139, /* C->S, my value for one profile field; empty clears it */
    OC_MSG_SET_OUT_OF_OFFICE    = 0x013A, /* C->S, my out-of-office span and message; an end of 0 or past clears it */
    OC_MSG_CHANNEL_ADD_MANAGER    = 0x013B, /* C->S, a manager, admin or owner names a member of the channel its manager */
    OC_MSG_CHANNEL_REMOVE_MANAGER = 0x013C, /* C->S, and takes the role from any manager, the creator included */
    OC_MSG_RENAME_EMOJI         = 0x013D, /* C->S, a custom emoji's new name; the old one stays as an alias */
    /* The export of a video message (ARCH-135): an H.264 + MP3 copy, made by the
     * daemon when its operator turned it on, and downloaded as an attachment is. */
    OC_MSG_EXPORT_GET           = 0x013E, /* C->S, the playable copy of a video message */
    OC_MSG_EXPORT_INFO          = 0x013F, /* S->C, its duration and size */
    OC_MSG_EXPORT_CHUNK         = 0x0140, /* S->C, a slice of the copy */
    OC_MSG_EXPORT_END           = 0x0141, /* S->C, the whole copy is sent */
    /* Image previews (ARCH-137): a smaller copy of an image attachment, made by
     * the daemon at upload, at one of two rungs. Downloaded as an attachment is,
     * on frames of their own so a preview and the original are never mistaken
     * for each other. New frames, so no version bump. */
    OC_MSG_PREVIEW_BEGIN        = 0x0142, /* C->S, a rung of an attachment's preview */
    OC_MSG_PREVIEW_INFO         = 0x0143, /* S->C, its size, dimensions and type */
    OC_MSG_PREVIEW_CHUNK        = 0x0144, /* S->C, a slice of the preview */
    OC_MSG_PREVIEW_END          = 0x0145, /* S->C, the whole preview is sent */
    /* Agents and their tokens (docs/details/MCP.md §3.1, §10):
     * an owner's or admin's. A token is answered once, to the connection that
     * minted it, and never listed. New frames, so no version bump. */
    OC_MSG_CREATE_AGENT         = 0x0146, /* C->S, an agent, and its first token */
    OC_MSG_AGENT_TOKEN          = 0x0147, /* S->C, a token minted: shown once */
    OC_MSG_REMOVE_AGENT         = 0x0148, /* C->S, an agent, its tokens and its memberships */
    OC_MSG_MINT_AGENT_TOKEN     = 0x0149, /* C->S, another token for an agent */
    OC_MSG_LIST_AGENT_TOKENS    = 0x014A, /* C->S, an agent's tokens */
    OC_MSG_AGENT_TOKEN_LIST     = 0x014B, /* S->C, the list: never a token */
    OC_MSG_REVOKE_AGENT_TOKEN   = 0x014C, /* C->S, revoke one token */
    /* A person's own AI clients (docs/details/AUTH.md §8.13): the code an
     * authorize page shows, looked up and approved or declined in the app, and
     * the connections it made, listed and revoked -- one's own, or everyone's
     * for an owner or admin. Never a token. */
    OC_MSG_CONNECTION_CODE      = 0x014D, /* C->S, the code a person typed: what is asking */
    OC_MSG_CONNECTION_REQUEST   = 0x014E, /* S->C, the client and where it returns */
    OC_MSG_CONNECTION_DECIDE    = 0x014F, /* C->S, approve (with a lifetime) or decline */
    OC_MSG_CONNECTION_DECIDED   = 0x0150, /* S->C, done */
    OC_MSG_LIST_CONNECTIONS     = 0x0151, /* C->S, one's own, or everyone's */
    OC_MSG_CONNECTION_LIST      = 0x0152, /* S->C, the list */
    OC_MSG_REVOKE_CONNECTION    = 0x0153, /* C->S, revoke one; answered with the list */
    /* Outgoing webhooks (docs/details/WEBHOOKS.md): an owner's or admin's. The
     * signing secret is answered once, to the connection that created the
     * webhook, and never listed. New frames, so no version bump. */
    OC_MSG_CREATE_OUTGOING_WEBHOOK = 0x0154, /* C->S, a webhook: URL, events, channels */
    OC_MSG_OUTGOING_WEBHOOK_SECRET = 0x0155, /* S->C, its signing secret, shown once */
    OC_MSG_LIST_OUTGOING_WEBHOOKS  = 0x0156, /* C->S, the workspace's webhooks */
    OC_MSG_OUTGOING_WEBHOOK_LIST   = 0x0157, /* S->C, the list: never a secret */
    OC_MSG_SET_OUTGOING_WEBHOOK    = 0x0158, /* C->S, enable or disable one */
    OC_MSG_DELETE_OUTGOING_WEBHOOK = 0x0159, /* C->S, delete one */
    /* A build's release notes, asked of the client's own daemon, which asks
     * central with its workspace credential (CLIENT.md, "What's new"). New
     * frames, so no version bump. */
    OC_MSG_RELEASE_NOTES_GET       = 0x015A, /* C->S, the notes of a build id */
    OC_MSG_RELEASE_NOTES           = 0x015B, /* S->C, central's answer: its status and body */
    /* A test harness's barrier (protocol 54): answered only with the daemon's
     * test hooks on, once every earlier frame of the connection is done. */
    OC_MSG_SYNC                    = 0x015C, /* C->S, a token */
    OC_MSG_SYNC_DONE               = 0x015D, /* S->C, the same token */
    /* To-do lists in messages: made by a "/todo" body, worked by
     * these, and told as TODO, a list's whole state in one or more frames. */
    OC_MSG_TODO_ADD             = 0x0122, /* C->S, a task added to a list */
    OC_MSG_TODO_MARK            = 0x0123, /* C->S, a task marked done or not done */
    OC_MSG_TODO_RENAME          = 0x0124, /* C->S, the author renames a list */
    OC_MSG_TODO                 = 0x0125, /* S->C, a list's state, a range of its tasks per frame */
    OC_MSG_LIST_USERS       = 0x0040, /* C->S, tenant user enumeration */
    OC_MSG_USER_LIST        = 0x0041, /* S->C */
    OC_MSG_SET_ROLE         = 0x0042, /* C->S (ARCH-60, REQ-030) */
    OC_MSG_INVITE_USER      = 0x0043, /* C->S (REQ-033, tenant-level; owner/admin) */
    OC_MSG_REMOVE_USER      = 0x0044, /* C->S (REQ-033, tenant-level; owner/admin) */
    OC_MSG_USER_UPDATED     = 0x0045, /* S->C, ack/push for SET_ROLE + REMOVE_USER */
    OC_MSG_INVITE_CREATED   = 0x0046, /* S->C, the minted invite token */
    /* 0x0047 was REDEEM_INVITE and 0x0049 CHANGE_PASSWORD: a password in a
     * frame. Retired, never reused; accounts are made and passwords changed on
     * the daemon's pages (AUTH.md §8.10). */
    OC_MSG_SET_DISPLAY_NAME = 0x0048, /* C->S, change your own display name (REQ-020) */
    OC_MSG_PROFILE_UPDATED  = 0x004A, /* S->C, a user's display name changed (also the self ack) */
    /* Invite management (REQ-026). The `invites` table has always carried
     * role, expires_at_ms and consumed_at_ms — nothing could READ them, so a minted
     * invite was write-only: no way to see what was outstanding or to revoke one.
     * No migration; two ops and a list frame. */
    OC_MSG_LIST_INVITES     = 0x004B, /* C->S, outstanding invites (owner/admin) */
    OC_MSG_INVITE_LIST      = 0x004C, /* S->C, the list (token HASHES only, never tokens) */
    OC_MSG_REVOKE_INVITE    = 0x004D, /* C->S, revoke one by id */
    OC_MSG_SET_EMAIL        = 0x004F, /* C->S, a local account's own address (unverified) */
    OC_MSG_INVITE_REVOKED   = 0x004E, /* S->C, ack */
    OC_MSG_SEARCH           = 0x0060, /* C->S (REQ-080) */
    OC_MSG_SEARCH_RESULTS   = 0x0061, /* S->C */
    OC_MSG_BACKFILL_REQUEST = 0x0030, /* C->S */
    OC_MSG_BACKFILL_DONE    = 0x0031, /* S->C */
    OC_MSG_ERROR            = 0x00FF  /* S->C */
} oc_msg_type;

/* --- Reason codes (PROTOCOL.md §8.2) ------------------------------------ */

typedef enum {
    OC_ERR_VERSION_TOO_OLD     = 1001,
    OC_ERR_VERSION_TOO_NEW     = 1002,
    OC_ERR_MALFORMED_FRAME     = 1003,
    OC_ERR_FRAME_TOO_LARGE     = 1004,
    OC_ERR_UNEXPECTED_MSG_TYPE = 1005,
    /* A post-handshake frame stamped with a version other than the one this
     * session negotiated. Distinct from VERSION_TOO_OLD/TOO_NEW, which answer a
     * HELLO and precede a session: this one says the peer already agreed and
     * then sent something else, so the disagreement is about a frame rather
     * than about the connection. Fatal — the negotiated layout is the only
     * basis on which the payload could be read at all. */
    OC_ERR_VERSION_MISMATCH    = 1006,
    OC_ERR_AUTH_REQUIRED       = 2001,
    OC_ERR_AUTH_INVALID_TOKEN  = 2002,
    OC_ERR_AUTH_RATE_LIMITED   = 2003,
    OC_ERR_USER_LIMIT          = 2004, /* workspace at its registered-user cap (OPENCHIME_MANAGED_MAX_USERS) */
    OC_ERR_AUTH_SOURCE_UNAVAILABLE = 2006, /* AUTH_BEGIN named a source this deployment does not offer, or cannot reach */
    OC_ERR_AUTH_NOT_ALLOWED    = 2005, /* a valid identity that no join rule or invite admits (AUTH.md §8.4) */
    /* A device code's wait (AUTH.md §8.11), all non-fatal: not approved yet;
     * polled sooner than asked; gone (never was, expired, or already spent);
     * refused on the page. */
    OC_ERR_AUTH_PENDING        = 2007,
    OC_ERR_AUTH_SLOW_DOWN      = 2008,
    OC_ERR_AUTH_EXPIRED        = 2009,
    OC_ERR_AUTH_DENIED         = 2010,
    /* An emailed code for a person who signs in here with a provider: they use
     * that provider (AUTH.md §8.4). */
    OC_ERR_AUTH_USE_PROVIDER   = 2011,
    /* A local account with no second step, where the workspace requires one: it
     * sets one up on the daemon's page first (AUTH.md §8.6). */
    OC_ERR_AUTH_SETUP_REQUIRED = 2012,
    OC_ERR_BODY_TOO_LARGE      = 3001,
    OC_ERR_NOT_A_MEMBER        = 3002,
    OC_ERR_UNKNOWN_CHANNEL     = 3003,
    OC_ERR_SEND_RATE_LIMITED   = 3004,
    OC_ERR_FORBIDDEN           = 3005, /* actor may not perform the action (role, or not the author) */
    OC_ERR_LAST_OWNER          = 3006, /* would remove/demote the last owner (REQ-030) */
    OC_ERR_UNKNOWN_MESSAGE     = 3007, /* no such message in the channel (edit/delete) */
    OC_ERR_INVALID_CHANNEL     = 3008, /* bad channel name on CREATE_CHANNEL (empty/too long) */
    OC_ERR_INVALID_REACTION    = 3009, /* empty/oversized emoji on REACT */
    OC_ERR_ATTACHMENT_TOO_LARGE = 3010, /* upload exceeds MAX_ATTACHMENT_SIZE (REQ-140) */
    OC_ERR_UNKNOWN_ATTACHMENT  = 3011, /* no such attachment, or not finalized (REQ-141) */
    OC_ERR_STORAGE_FULL        = 3012, /* upload refused: below the DB reserve (REQ-216) */
    OC_ERR_ATTACHMENT_GONE     = 3013, /* reclaimed by age or storage pressure (REQ-215/217), or not in the object store */
    OC_ERR_INVALID_DEVICE_TOKEN = 3014, /* empty token or unknown platform on REGISTER_DEVICE_TOKEN */
    OC_ERR_TRANSFER_PROTOCOL   = 3015, /* out-of-order/oversized chunk or bad transfer state */
    OC_ERR_UNKNOWN_WEBHOOK     = 3016, /* no such (or disabled) incoming webhook token (REQ-170) */
    OC_ERR_CHANNEL_EXISTS      = 3017, /* a channel of that name already exists (names are unique, case-insensitively) */
    OC_ERR_TOO_MANY_PINS       = 3018, /* channel already holds OC_MAX_PINS pins (REQ-230) */
    OC_ERR_CHANNEL_ARCHIVED    = 3019, /* channel is archived: read-only (REQ-035) */
    OC_ERR_INVALID_MESSAGE     = 3020, /* nothing to send: an empty body (REQ-224) */
    OC_ERR_MEDIA_INVALID       = 3021, /* ATTACH_MEDIA_SET refused: kind, bounds, type or poster (REQ-164) */
    OC_ERR_MEDIA_TOO_LARGE     = 3022, /* the video exceeds WORKSPACE_INFO's max_video_size (REQ-164) */
    OC_ERR_NOT_RENDERABLE      = 3023, /* the message has nothing to say aloud (REQ-294) */
    OC_ERR_TTS_UNAVAILABLE     = 3024, /* read-aloud is off, busy or the render failed (REQ-295) */
    OC_ERR_CALL_UNAVAILABLE    = 3025, /* the audio relay is down and could not be restarted (REQ-150) */
    OC_ERR_SEGMENT_TOO_LONG    = 3026, /* a voice-input segment exceeds the cap (REQ-298) */
    OC_ERR_STT_UNAVAILABLE     = 3027, /* voice input is off, busy or recognition failed (REQ-300) */
    OC_ERR_CALL_FULL           = 3028, /* the call is at the call cap (REQ-305) */
    OC_ERR_NOT_CALL_STARTER    = 3029, /* only the call's starter may end it for everyone (REQ-301) */
    OC_ERR_NOT_IN_CALL         = 3030, /* no such call, or the sender is not in it */
    OC_ERR_INVITE_UNREDEEMABLE = 3031, /* an invite bound to an address, where no sign-in source here could spend it */
    OC_ERR_GROUP_HANDLE_TAKEN  = 3032, /* a group, a person or a broadcast already answers to that @name (REQ-307) */
    OC_ERR_UNKNOWN_GROUP       = 3033, /* no such group */
    OC_ERR_MEMBER_VIA_GROUP    = 3034, /* in the channel through a group: leaving or removing them alone cannot (REQ-309) */
    OC_ERR_INVALID_GROUP       = 3035, /* a handle, name or description out of bounds, or a group or channel at its cap */
    OC_ERR_SIGNUP_LIMITED      = 3036, /* too many accounts made from one address in the hour (the sign-up page) */
    OC_ERR_DEMO_LIMIT          = 3037, /* a public demo's daily limit (AUTH.md §8.12); the message says which */
    OC_ERR_INVALID_POLL        = 3038, /* a poll's options or a vote out of bounds (REQ-225) */
    OC_ERR_POLL_CLOSED         = 3039, /* the poll is past its deadline: no more votes (REQ-225) */
    OC_ERR_POLL_HAS_VOTES      = 3040, /* a poll's options or settings, once anyone has voted (REQ-225) */
    OC_ERR_TODO_NO_EDIT        = 3044, /* a message carrying a to-do list is not edited */
    OC_ERR_TODO_INVALID        = 3045, /* a list's title or a task blank, too long, or no such task */
    OC_ERR_TODO_DUPLICATE      = 3046, /* a task named as one already in the list */
    OC_ERR_TODO_FULL           = 3047, /* a list already holding OC_TODO_MAX_TASKS tasks */
    OC_ERR_EDIT_WINDOW_CLOSED  = 3041, /* an author's edit or delete of their own message, past the workspace's window (REQ-051/052) */
    OC_ERR_WORKSPACE_SENDER    = 3042, /* a message to the workspace's own sender, whose DMs nobody reads */
    OC_ERR_CANNOT_MOVE         = 3043, /* a move that cannot be made: into or out of an encrypted DM, a thread's
                                        * root into a thread, into a thread elsewhere, or to where it already is */
    OC_ERR_DM_REFUSED          = 3070, /* a new direct conversation this person does not take: never says why */
    OC_ERR_INVALID_PROFILE_FIELD = 3071, /* a profile field without a label, past the cap, or a value too long or not a link */
    OC_ERR_INVALID_OUT_OF_OFFICE = 3072, /* an out-of-office ending before it starts, or its message too long */
    OC_ERR_EMOJI_ALIAS_LIMIT   = 3073, /* a rename past the old names an emoji, or the workspace, may keep */
    OC_ERR_EXPORT_UNAVAILABLE  = 3074, /* no export here: not built in or turned off, or the person's or the daemon's queue is full (ARCH-135) */
    OC_ERR_CALL_SUBJECT        = 3075, /* a call started, or renamed, without a subject, or with one too long (CALLS.md §1) */
    OC_ERR_RECORDING_UNAVAILABLE = 3076, /* no recording here: not built in, turned off, a demo, or the recordings' space is used up (CALLS.md §8) */
    OC_ERR_PREVIEW_MISSING     = 3077, /* the attachment has no preview at that rung: never made, or reclaimed; download the original (ARCH-137) */
    OC_ERR_PREVIEW_RUNG        = 3078, /* PREVIEW_BEGIN named a rung that does not exist (ARCH-137) */
    OC_ERR_UNKNOWN_SCOPE       = 3079, /* a token minted with a scope outside the catalog (docs/plans/APPS.md §4) */
    OC_ERR_TOO_MANY_TOKENS     = 3080, /* the agent already holds the most tokens it may (docs/details/MCP.md §3.1) */
    OC_ERR_UNKNOWN_CODE        = 3081, /* no AI client is waiting on that approval code: unknown, expired or already used (AUTH.md §8.13) */
    OC_ERR_UNKNOWN_CONNECTION  = 3082, /* no such AI-client connection, or not the caller's to revoke (AUTH.md §8.13) */
    OC_ERR_BAD_LIFETIME        = 3083, /* a connection's lifetime other than never, 30, 90 or 365 days (AUTH.md §8.13) */
    OC_ERR_CONNECTIONS_OFF     = 3084, /* the workspace does not let people connect AI clients (OPENCHIME_MCP_CONNECTIONS) */
    OC_ERR_WEBHOOK_URL         = 3085, /* an outgoing webhook's URL is not https (docs/details/WEBHOOKS.md) */
    OC_ERR_WEBHOOK_EVENT       = 3086, /* an outgoing webhook named an event it may not select */
    OC_ERR_WEBHOOK_UNVERIFIED  = 3087, /* the endpoint did not answer the url_verification challenge */
    OC_ERR_RELEASE_NOTES_UNAVAILABLE = 3088, /* the box is not connected to the OpenChime services, or central did not answer */
    OC_ERR_INTERNAL            = 9001
} oc_reason_code;
/* What a reason code means, in words a person reads: the client shows this, not
 * the server's own text. NULL for a code this build does not know. */
const char *oc_error_text(uint16_t code);

/* --- Codec result codes ------------------------------------------------- */

typedef enum {
    OC_OK               =  0,
    OC_E_OVERFLOW       = -1, /* writer ran out of buffer space */
    OC_E_MALFORMED      = -2, /* reader underflow / bad length / short frame */
    OC_E_TOO_LARGE      = -3, /* frame exceeds OC_MAX_FRAME_SIZE */
    OC_E_BODY_TOO_LARGE = -4  /* body exceeds OC_MAX_BODY_SIZE */
} oc_result;

/* --- Buffers and primitive encodings (PROTOCOL.md §7) ------------------- */

/* A zero-copy view into a frame buffer, returned by string/bytes decoders. */
typedef struct {
    const uint8_t *ptr;
    size_t         len;
} oc_slice;

/* Write cursor over a caller-provided buffer. Once `overflow` is set, further
 * writes are no-ops and the frame is unusable -- and every encoder takes a frame
 * that failed back out, so `len` only ever ends on a whole frame: sending `len`
 * after a failure sends the frames before it and nothing of the one that failed. */
typedef struct {
    uint8_t *data;
    size_t   cap;
    size_t   len;
    int      overflow;
} oc_wbuf;

/* Read cursor over a caller-provided buffer. Once `underflow` is set, further
 * reads are no-ops and yield zeroed values. */
typedef struct {
    const uint8_t *data;
    size_t         len;
    size_t         pos;
    int            underflow;
} oc_rbuf;

void oc_wbuf_init(oc_wbuf *w, uint8_t *data, size_t cap);
void oc_rbuf_init(oc_rbuf *r, const uint8_t *data, size_t len);

/* Convenience: view a NUL-terminated C string as a slice (length = strlen). */
oc_slice oc_slice_str(const char *s);

/* Primitive writers. Each is a no-op once the buffer has overflowed. */
void oc_w_u8(oc_wbuf *w, uint8_t v);
void oc_w_u16(oc_wbuf *w, uint16_t v);
void oc_w_u32(oc_wbuf *w, uint32_t v);
void oc_w_u64(oc_wbuf *w, uint64_t v);
void oc_w_str(oc_wbuf *w, oc_slice s);   /* u16 length + bytes; >65535 overflows */
void oc_w_lstr(oc_wbuf *w, oc_slice s);  /* u32 length + bytes */
void oc_w_bytes(oc_wbuf *w, oc_slice s); /* u32 length + bytes */
void oc_w_idem(oc_wbuf *w, const uint8_t idem[OC_IDEM_SIZE]);

/* Primitive readers. Each is a no-op once the buffer has underflowed. */
uint8_t  oc_r_u8(oc_rbuf *r);
uint16_t oc_r_u16(oc_rbuf *r);
uint32_t oc_r_u32(oc_rbuf *r);
uint64_t oc_r_u64(oc_rbuf *r);
oc_slice oc_r_str(oc_rbuf *r);
oc_slice oc_r_lstr(oc_rbuf *r);
oc_slice oc_r_bytes(oc_rbuf *r);
void     oc_r_idem(oc_rbuf *r, uint8_t idem[OC_IDEM_SIZE]);

/* --- Frame header (PROTOCOL.md §2) -------------------------------------- */

typedef struct {
    uint32_t length;
    uint16_t version;
    uint16_t msg_type;
} oc_header;

/* Parse and validate a complete frame. `data`/`len` must span at least one
 * full frame (4 + length bytes). On OC_OK, `hdr` is filled and `payload` is a
 * reader positioned at the first payload byte, bounded to the payload length.
 * Returns OC_E_MALFORMED (short frame / length below minimum) or
 * OC_E_TOO_LARGE (length beyond OC_MAX_FRAME_SIZE). */
oc_result oc_parse_frame(const uint8_t *data, size_t len,
                         oc_header *hdr, oc_rbuf *payload);

/* --- Version negotiation (PROTOCOL.md §3.2) ----------------------------- */

/* Given the client's advertised [min,max] and the server's supported [min,max],
 * compute the chosen version (OC_OK, *chosen set) or the REJECT reason
 * (OC_E_MALFORMED, *reject_code set to OC_ERR_VERSION_TOO_OLD/TOO_NEW). */
oc_result oc_negotiate_version(uint16_t client_min, uint16_t client_max,
                               uint16_t server_min, uint16_t server_max,
                               uint16_t *chosen, uint16_t *reject_code);

/* --- Auth methods and roles (PROTOCOL.md §4, AUTH.md) ------------------- */

/* AUTH `method` discriminator; also the bitset in AUTH_CHALLENGE.methods. */
#define OC_AUTH_LOCAL   0x01u   /* username + password (ARCH-59) */
#define OC_AUTH_OIDC    0x02u   /* central-issued ES256 JWT (ARCH-56/57) */
#define OC_AUTH_SESSION 0x04u   /* a prior session token (reconnect, ARCH-58) */

/* AUTH_OK.role (ARCH-60). */
#define OC_ROLE_MEMBER  0u
#define OC_ROLE_ADMIN   1u
#define OC_ROLE_OWNER   2u

#define OC_SESSION_TOKEN_LEN 32u  /* random session token; only its hash is stored */

/* Presence status (REQ-120). offline is implicit (no connection); a client sets
 * online/away. */
#define OC_PRESENCE_OFFLINE 0u
#define OC_PRESENCE_ONLINE  1u
#define OC_PRESENCE_AWAY    2u

/* Audio calls (REQ-150-152, REQ-301-305): one call per conversation. The daemon
 * caps a call at OC_CALL_MAX, clamped to this; it also bounds a frame's
 * participant and invitee lists. */
#define OC_MAX_CALL_PARTICIPANTS 32u
#define OC_CALL_DEVICE_KEY_LEN   32u   /* an X25519 public key (ARCH-113) */
#define OC_CALL_SEALED_LEN       64u   /* HPKE enc(32) + a 16-byte key + its 16-byte tag */
#define OC_CALL_SUBJECT_MAX     200u   /* a call's subject, in bytes of UTF-8 (CALLS.md §1) */
#define OC_MAX_CALL_INVITES      OC_MAX_CALL_PARTICIPANTS

/* What a message is (SCHEMA.md messages.kind): said by someone, or a call event
 * the daemon wrote (REQ-304, ARCH-90). */
#define OC_MSG_KIND_MESSAGE 0u
#define OC_MSG_KIND_CALL    1u

/* Per-channel notification level (REQ-130). */
#define OC_NOTIFY_ALL      0u
#define OC_NOTIFY_MENTIONS 1u
#define OC_NOTIFY_NONE     2u
#define OC_MAX_NOTIFY_PREFS 1024u   /* cap on a NOTIFY_PREFS list */

/* Synced client settings (the daemon-side settings bucket). */
#define OC_MAX_CLIENT_SETTINGS 128u /* cap on a CLIENT_SETTINGS snapshot */
#define OC_MAX_INVITES     64u  /* cap on an INVITE_LIST */
#define OC_MAX_FILE_CHANNELS 128u /* cap on a FILE_CHANNELS list */
#define OC_MAX_SESSIONS      32u  /* cap on a SESSION_LIST (REQ-182) */
#define OC_CLIENT_TYPE_MAX     32u  /* client_type string cap (bytes) */
#define OC_SETTING_KEY_MAX     64u  /* setting key string cap (bytes) */
#define OC_SETTING_VALUE_MAX   512u /* setting value string cap (bytes) */
/* A draft is bounded by the COMPOSER, not by an invented number (ARCH-101): the
 * field holds ED_MAX = 4000 UTF-16 units, which is at most 12000 bytes of UTF-8
 * (surrogate pairs are cheaper still, 4 bytes per 2 units). 16 KB clears that
 * with room and stays far under REQ-054's 64 KB body cap. */
#define OC_DRAFT_BODY_MAX    16384u
/* Which question LIST_ACTIVITY is asking (REQ-139). The first is the original
 * feed — mentions, reactions, thread replies. The other three are "what have I
 * not read", which share one shape: messages past my read cursor in a
 * conversation I belong to, narrowed by the channel's kind or its notify level. */
#define OC_ACTF_INVOLVED   0u
#define OC_ACTF_UNREADS    1u
#define OC_ACTF_DMS        2u
#define OC_ACTF_CHANNELS   3u
/* A row that is simply an unread message rather than something aimed at you. */
#define OC_ACT_UNREAD      3u
#define OC_MAX_DRAFTS          256u /* cap on a LIST_DRAFTS reply */
#define OC_MAX_SCHEDULED       256u /* cap on a LIST_SCHEDULED reply */

/* Channel kind (SCHEMA.md channels.kind) and the name cap for CREATE_CHANNEL. */
#define OC_CHANNEL_KIND    0u   /* a named channel */
#define OC_CHANNEL_KIND_DM 1u   /* a direct-message conversation (reserved) */
#define OC_MAX_CHANNEL_NAME 64u /* channel-name length cap (bytes) */
#define OC_MAX_DISPLAY_NAME 48u /* display-name length cap (bytes), self-service rename */

/* Account-creation invite token (AUTH.md §2); like a session token, only its
 * SHA-256 is stored. Presented on the sign-up page to set a password. */
#define OC_INVITE_TOKEN_LEN 32u

/* Emoji reaction op (REQ-070) and the emoji length cap (bytes; fits multi-
 * codepoint sequences like flags/ZWJ). */
#define OC_REACT_REMOVE 0u
#define OC_REACT_ADD    1u
#define OC_MAX_EMOJI    32u

/* Saved-item op (REQ-231) and activity kinds (REQ-139), ARCH-95. */
#define OC_SAVE_REMOVE 0u
#define OC_SAVE_ADD    1u
#define OC_ACT_MENTION  0u   /* someone named me */
#define OC_ACT_REACTION 1u   /* someone reacted to something I wrote */
#define OC_ACT_REPLY    2u   /* someone replied in a thread I started */
/* A summary I asked for, made while I was not watching (REQ-310): message_id
 * is the notice (SUMMARY_OPEN), text its scope (OC_SUM_*) in digits, action
 * its status. */
#define OC_ACT_SUMMARY  4u
/* A reminder I set on a saved message, come due (REQ-283): message_id is the
 * message, created_at the moment it fired. Mine alone. */
#define OC_ACT_REMINDER 5u
#define OC_MAX_SAVED    200u
#define OC_MAX_ACTIVITY 200u

/* Channel mutation ops (REQ-034/035/036, ARCH-93). One frame carries all four
 * because they all mutate one row and all fan out the same CHANNEL_INFO — the
 * op IS the difference. `value` is the new topic or name; unused for archive. */
#define OC_CHUP_TOPIC     0u   /* any member */
#define OC_CHUP_RENAME    1u   /* owner/admin */
#define OC_CHUP_ARCHIVE   2u   /* owner/admin */
#define OC_CHUP_UNARCHIVE 3u   /* owner/admin */
/* Visibility (REQ-031). TWO ops, not one toggle, for the same reason ARCHIVE and
 * UNARCHIVE are two: a toggle means "flip whatever it is now", so two admins acting
 * at once flip it twice and land where neither intended. A target state is
 * idempotent — the second one is a no-op.
 *
 * The directions are NOT symmetric, and that asymmetry is the whole design:
 * PRIVATE only narrows the audience (non-member readers lose access, members keep
 * it), while PUBLIC retroactively exposes the ENTIRE history of a private channel
 * to everyone in the workspace. The second is a disclosure you cannot take back by
 * flipping it again, so the client confirms it in those words and the daemon audits
 * it as its own action. */
#define OC_CHUP_PRIVATE   4u   /* owner/admin */
#define OC_CHUP_PUBLIC    5u   /* owner/admin — see the asymmetry above */
/* The long-form description (REQ-034). Set through this same frame, because it
 * is one more column of one row and the op is still the difference -- but it is
 * ANNOUNCED on CHANNEL_DESCRIPTION rather than CHANNEL_INFO, and never rides the
 * channel list (ARCH-93): see OC_MSG_GET_CHANNEL_DESCRIPTION. */
#define OC_CHUP_DESCRIPTION 6u /* any member, as for the topic */
#define OC_MAX_TOPIC      250u /* bytes; Slack's cap, and a topic is one header line */
/* Room for a purpose, a few norms and the links a channel keeps coming back to,
 * and small enough that one of them is never a question for the frame budget. */
#define OC_MAX_DESCRIPTION 1000u
#define OC_MAX_PREVIEW    120u /* bytes of last-message preview in CHANNEL_LIST */
/* The most entries one CHANNEL_LIST frame carries. A list is as many frames as
 * it takes -- the client upserts each entry, so several frames merge -- and every
 * one of them also fits OC_MAX_FRAME_SIZE, which on its own would allow more
 * short entries than this. The bound is the RECEIVER's: a client decodes a frame
 * into an array this size, and one entry past it was dropped with no error, so
 * the daemon sending more is how a sidebar silently lost channels. One constant,
 * read by both sides, is what stops the two drifting apart again. */
#define OC_CHANNEL_LIST_PAGE 256u

/* Pin op (REQ-230, ARCH-90) and the per-channel cap. A pin belongs to the
 * channel, not to the pinner: pinning an already-pinned message is a no-op
 * rather than a second pin. The cap bounds both the list frame and the work of
 * opening the pins view; Slack's is the same number. */
#define OC_PIN_REMOVE 0u
#define OC_PIN_ADD    1u
#define OC_MAX_PINS   100u

/* Response caps for the two channel-details listings (REQ-031, REQ-143). Both
 * are "show me this channel" views, not paged datasets: a bound keeps one frame
 * burst bounded, and a client that wants an older file has search. */
#define OC_MAX_MEMBER_LIST 500u
#define OC_MAX_FILE_LIST   200u

/* LOGOUT scope (PROTOCOL.md §4; REQ-182). */
#define OC_LOGOUT_THIS 0u   /* revoke just the presented session token */
#define OC_LOGOUT_ALL  1u   /* revoke every session of the authenticated user */

/* --- Frame payload structs ---------------------------------------------- */

/* Attachment linkage (REQ-140, ARCH-69). A message may reference up to
 * OC_MAX_ATTACH uploaded attachments. On the wire the list is an *optional
 * trailing field* on SEND/BROADCAST: it is written only when non-empty, and the
 * decoder reads it only if bytes remain after the base fields — so a message
 * with no attachments is byte-identical to the pre-attachment format and no
 * protocol-version bump is needed (client and daemon share this codec). SEND
 * carries just the ids to link; BROADCAST carries each linked attachment's
 * metadata so every reader can render/fetch it. */
#define OC_MAX_ATTACH 16u
/* One attachment's metadata as carried on a message (REQ-140). `reclaimed` is
 * set when the bytes have been removed by age or storage pressure (REQ-215/217)
 * while the row survives as a tombstone — so a client can render "no longer
 * available" in place, instead of offering a download that will fail. */
/* `media_kind` is OC_MEDIA_NONE for an ordinary file. For OC_MEDIA_VIDEO_MESSAGE
 * the four fields after it are on the wire too (REQ-165, ARCH-110); otherwise
 * they are absent and read as zero. */
/* For OC_MEDIA_SNIPPET, `title` and `language` follow instead (REQ-226). */
typedef struct {
    uint64_t id;
    oc_slice filename;
    oc_slice mime;
    uint64_t size;
    uint8_t  reclaimed;
    uint8_t  media_kind;
    uint32_t duration_ms;
    uint16_t width, height;
    uint64_t poster_id;
    oc_slice title, language;
} oc_attach_entry;

/* Media kinds and the bounds ATTACH_MEDIA_SET enforces (REQ-162/164). */
#define OC_MEDIA_NONE             0u
#define OC_MEDIA_VIDEO_MESSAGE    1u
/* A snippet (REQ-226): a text/plain upload with a title and an optional
 * language, shown highlighted. Its bytes ride the attachment path; the first
 * OC_SNIPPET_INDEX_MAX of them come with ATTACH_MEDIA_SET to be searchable. */
#define OC_MEDIA_SNIPPET          2u
#define OC_SNIPPET_MAX_SIZE       (1024u * 1024u)
#define OC_SNIPPET_TITLE_MAX      120u
#define OC_SNIPPET_LANG_MAX       16u
#define OC_SNIPPET_INDEX_MAX      65536u
/* Past either, a paste is offered as a snippet. */
#define OC_SNIPPET_PASTE_LINES    40u
#define OC_SNIPPET_PASTE_BYTES    4096u
#define OC_MEDIA_MAX_DURATION_MS  300000u      /* five minutes, the recording cap */
#define OC_MEDIA_MAX_WIDTH        1920u
#define OC_MEDIA_MAX_HEIGHT       1080u
#define OC_MEDIA_MAX_POSTER_SIZE  (1024u * 1024u)

/* For OC_MEDIA_SNIPPET the video fields are absent and `title`, `language` and
 * `text` (the body's first OC_SNIPPET_INDEX_MAX bytes, for search) follow. */
typedef struct { uint64_t attachment_id; uint8_t media_kind; uint32_t duration_ms;
                 uint16_t width, height; uint64_t poster_id;
                 oc_slice title, language, text; } oc_attach_media_set;
typedef struct { uint64_t attachment_id; } oc_attach_media_ok;

typedef struct { uint16_t min_version; uint16_t max_version; oc_slice client_info; } oc_hello;
typedef struct { uint16_t chosen_version; uint64_t server_time; } oc_welcome;
typedef struct { uint16_t code; oc_slice message; } oc_reject;
/* What a deployment signs people in with (AUTH.md §8.1). A client draws one
 * control per source; resuming a session is always accepted and is not listed. */
#define OC_SOURCE_LOCAL 1u   /* daemon-managed accounts: username + password */
#define OC_SOURCE_RELAY 2u   /* the central service's relay: a browser sign-in */
#define OC_SOURCE_OIDC  3u   /* the operator's own provider: a browser sign-in */
#define OC_MAX_SOURCES  8
#define OC_SOURCE_ID_LOCAL "local"
#define OC_SOURCE_ID_RELAY "relay"
typedef struct { oc_slice id; uint8_t kind; oc_slice label; } oc_auth_source;
typedef struct { uint8_t n_sources; oc_auth_source sources[OC_MAX_SOURCES]; } oc_auth_challenge;
/* `source` names an entry of the challenge ("" for a session resume). `proof` is
 * the verifier whose hash the client sent in AUTH_BEGIN (§8.2); empty otherwise. */
/* `state` is a direct connection's (AUTH.md §8.5): what the provider sent
 * back beside the code; empty for any other source. */
typedef struct { uint8_t method; oc_slice source; oc_slice credential; oc_slice proof; oc_slice state; } oc_auth;
typedef struct { oc_slice source; oc_slice redirect_uri; oc_slice challenge; } oc_auth_begin;
typedef struct { oc_slice authorize_url; } oc_auth_redirect;
/* A device code (AUTH.md §8.11): asked for with the client's PKCE challenge;
 * answered with the code the person types, the page path to type it on, and the
 * secret the client polls with; polled; answered with the token once approved. */
typedef struct { oc_slice source; oc_slice challenge; } oc_auth_device_begin;
typedef struct { oc_slice device_code; oc_slice user_code; oc_slice verification_path;
                 uint16_t interval_s; uint16_t expires_in_s; } oc_auth_device;
typedef struct { oc_slice device_code; } oc_auth_device_poll;
typedef struct { oc_slice token; } oc_auth_device_token;
#define OC_AUTH_STEP_TOTP 1u
typedef struct { uint8_t step; } oc_auth_continue;
typedef struct { uint64_t user_id; uint8_t role; uint64_t session_expiry; oc_slice session_token; } oc_auth_ok;
typedef struct { uint8_t scope; oc_slice session_token; } oc_logout;
/* Pushed after AUTH_OK: infra facts about this workspace, from the daemon's
 * static config. deployment_mode ∈ {0 self-hosted, 1 managed};
 * workspace_name may be empty (client falls back to the host subdomain). */
/* call_max is the most people in one call (OC_CALL_MAX, REQ-305), so a
 * client starting one in a large channel knows when the starter has to pick.
 * mode is OPENCHIME_MODE: 0 normal, 1 development, 2 demo -- a public demo,
 * which a client says it is in (AUTH.md §8.12). max_video_size is the most
 * bytes a video message may hold (OPENCHIME_MAX_VIDEO_SIZE, REQ-164): a
 * client's recorder stops short of it, and the daemon refuses more. */
#define OC_WS_MODE_NORMAL      0
#define OC_WS_MODE_DEVELOPMENT 1
#define OC_WS_MODE_DEMO        2
/* audience is the workspace's audience id with OpenChime's services (AUTH.md
 * §3.3), empty when it is not enrolled: what an email link names it by. */
typedef struct { uint8_t deployment_mode; uint32_t max_users; oc_slice workspace_name;
                 uint8_t call_max; uint8_t mode; uint64_t max_video_size; oc_slice audience; } oc_workspace_info;
/* Pushed after WORKSPACE_INFO, only where the deployment names the workspace's
 * canonical address (OPENCHIME_MANAGED_ADDRESS): a workspace moved to a new
 * address still answers at the old one for a while, and a client that connected
 * by it re-files its stored workspace under the new one (CLIENT.md). */
typedef struct { oc_slice address; } oc_workspace_address;
/* Pushed after WORKSPACE_INFO: the daemon's build id (shared/build_id.h), the
 * short commit it was built from or "dev". */
typedef struct { oc_slice build; } oc_server_build;
/* src_channel/src_message are the forward source (REQ-057), zero when the
 * message is not a forward. The client asserts nothing but the two ids: the
 * daemon resolves the author, the excerpt and the attachment count from the
 * row it already holds, so a client cannot claim someone said something they
 * did not. They sit in the fixed part, ahead of the optional attachment tail. */
typedef struct { uint64_t channel_id; uint8_t idem[OC_IDEM_SIZE]; oc_slice body;
                 uint64_t src_channel; uint64_t src_message;
                 uint16_t n_attach; uint64_t attach_ids[OC_MAX_ATTACH]; } oc_send;
typedef struct { uint8_t idem[OC_IDEM_SIZE]; uint64_t channel_id; uint64_t message_id; uint64_t server_time; } oc_send_ack;
/* `kind` is OC_MSG_KIND_*: an ordinary message, or a call event the daemon wrote
 * (a missed call, REQ-304) that a client draws as a line of history rather than
 * as something said. */
/* `broadcast_stored` is 1 when the daemon stored a broadcast mention row
 * (@here, @channel, @everyone) for the message when it was sent, so a
 * broadcast its body holds notifies (REQ-221); 0 otherwise, whatever the body.
 * Last in the struct, where it was added; on the wire it sits in the fixed
 * part, after `kind`. */
/* `parent_id` is the thread a reply also posted to the channel belongs to
 * (REQ-062), 0 for a message that is not a reply; on the wire it follows
 * `broadcast_stored`, in the fixed part. `call_id` is the call a call message
 * is about (kind OC_MSG_KIND_CALL, CALLS.md §1), 0 for any other message and
 * for a missed-call line from before calls were kept; it follows `parent_id`.
 * `via` names the AI client a person posted through (AUTH.md §8.13), empty for
 * any other message; it follows `call_id`, ahead of the body (version 51). */
typedef struct { uint64_t message_id; uint64_t channel_id; uint64_t author_id; uint64_t server_time;
                 uint8_t kind; oc_slice body;
                 uint16_t n_attach; oc_attach_entry attach[OC_MAX_ATTACH];
                 oc_slice author_name;   /* override name (webhooks); empty = use author_id */
                 uint8_t broadcast_stored;
                 uint64_t parent_id;
                 uint64_t call_id;
                 oc_slice via; } oc_broadcast;
typedef struct { uint64_t channel_id; uint64_t message_id; } oc_client_ack;
/* A member's read cursor in a channel advanced (REQ-090 seen-by). */
typedef struct { uint64_t channel_id; uint64_t user_id; uint64_t message_id; } oc_read_cursor;
typedef struct { uint64_t channel_id; uint64_t message_id; oc_slice body; } oc_edit;
typedef struct { uint64_t channel_id; uint64_t message_id; } oc_delete;
typedef struct { uint64_t message_id; uint64_t channel_id; uint64_t author_id; uint64_t edited_at; oc_slice body; } oc_msg_edited;
typedef struct { uint64_t message_id; uint64_t channel_id; uint64_t author_id; uint64_t deleted_by; uint64_t deleted_at; } oc_msg_deleted;
typedef struct { uint64_t channel_id; uint64_t message_id; oc_slice emoji; uint8_t op; } oc_react;
typedef struct { uint64_t message_id; uint64_t channel_id; uint64_t user_id; oc_slice emoji; uint8_t op; uint64_t count; } oc_reaction_updated;
typedef struct { uint64_t channel_id; uint64_t message_id; } oc_list_reactions;
typedef struct { oc_slice emoji; uint64_t user_id; } oc_reaction_entry;
typedef struct { uint64_t message_id; uint16_t count; const oc_reaction_entry *entries; } oc_reactions;
/* Pins (REQ-230). PIN carries the op; PIN_UPDATED is the fan-out every member
 * receives. LIST_PINS streams PINNED_MSG frames — each self-framed, so a full
 * body is fine — terminated by PINS, exactly as LIST_THREAD does, because a
 * pinned message is often scrolled out of a client's loaded history. */
typedef struct { uint64_t channel_id; uint64_t message_id; uint8_t op; } oc_pin;
/* MOVE_MESSAGE: `dest_parent_id` 0 moves it to the destination's top level, else
 * into that thread there; `leave_marker` 1 leaves a line where it was. A root
 * moves with its replies. */
typedef struct { uint64_t message_id, dest_channel_id, dest_parent_id; uint8_t leave_marker; } oc_move_message;
/* MESSAGE_MOVED: to the readers of both channels. `count` is how many messages
 * moved -- a root and its replies -- and `to_parent` 0 means its top level. */
typedef struct { uint64_t message_id, from_channel, to_channel, to_parent; uint32_t count; } oc_message_moved;
typedef struct { uint64_t message_id; uint64_t channel_id; uint64_t user_id; uint8_t op; uint64_t pinned_at; } oc_pin_updated;
typedef struct { uint64_t channel_id; } oc_list_pins;
typedef struct { uint64_t message_id; uint64_t channel_id; uint64_t author_id; uint64_t server_time;
                 uint64_t pinned_by; uint64_t pinned_at; oc_slice body;
                 /* The first attachment's filename, or empty. An attachment-only
                  * message has no body at all, so without this a pinned file
                  * rendered as a blank row in the pins list. */
                 oc_slice attach_name;
                 /* 1 when the message is an action (REQ-058): body is then its
                  * action text, the "/me" already gone. */
                 uint8_t action; } oc_pinned_msg;
typedef struct { uint64_t channel_id; uint32_t count; } oc_pins;
/* A link unfurl (REQ-222, ARCH-105): fan-out on fetch completion, and the
 * backfill replay entry. `title`/`descr` are what the daemon's fetcher
 * extracted; a client renders them under the message's link. */
typedef struct { uint64_t message_id; uint64_t channel_id;
                 oc_slice url; oc_slice title; oc_slice descr; } oc_unfurl;
/* The resolved reference a forward carries (REQ-057). src_author/excerpt/
 * n_attach are a SNAPSHOT taken when the forward was sent: editing the
 * original afterwards does not rewrite what was forwarded. The files stay with
 * the source message, so n_attach counts them and src_attach_name is the FIRST
 * one's name — enough for the card to say what it is naming rather than offer a
 * download the recipient may not be allowed to make (ARCH-77/78). */
typedef struct { uint64_t message_id; uint64_t channel_id;
                 uint64_t src_channel; uint64_t src_message; uint64_t src_author;
                 oc_slice src_excerpt; uint16_t n_attach;
                 oc_slice src_attach_name;
                 /* 1 when the source was an action (REQ-058): src_excerpt is
                  * then its action text, and a card reads "<author> <text>". */
                 uint8_t src_action; } oc_forward;
/* A message's action (REQ-058, ARCH-115). actor_name is a webhook's label, or
 * empty for the actor's current name; text_start/text_len are BYTES into the
 * message's body. text_len 0: not an action. */
typedef struct { uint64_t message_id; uint64_t channel_id; uint64_t actor_id;
                 oc_slice actor_name; uint32_t text_start; uint32_t text_len; } oc_action;
/* Polls (REQ-225, ARCH-119). The question is the message body; the options
 * are fixed when the poll is made. close_at_ms 0: the poll never closes. */
#define OC_POLL_MAX_OPTIONS 10
#define OC_POLL_OPTION_MAX  100      /* bytes of one option's label */
#define OC_POLL_MULTI     0x01u      /* a voter may pick any number of options */
#define OC_POLL_ANONYMOUS 0x02u      /* who picked what is never sent */
#define OC_POLL_HAS_MINE  0x04u      /* POLL only: `mine` is the recipient's own selection */
/* parent_id 0: a message in the channel; otherwise a reply in that thread. */
typedef struct { uint64_t channel_id; uint8_t idem[OC_IDEM_SIZE]; uint64_t parent_id;
                 oc_slice question; uint8_t flags; uint64_t close_at_ms;
                 uint8_t n_options; oc_slice options[OC_POLL_MAX_OPTIONS]; } oc_post_poll;
/* The voter's whole selection, option indexes; none withdraws the vote. */
typedef struct { uint64_t channel_id; uint64_t message_id;
                 uint8_t count; uint8_t picks[OC_POLL_MAX_OPTIONS]; } oc_vote;
/* `mine` is a bit per option, meaningful only with OC_POLL_HAS_MINE: a
 * tally pushed to the whole conversation carries no one's selection, and a
 * client keeps the one it had. `voters` counts people, not picks. */
typedef struct { oc_slice label; uint32_t count; } oc_poll_option;
typedef struct { uint64_t message_id; uint64_t channel_id; uint8_t flags;
                 uint64_t close_at_ms; uint32_t voters; uint16_t mine;
                 uint8_t n_options; oc_poll_option options[OC_POLL_MAX_OPTIONS]; } oc_poll_msg;
typedef struct { uint64_t channel_id; uint64_t message_id; } oc_list_poll_voters;
/* EDIT_POLL: the poll's options, settings and deadline as the author now wants
 * them, all of it every time (the question is the body, edited by EDIT).
 * close_at_ms 0: never closes; a time already past closes it. */
typedef struct { uint64_t channel_id; uint64_t message_id; uint8_t flags; uint64_t close_at_ms;
                 uint8_t n_options; oc_slice options[OC_POLL_MAX_OPTIONS]; } oc_edit_poll;
typedef struct { uint8_t option; uint64_t user_id; } oc_poll_voter;
/* To-do lists. The title and the tasks are a message's, kept by the daemon in
 * their own rows; the body that made them stays as written. A task is named
 * by its place in the list, which never changes: tasks are added at the end
 * and never removed or reordered. */
#define OC_TODO_TITLE_MAX  250u
#define OC_TODO_NAME_MAX   250u
#define OC_TODO_DESC_MAX   1000u
#define OC_TODO_MAX_TASKS  200u
#define OC_TODO_CHUNK      40u        /* the most tasks one TODO frame carries */
typedef struct { uint64_t channel_id; uint64_t message_id; oc_slice name; oc_slice description; } oc_todo_add;
/* `done` is the state wanted, not a toggle: two people marking at once agree. */
typedef struct { uint64_t channel_id; uint64_t message_id; uint16_t task; uint8_t done; } oc_todo_mark;
typedef struct { uint64_t channel_id; uint64_t message_id; oc_slice title; } oc_todo_rename;
typedef struct { oc_slice name; oc_slice description; uint8_t done; uint64_t done_by; uint64_t done_at_ms; } oc_todo_task;
/* TODO: tasks [first, first + n) of a list of `total`. A list is told in
 * frames from first 0 up; the one with first 0 replaces what a client held. */
typedef struct { uint64_t message_id; uint64_t channel_id; uint64_t author_id; oc_slice title;
                 uint16_t total; uint16_t first; uint8_t n; oc_todo_task tasks[OC_TODO_CHUNK]; } oc_todo_msg;
/* SUMMARIZE (REQ-310): which span of a channel or DM to summarize. scope
 * OC_SUM_UNREAD (from the reader's place to now), OC_SUM_TODAY (today so far),
 * OC_SUM_DAILY (since yesterday: yesterday and today so far), OC_SUM_WEEK (the
 * last seven days, today included), OC_SUM_RANGE ([start_ms, end_ms)). Days are
 * the reader's, by their time zone. req_id is echoed on the answer. */
enum { OC_SUM_UNREAD = 0, OC_SUM_WEEK = 1, OC_SUM_RANGE = 2, OC_SUM_DAILY = 3, OC_SUM_TODAY = 4 };
typedef struct { uint32_t req_id; uint64_t channel_id; uint8_t scope; uint64_t start_ms; uint64_t end_ms; } oc_summarize;
/* SUMMARY: status OC_SUM_OK with the span summarized and the summary as JSON
 * (SUMMARIES.md §3) in body; otherwise body is a sentence saying why. */
enum { OC_SUM_OK = 0, OC_SUM_UNAVAILABLE = 1, OC_SUM_FORBIDDEN = 2, OC_SUM_FAILED = 3, OC_SUM_CANCELLED = 4 };
typedef struct { uint32_t req_id; uint8_t status; uint64_t summary_id; uint64_t channel_id;
                 uint64_t start_ms; uint64_t end_ms; oc_slice version; oc_slice body; } oc_summary;
/* SUMMARY_QUEUED: a SUMMARIZE the daemon is making, and how many requests are
 * ahead of it (0: it is being made now). Sent when it is queued and whenever
 * the queue moves; its SUMMARY ends it. */
typedef struct { uint32_t req_id; uint16_t position; } oc_summary_queued;
/* SUMMARY_QUEUED's position while summaries are still coming up (the model
 * being fetched or loaded): it waits for them, not behind other requests. */
#define OC_SUM_POS_STARTING 0xFFFFu
/* SUMMARY_DETACH and SUMMARY_CANCEL: the asker's SUMMARIZE by its req_id. A
 * cancel is answered SUMMARY OC_SUM_CANCELLED. */
typedef struct { uint32_t req_id; } oc_summary_req;
/* SUMMARY_READY: a summary made while its asker was not watching -- made
 * (status OC_SUM_OK) or not (another status) -- over the span asked for. */
typedef struct { uint64_t notice_id; uint64_t channel_id; uint8_t scope; uint8_t status;
                 uint64_t start_ms; uint64_t end_ms; uint64_t made_at_ms; } oc_summary_ready;
/* SUMMARY_OPEN: the notice's summary, answered as SUMMARY with req_id;
 * SUMMARY_DISMISS: seen, without opening. */
typedef struct { uint32_t req_id; uint64_t notice_id; } oc_summary_open;
typedef struct { uint64_t notice_id; } oc_summary_dismiss;

/* A channel's members (REQ-031) and its shared files (REQ-143, ARCH-91). Both
 * follow the LIST_PINS shape — stream the entries, then a terminator — because
 * both carry variable-length text and both are lists a client holds nothing on
 * disk to reconstruct (ARCH-88). */
typedef struct { uint64_t channel_id; } oc_list_members;
typedef struct { uint64_t channel_id; uint64_t user_id; uint8_t role; uint64_t joined_at; } oc_member_entry;

/* REQ-287. One frame per SEND, listing every mention that resolved to a real
 * person who is not in this channel. `can_add` is the daemon's answer to "may
 * the sender fix this here" — a DM has nobody to add, an archived channel takes
 * no writes — so the client offers an action only when there is one, rather than
 * discovering that by failing. `is_private` travels because the remedy differs:
 * adding to a private channel discloses its history (cf. REQ-036a), and the
 * client has to say so before doing it. */
enum { OC_UNRESOLVED_MAX = 8 };
typedef struct {
    uint64_t user_id;
    char     name[OC_MAX_DISPLAY_NAME + 1];
} oc_unresolved_mention;
typedef struct {
    uint64_t channel_id;
    uint64_t message_id;
    uint8_t  can_add;      /* the sender may add people to this channel */
    uint8_t  is_private;   /* adding discloses history */
    uint16_t count;
    oc_unresolved_mention who[OC_UNRESOLVED_MAX];
} oc_mention_unresolved;
typedef struct { uint64_t channel_id; uint32_t count; } oc_members;

/* channel_id 0 means "every channel I can read" — the same query with a wider
 * WHERE, which is what makes a workspace-wide files view free. */
/* `before_ms`/`before_id` are the keyset cursor: the created-at and id of the
 * last entry the caller already has, so the next page is what sorts strictly
 * after it. 0/0 asks for the first page. Not an offset, so a file uploaded
 * mid-paging cannot make a row repeat or vanish. */
typedef struct { uint64_t channel_id; uint64_t before_ms; uint64_t before_id; } oc_list_files;
typedef struct {
    uint64_t attachment_id, channel_id, message_id, uploader_id;
    uint64_t size, created_at;
    uint8_t  reclaimed;          /* bytes gone (REQ-215/217); row kept, no download */
    oc_slice filename, mime;
    uint8_t  media_kind;         /* OC_MEDIA_*; a video message is listed as video (REQ-165) */
    uint32_t duration_ms;
} oc_file_entry;
/* `more` is 1 when the daemon stopped at the page limit and rows remain. */
typedef struct { uint64_t channel_id; uint32_t count; uint8_t more; } oc_files;

/* `also_channel` 1 posts the reply to the channel's main scroll too (REQ-062):
 * one message, in both places. In the fixed part, ahead of the attachment tail. */
typedef struct { uint64_t channel_id; uint8_t idem[OC_IDEM_SIZE]; uint64_t parent_id; uint8_t also_channel;
                 oc_slice body;
                 uint16_t n_attach; uint64_t attach_ids[OC_MAX_ATTACH]; } oc_send_reply;
/* `participant` is per-RECIPIENT, which no other field on a fan-out frame is:
 * it answers "are you in this thread" (REQ-061, ARCH-104) for the peer being
 * written to, so the daemon encodes the frame twice — once each way — and sends
 * whichever matches. It is the evaluator's thread_reply INPUT and not a verdict;
 * the recipient still decides with its own mute, level and schedule. */
/* `broadcast_stored` as on BROADCAST (REQ-221): written after `participant`.
 * `also_channel` 1: the reply is also in the channel's main scroll (REQ-062),
 * written after `broadcast_stored` -- one frame, so a client shows it once. */
typedef struct { uint64_t message_id; uint64_t channel_id; uint64_t parent_id; uint64_t author_id; uint64_t server_time; uint32_t reply_count; uint8_t participant; oc_slice body;
                 uint16_t n_attach; oc_attach_entry attach[OC_MAX_ATTACH];
                 uint8_t broadcast_stored;
                 uint8_t also_channel;
                 /* The AI client the reply was posted through (AUTH.md §8.13),
                  * empty for none: after `also_channel`, ahead of the body
                  * (version 51). */
                 oc_slice via; } oc_thread_reply;
typedef struct { uint64_t channel_id; uint64_t parent_id; } oc_list_thread;
/* THREAD is the terminator of a LIST_THREAD response: the daemon streams the
 * replies as THREAD_REPLY frames (each self-framed, so a 64KB body is fine),
 * then this frame closes the stream — mirroring BACKFILL_DONE (§6.2). */
typedef struct { uint64_t parent_id; uint32_t count; uint8_t truncated; } oc_thread;
/* THREAD_META: a parent's thread, in backfill and live after a reply is posted
 * or deleted. `repliers` are the most recent distinct authors of its replies
 * that are not deleted, newest first (REQ-060). */
#define OC_THREAD_REPLIERS_MAX 3
typedef struct {
    uint64_t message_id; uint32_t reply_count; uint64_t last_reply_at;
    uint8_t  n_repliers; uint64_t repliers[OC_THREAD_REPLIERS_MAX];
} oc_thread_meta;
typedef struct { oc_slice name; uint8_t is_public; } oc_create_channel;
typedef struct { uint64_t channel_id; uint8_t op; oc_slice value; } oc_update_channel;

/* Saved items (REQ-231) — private, so SAVED_UPDATED goes to the actor only.
 * `remind_at_ms` is the item's reminder (REQ-283), 0 for none: on SAVE_ITEM with
 * op ADD it is set (a reminder on an unsaved message saves it), and 0 clears
 * it; REMOVE takes the reminder with the item. */
typedef struct { uint64_t message_id; uint8_t op; uint64_t remind_at_ms; } oc_save_item;
typedef struct { uint64_t message_id; uint8_t op; uint64_t saved_at; uint64_t remind_at_ms; } oc_saved_updated;
typedef struct { uint64_t message_id; uint64_t channel_id; uint64_t author_id;
                 uint64_t server_time; uint64_t saved_at; oc_slice body;
                 oc_slice attach_name;
                 uint8_t action;   /* as oc_pinned_msg's (REQ-058) */
                 uint64_t remind_at_ms; } oc_saved_msg;
typedef struct { uint32_t count; } oc_saved;
/* Collapsed messages: one person's, on every device of theirs. SET_COLLAPSED
 * folds a message away (on 1) or opens it (on 0); COLLAPSED_UPDATED says so to
 * each of that person's connections, and backfill replays their folded ones. */
typedef struct { uint64_t message_id; uint8_t on; } oc_set_collapsed;

/* Activity (REQ-139). `actor_id` is who did the thing; `text` is the message
 * body for a mention or reply, and the emoji for a reaction. */
typedef struct { uint8_t kind; uint64_t message_id; uint64_t channel_id;
                 uint64_t actor_id; uint64_t at; oc_slice text;
                 /* 1 when the message is an action (REQ-058): text is its
                  * action text and actor_id its actor. */
                 uint8_t action; } oc_activity_entry;
typedef struct { uint32_t count; uint64_t seen_at; } oc_activity;
/* CHANNEL_INFO is the channel-state frame: the ack for create/join/leave/
 * invite/remove, and (ARCH-93) the fan-out when a topic/name/archive changes.
 * `peer_id` used to be an "optional trailing" field written only for DMs; that
 * trick does not survive a SECOND optional field, so as of REQ-034/035/036 the
 * layout is fixed and peer_id is always written (0 when not a DM). */
/* A group DM (REQ-056). The ids are the OTHER participants; the daemon adds the
 * caller. Capped because a group DM with fifty people in it is a channel, and
 * pretending otherwise gives you a conversation nobody can name or leave. */
#define OC_MAX_GROUP_DM 8u

/* `peers` carries a GROUP DM's participants (REQ-056), so a client can title the
 * conversation on first paint instead of fetching a roster per group. Empty for a
 * channel and for a 1:1 DM, whose single other participant is `peer_id`. */
/* A channel's managers (REQ-036b): members who may rename, archive and
 * unarchive it, beside owners and admins. At most this many. */
#define OC_MAX_CHANNEL_MANAGERS 64u
typedef struct { uint64_t channel_id; uint8_t kind; oc_slice name; uint8_t is_public; uint8_t joined; uint64_t created_at;
                 uint64_t peer_id; oc_slice topic; uint8_t archived;
                 uint16_t n_peers; uint64_t peers[OC_MAX_GROUP_DM + 1];
                 uint8_t e2e;   /* 1: an end-to-end encrypted DM (PRIVATE-DM.md) */
                 /* As of protocol 42: who made the channel (0 when unknown, and
                  * for a DM), and its managers (REQ-036b). */
                 uint64_t creator_id;
                 uint16_t n_managers; uint64_t managers[OC_MAX_CHANNEL_MANAGERS]; } oc_channel_info;
typedef struct { uint64_t channel_id; } oc_channel_ref;                       /* JOIN / LEAVE */
typedef struct { uint64_t channel_id; uint64_t user_id; } oc_channel_member_op; /* INVITE / REMOVE */
/* CHANNEL_LIST entry. `last_message_at`/`unread` were added 2026-07-27 so a
 * client that keeps no local cache (ARCH-88) can order and badge the sidebar on
 * first paint rather than only after backfill. This amends the v1 layout in
 * place rather than riding a trailing block, because the entries are packed
 * sequentially and r_done() rejects leftover bytes — and client and daemon ship
 * from this one file (ARCH-61), so they change together. */
typedef struct { uint64_t channel_id; oc_slice name; uint8_t is_public; uint8_t joined; uint8_t kind;
                 uint64_t last_message_at; uint32_t unread; uint64_t peer_id;
                 oc_slice topic; uint8_t archived; uint64_t created_at;
                 /* The newest top-level message, for a scannable list: a client
                  * that caches nothing (ARCH-88) has no other way to show one. */
                 oc_slice preview; uint64_t preview_author;
                 /* 1 when that message is an action (REQ-058): preview is then
                  * its action text, read "<preview_author> <preview>". */
                 uint8_t preview_action;
                 uint16_t n_peers; uint64_t peers[OC_MAX_GROUP_DM + 1];
                 uint8_t e2e; } oc_channel_list_entry;   /* as CHANNEL_INFO's */
typedef struct { uint64_t user_id; } oc_open_dm;
/* Incoming-webhook management (REQ-170). CREATE_WEBHOOK asks for a token scoped
 * to a channel; WEBHOOK_INFO returns the id + the raw 32-byte token (shown once,
 * the client hex-encodes it into the POST URL). */
typedef struct { uint64_t channel_id; oc_slice label; } oc_create_webhook;
typedef struct { uint64_t webhook_id; uint64_t channel_id; oc_slice token; } oc_webhook_info;
typedef struct { uint64_t channel_id; } oc_list_webhooks;
typedef struct { uint64_t webhook_id; uint64_t channel_id; oc_slice label; uint8_t disabled; } oc_webhook_list_entry;
typedef struct { uint16_t count; const oc_webhook_list_entry *entries; } oc_webhook_list;  /* tokens never listed */
/* ROTATE replies with a WEBHOOK_INFO carrying the new token — the same
 * shown-once frame CREATE uses, because it is the same situation. */
typedef struct { uint64_t webhook_id; uint8_t disabled; } oc_set_webhook_state;
typedef struct { uint64_t webhook_id; } oc_rotate_webhook;
/* / `message_id` 0 in SET_READ_CURSOR means "everything unread". */
/* / `expires_at` 0 means "until I change it"; the DAEMON enforces the
 * expiry, because a client that is not running cannot clear its own status. */
typedef struct { oc_slice emoji; oc_slice text; uint64_t expires_at; } oc_set_status;
/* The whole profile in one frame, because it is edited on one screen (REQ-240)
 * and a field-at-a-time wire would make Cancel mean "some of it stuck". */
typedef struct { oc_slice full_name; oc_slice title; oc_slice pronouns;
                 oc_slice phone; oc_slice timezone;
                 /* The voice this person is read aloud in (REQ-292): one of the
                  * ids TTS_INFO listed, or empty to keep the default. */
                 oc_slice voice_id; } oc_set_profile;
/* An id, not bytes: the image goes up through the ordinary attachment
 * upload (REQ-140) and this points at the result, so dedup, size caps and the blob
 * store all keep working. 0 clears the avatar. */
typedef struct { uint64_t attachment_id; } oc_set_avatar;
/* User groups (REQ-307-309). A handle is what `@` names: the mention scanner's
 * characters ([A-Za-z0-9._-]), not beginning with a digit, compared without
 * case. The caps keep the whole group in one frame. */
#define OC_GROUP_HANDLE_MAX   48u
#define OC_GROUP_NAME_MAX     80u
#define OC_GROUP_DESC_MAX     500u
#define OC_MAX_GROUP_MEMBERS  1024u   /* people in one group */
#define OC_MAX_GROUP_OP       256u    /* people added or removed by one frame */
#define OC_MAX_GROUPS         256u    /* groups in a workspace */
#define OC_MAX_CHANNEL_GROUPS 32u     /* groups one channel can have */
typedef struct { oc_slice handle; oc_slice name; oc_slice description; } oc_create_group;
typedef struct { uint64_t group_id; oc_slice handle; oc_slice name; oc_slice description; } oc_update_group;
typedef struct { uint64_t group_id; } oc_group_ref;               /* DELETE_GROUP, GROUP_DELETED */
typedef struct { uint64_t group_id; uint16_t count; uint64_t user_ids[OC_MAX_GROUP_OP]; } oc_group_members_op;
typedef struct { uint64_t group_id; oc_slice handle; oc_slice name; oc_slice description;
                 uint64_t created_by; uint16_t count; const uint64_t *members; } oc_group_info;
typedef struct { uint16_t count; } oc_groups_end;
typedef struct { uint64_t channel_id; uint64_t group_id; } oc_channel_group_op;
typedef struct { uint64_t channel_id; uint16_t count; const uint64_t *group_ids; } oc_channel_groups;
/* The members a channel has only through a group (REQ-309); capped like a member list. */
typedef struct { uint64_t channel_id; uint16_t count; const uint64_t *user_ids; } oc_channel_via_group;
typedef struct { uint64_t channel_id; uint64_t message_id; uint16_t total; } oc_mention_unresolved_more;
/* Critical failures (REQ-263). An entry is one failure, by what failed (`key`,
 * stable: "tls.obtain"), in the latest words (`message`); `count` times between
 * `first_ms` and `last_ms`; `current` while it still holds; `acked` once an
 * owner or admin has acknowledged it. */
#define OC_MAX_ALERTS         100
#define OC_MAX_ALERT_KEY       64
#define OC_MAX_ALERT_MESSAGE  400
typedef struct { uint32_t unacked; uint32_t current; } oc_alerts_summary;
typedef struct { uint64_t channel_id; uint64_t message_id; } oc_restore;
typedef struct { uint64_t id; uint64_t first_ms; uint64_t last_ms; uint32_t count;
                 uint8_t current; uint8_t acked; oc_slice key; oc_slice message; } oc_alert;
typedef struct { uint16_t count; const oc_alert *alerts; } oc_alerts;
typedef struct { uint64_t alert_id; } oc_alert_ack;
typedef struct { uint16_t count; uint64_t user_ids[OC_MAX_GROUP_DM]; } oc_open_group_dm;
/* Custom emoji (REQ-072). The image is an attachment id for the same reason an
 * avatar is: the store already handles upload, caps, dedup and reclamation. The
 * NAME is the identity — `:shipit:` must mean one image workspace-wide, or every
 * message containing it is ambiguous. */
#define OC_EMOJI_NAME_MAX 48u
#define OC_MAX_CUSTOM_EMOJI 512u
typedef struct { oc_slice name; uint64_t attachment_id; } oc_add_emoji;
typedef struct { oc_slice name; } oc_delete_emoji;
/* A rename keeps the old name as an alias of the same image (REQ-072): at most
 * OC_MAX_EMOJI_ALIASES per emoji and OC_MAX_EMOJI_ALIASES_TOTAL in a workspace,
 * which keeps the whole catalogue inside one EMOJI_LIST frame. */
#define OC_MAX_EMOJI_ALIASES        8u
#define OC_MAX_EMOJI_ALIASES_TOTAL  256u
typedef struct { oc_slice name; uint64_t attachment_id; uint64_t created_by;
                 /* As of protocol 43: when it was added, and its old names. */
                 uint64_t created_at;
                 uint8_t n_aliases; oc_slice aliases[OC_MAX_EMOJI_ALIASES]; } oc_emoji_entry;
typedef struct { oc_slice name; oc_slice new_name; } oc_rename_emoji;
typedef struct { uint16_t count; const oc_emoji_entry *entries; } oc_emoji_list;
/* Everything a card shows about one person. `phone` is here and NOT on
 * USER_LIST: this frame goes to the one person who asked for the card, where a
 * roster fan-out would hand every member's number to everybody. */
/* A workspace's own profile fields (department, location, manager): defined by
 * an owner or admin, each plain text or a link, in `position` order. A person's
 * values ride PROFILE_INFO; one for a field the workspace no longer has is not
 * sent. A link value starts https://. */
#define OC_MAX_PROFILE_FIELDS      20u
#define OC_PROFILE_FIELD_LABEL_MAX 64u
#define OC_PROFILE_FIELD_VALUE_MAX 200u
#define OC_PROFILE_FIELD_TEXT      0u
#define OC_PROFILE_FIELD_LINK      1u
#define OC_PROFILE_FIELD_SET       0u   /* field_id 0 adds one; otherwise renames it */
#define OC_PROFILE_FIELD_DELETE    1u   /* and every value anyone gave it */
/* `position` 0 on an add puts the field last, on a rename keeps where it is. */
typedef struct { uint64_t field_id; uint8_t op; uint8_t kind; uint16_t position; oc_slice label; } oc_set_profile_field;
typedef struct { uint64_t field_id; uint8_t kind; uint16_t position; oc_slice label; } oc_profile_field;
typedef struct { uint8_t count; const oc_profile_field *fields; } oc_profile_fields;
/* SET_PROFILE_FIELD_VALUE, and each value PROFILE_INFO carries. */
typedef struct { uint64_t field_id; oc_slice value; } oc_profile_field_value;
typedef struct { uint64_t user_id; oc_slice display_name; oc_slice email;
                 oc_slice status_emoji; oc_slice status_text; uint64_t status_expires;
                 oc_slice title; oc_slice timezone; uint64_t avatar_id;
                 uint8_t role; oc_slice full_name; oc_slice pronouns;
                 oc_slice phone; oc_slice voice_id;
                 /* As of protocol 40: the person's values for the workspace's
                  * profile fields, those they filled. */
                 uint8_t n_fields; oc_profile_field_value fields[OC_MAX_PROFILE_FIELDS];
                 /* As of protocol 41: out of office, as on USER_LIST. */
                 uint64_t ooo_start, ooo_end; oc_slice ooo_message; } oc_profile_info;
/* Out of office (REQ-122): apart from the custom status, which shows beside
 * it. `end_ms` 0, or a time already past, clears it; a message is at most
 * OC_OOO_MESSAGE_MAX bytes. */
#define OC_OOO_MESSAGE_MAX 280u
typedef struct { uint64_t start_ms, end_ms; oc_slice message; } oc_set_out_of_office;
/* Counts, not rows: the column shows "#design 12", so the wire carries
 * exactly that and nothing more. */
/* REQ-182. `current` marks the connection asking — you should be able to tell which
 * row is the machine in front of you before revoking one. No token, ever: only its
 * hash is stored. */
typedef struct { uint64_t session_id; uint64_t created_at; uint64_t last_seen;
                 uint64_t expires_at; uint8_t current; oc_slice device_label; } oc_session_entry;
typedef struct { uint16_t count; const oc_session_entry *entries; } oc_session_list;
typedef struct { uint64_t channel_id; uint32_t count; } oc_file_channel_entry;
typedef struct { uint16_t count; const oc_file_channel_entry *entries; } oc_file_channels;
/* `minutes` (REQ-137): with `muted` 1, how long from now, cut to a week as
 * SET_SNOOZE's are; 0 mutes until unmuted. Since protocol 52. */
typedef struct { uint64_t channel_id; uint8_t muted; uint32_t minutes; } oc_set_mute;
typedef struct { uint64_t channel_id; uint64_t message_id; } oc_set_read_cursor;
typedef struct { uint64_t webhook_id; } oc_delete_webhook;
typedef struct { uint64_t webhook_id; } oc_webhook_deleted;
typedef struct { uint8_t status; } oc_set_presence;
/* `dnd` is the pause/schedule FACT for other people (REQ-122/278) — one bit,
 * never the end time. Appended after `status`, and decoded tolerantly, so a peer
 * built before it existed still reads the frame it always read. */
typedef struct { uint64_t user_id; uint8_t status; uint8_t dnd; } oc_presence_update;
/* `thread_root` (REQ-121): the thread the typer is composing in, 0 for the
 * channel's main scroll. Appended to both: protocol 36. */
typedef struct { uint64_t channel_id; uint64_t thread_root; } oc_typing;
typedef struct { uint64_t channel_id; uint64_t user_id; uint64_t thread_root; } oc_typing_update;
/* Notification preferences (REQ-130/131). */
typedef struct { uint64_t channel_id; uint8_t level; } oc_set_notify_pref;
/* The notification schedule (REQ-136, ARCH-103). `mode`: 0 off, 1 every day,
 * 2 weekdays, 3 custom. `start_min`/`end_min` are the ALLOWED window for modes 1
 * and 2; mode 3 reads the per-weekday rows instead, weekday 0 = Sunday.
 *
 * `tz_offset_min` rides along because the window is meaningless without it: the
 * day boundaries are the user's local ones, and only the client knows the zone
 * (the same reason SET_SNOOZE carries minutes rather than an instant). */
#define OC_SCHEDULE_DAYS 7u
enum { OC_DND_OFF = 0, OC_DND_EVERY_DAY = 1, OC_DND_WEEKDAYS = 2, OC_DND_CUSTOM = 3 };
/* Or'd into `mode` on SCHEDULE: the member set none of their own, so this is
 * the workspace's default (OPENCHIME_DEFAULT_QUIET_HOURS), resolved. Alone on
 * SET_SCHEDULE: drop my own and follow the default again. */
#define OC_DND_FROM_DEFAULT 0x80u
#define OC_DND_MODE(m) ((uint8_t)((m) & 0x7Fu))
typedef struct { uint8_t weekday; uint8_t enabled; uint16_t start_min; uint16_t end_min; } oc_schedule_day;
typedef struct { uint8_t mode; int16_t tz_offset_min;
                 uint16_t start_min, end_min;
                 uint8_t count; const oc_schedule_day *days; } oc_schedule;
/* Keyword alerts and priority people (REQ-135). Both are REPLACE-the-whole-list
 * ops: the lists are short, and a client that edits one has the whole thing in
 * front of it — an add/remove pair would need ids for terms that are their own
 * identity. */
#define OC_MAX_KEYWORDS 64u
#define OC_MAX_PRIORITY 64u
#define OC_KEYWORD_MAX  64u
typedef struct { uint8_t count; const oc_slice *terms; } oc_set_keywords;
typedef struct { uint8_t count; const uint64_t *people; } oc_set_priority;
typedef struct { uint8_t n_terms; const oc_slice *terms;
                 uint8_t n_people; const uint64_t *people; } oc_alert_prefs;
/* Muted people: the people one person has chosen to stop hearing from. Their
 * messages, replies, reactions and mentions notify that person nowhere and count
 * as unread for nobody who muted them, and a client shows them folded away until
 * revealed. Kept by the daemon so every device and push agree; the muted person
 * is told nothing and sees no change. */
#define OC_MAX_MUTED_USERS 256u
typedef struct { uint64_t muted_id; uint8_t on; } oc_set_user_mute;
typedef struct { uint16_t count; const uint64_t *ids; } oc_muted_users;
/* Blocks and DM privacy. A block is its blocker's alone and is never shown to
 * the person blocked: they cannot start a direct conversation with the blocker,
 * and what they send into one they already share is kept for its other members
 * but withheld from the blocker, live and in backfill, for good. DM privacy
 * says who may start a new direct conversation with a person: anyone, or
 * nobody. A refusal of either kind is the same OC_ERR_DM_REFUSED. */
#define OC_MAX_BLOCKS        256u
#define OC_BLOCK_LIST_MAX    500u
#define OC_DM_PRIVACY_ANYONE 0u
#define OC_DM_PRIVACY_NOBODY 1u
typedef struct { uint64_t blocked_id; uint8_t on; } oc_set_block;
typedef struct { uint8_t dm_privacy; uint16_t count; const uint64_t *ids; } oc_blocks;
typedef struct { uint64_t blocker_id, blocked_id, since_ms; } oc_block_entry;
typedef struct { uint16_t count; const oc_block_entry *entries; } oc_block_list;

/* One thread in the aggregated view (REQ-062). `unread` counts replies by other
 * people past my per-thread cursor — a channel cursor cannot answer this, since
 * reading a channel says nothing about whether I read its threads.
 *
 * `following` is whether I would be notified: participation is derived (I wrote
 * the root or a reply), so the flag reports the resolved answer rather than the
 * presence of a row (ARCH-104). */
#define OC_MAX_THREADS 100u
enum { OC_THREADF_ALL = 0, OC_THREADF_UNREAD = 1 };
typedef struct {
    uint64_t root_id, channel_id, root_author;
    uint64_t root_at, last_reply_at;
    uint32_t reply_count, unread;
    uint8_t  following;
    oc_slice preview;
    uint8_t  action;   /* the root is an action; preview is its text (REQ-058) */
} oc_thread_summary;
typedef struct { uint8_t filter; } oc_list_threads;
typedef struct { uint32_t count; } oc_threads;
typedef struct { uint64_t root_id, channel_id; uint8_t on; } oc_set_thread_follow;
/* `up_to` 0 means "everything in it", which is what opening a thread means. */
typedef struct { uint64_t root_id, up_to; } oc_mark_thread_read;

/* Minutes east of UTC at the moment of sending (ARCH-103). Signed: west of
 * Greenwich is negative, and the range spans -720..+840 including the offsets
 * that are not whole hours. */
typedef struct { int16_t tz_offset_min; } oc_set_tz_offset;

/* REQ-278. Minutes FROM NOW, as Slack's API takes them: the presets are all
 * durations, and only the client knows the timezone that turns "until tomorrow"
 * into an instant. 0 ends the pause — there is no second op. */
typedef struct { uint32_t minutes; } oc_set_snooze;
/* The absolute instant it ends, 0 for "not paused". Self-only: other people
 * learn THAT you are not to be disturbed, never when you are back (REQ-122). */
typedef struct { uint64_t until_ms; } oc_snooze;

/* Push device-token registration (REQ-132). platform: OC_PUSH_APNS / OC_PUSH_FCM. */
#define OC_PUSH_APNS        0u
#define OC_PUSH_FCM         1u
#define OC_DEVICE_TOKEN_MAX 512u
typedef struct { uint8_t platform; oc_slice token; } oc_register_device_token;
/* A token as APNs (hex) and FCM (letters, digits, `_`, `-`, `:`, `.`) issue them,
 * 1 to OC_DEVICE_TOKEN_MAX-1 bytes: anything else is no real device's, and a
 * quote or a backslash would break the JSON it is sent in. */
int oc_device_token_ok(const uint8_t *tok, size_t len);
typedef struct { uint8_t ok; uint16_t code; } oc_device_token_ack;
/* `muted` appended per entry — which IS a layout change, not a compatible one: this
 * is a repeated list, so an extra byte per entry shifts every entry after the first.
 * My first note here claimed otherwise. Hence the bump to protocol 3, which the
 * search cursor needs regardless. */
/* `follow_threads` (REQ-282): every thread in the conversation is followed, as
 * if each were, unless muted or one is unfollowed by itself. Appended per entry:
 * a layout change, so protocol 37. */
/* `muted_until_ms` (REQ-137): when a timed mute ends, 0 for a mute with no end
 * or none. Appended per entry: protocol 52. */
typedef struct { uint64_t channel_id; uint8_t level; uint8_t muted; uint8_t follow_threads;
                 uint64_t muted_until_ms; } oc_notify_pref_entry;
/* SET_CHANNEL_THREAD_FOLLOW: follow every thread in a conversation, or stop. */
typedef struct { uint64_t channel_id; uint8_t on; } oc_set_channel_thread_follow;
typedef struct { uint8_t level; } oc_set_notify_default;
/* `notify_default` (REQ-134) rides here so a client learns the fallback with the rest
 * of its notification state, rather than needing a second round trip. Appended at the
 * END of the fixed fields, before the repeated list, which is a layout change — and
 * the reason it lands in the same release as protocol 3. */
/* The DND window's three fields left with REQ-136: the schedule is its own frame
 * now, and three stale fields describing the opposite sense would have read
 * correctly while being wrong. */
typedef struct { uint8_t notify_default;
                 uint16_t count; const oc_notify_pref_entry *entries; } oc_notify_prefs;
/* Synced client settings bucket (the daemon-side layer of the client config). */
/* `recipients` is a comma-separated user-id list, used only when channel_id is 0
 * — a draft written before it was addressed (REQ-229, ARCH-101 as amended). */
typedef struct { uint64_t channel_id; uint64_t thread_root;
                 oc_slice recipients; oc_slice body; } oc_set_draft;
/* `id` distinguishes UNADDRESSED drafts from each other: they all have
 * channel_id 0, so the conversation key cannot tell them apart. */
typedef struct { uint64_t id; uint64_t channel_id; uint64_t thread_root;
                 uint64_t updated_ms; oc_slice recipients; oc_slice body; } oc_draft;

enum { OC_SCHED_PENDING = 0, OC_SCHED_SENT = 1, OC_SCHED_FAILED = 2, OC_SCHED_GONE = 3 };
typedef struct { uint64_t channel_id; uint64_t thread_root;
                 uint64_t send_at_ms; oc_slice body; } oc_schedule_message;
typedef struct { uint64_t id; } oc_cancel_scheduled;
typedef struct { uint64_t id; uint64_t send_at_ms; oc_slice body; } oc_update_scheduled;
typedef struct { uint64_t id; uint64_t channel_id; uint64_t thread_root;
                 uint64_t send_at_ms; uint64_t created_ms; uint8_t state;
                 oc_slice fail_reason; oc_slice body; } oc_scheduled;
typedef struct { uint16_t count; } oc_scheduled_list;
typedef struct { uint16_t count; } oc_drafts;
typedef struct { oc_slice client_type; oc_slice key; oc_slice value; } oc_set_client_setting;
typedef struct { oc_slice client_type; } oc_list_client_settings;
typedef struct { oc_slice key; oc_slice value; } oc_client_setting_entry;
/* Storage usage + policy + reclamation history (REQ-214/215). Sent only to an
 * owner/admin. `attach_bytes`/`attach_count` cover live attachments; the
 * reclaimed_* counts are cumulative and come from the attachments table's
 * reclaim_reason, which is what makes eviction auditable after the fact. */
typedef struct {
    uint64_t total_bytes;
    uint64_t avail_bytes;
    uint64_t attach_bytes;
    uint64_t attach_count;
    uint64_t reclaimed_orphan;
    uint64_t reclaimed_expired;
    uint64_t reclaimed_evicted;
    uint64_t last_reclaim_ms;   /* 0 if nothing has ever been reclaimed */
    uint64_t max_age_days;      /* 0 = keep forever */
    uint64_t reserve_bytes;
    uint8_t  evict_enabled;
    uint8_t  under_pressure;
} oc_storage_status;

/* Usage (REQ-043, the console's usage figures): how much the workspace is used, and where, over the last
 * `days` UTC days (1..OC_USAGE_MAX_DAYS), today included. Sent only to an
 * owner/admin. A day is days since the epoch in UTC; a week is an ISO week,
 * written yyyyww (202645). Active members are those who signed in or used a
 * session that day (or week); messages are those people posted: the
 * workspace's own messages and call events are not counted. A private channel's name is sent only to someone who can read it. */
#define OC_USAGE_MAX_DAYS      90
#define OC_USAGE_MAX_WEEKS     15   /* 90 days span at most 14 ISO weeks; one spare */
#define OC_USAGE_TOP_CHANNELS  10
typedef struct { uint16_t days; } oc_usage_req;
typedef struct { uint32_t day; uint32_t active; uint32_t messages; } oc_usage_day;
typedef struct { uint32_t week; uint32_t active; } oc_usage_week;
typedef struct { uint64_t channel_id; uint32_t messages; uint8_t is_private; oc_slice name; } oc_usage_channel;
typedef struct {
    uint16_t days;
    uint16_t n_days;      const oc_usage_day     *day;      /* oldest first */
    uint16_t n_weeks;     const oc_usage_week    *week;     /* oldest first */
    uint16_t n_channels;  const oc_usage_channel *channel;  /* busiest first */
} oc_usage;

/* Audit log paging (REQ-251). `before_ms` pages backwards from a timestamp
 * rather than by offset, so a boundary stays stable as new entries arrive;
 * 0 asks for the newest page. */
#define OC_AUDIT_PAGE_MAX 200u
/* family 0, actor_id 0 and an empty action match any: each set filter narrows the
 * page in the daemon, so a page holds only matching rows, paged by before_ms. */
typedef struct { uint64_t before_ms; uint16_t limit;
                 uint8_t family; uint64_t actor_id; oc_slice action; } oc_audit_query;

typedef struct {
    uint64_t at_ms;
    uint64_t actor_id;
    uint64_t target_id;
    oc_slice actor_name;
    oc_slice action;
    oc_slice target;
    oc_slice detail;      /* never the secret involved (ARCH-79) */
    uint8_t  family;      /* 1 admin, 2 account, 3 security, 4 moderation */
    uint8_t  outcome;     /* 1 ok, 0 denied/failed */
    uint64_t channel_id;  /* the channel it happened in, 0 for none (protocol 46) */
} oc_audit_entry;

typedef struct {
    uint16_t count;
    const oc_audit_entry *entries;
} oc_audit_page;

typedef struct { oc_slice client_type; uint16_t count;
                 const oc_client_setting_entry *entries; } oc_client_settings;
/* Audio call signaling (REQ-150, REQ-301-305, ARCH-73). A participant is a user
 * on one device: the slot the daemon gave it for the call's length (the low byte
 * of its SFrame KIDs) and the device's public key, which the others seal their
 * media keys to (ARCH-113, CALLS.md §5). */
typedef struct { uint64_t user_id; uint8_t slot; uint8_t device_key[OC_CALL_DEVICE_KEY_LEN];
                 uint8_t codecs; uint8_t flags; } oc_call_part;
/* oc_call_part.flags: its connection went and its seat is held for a rejoin
 * (PROTOCOL.md §5.17) -- in the roster, receiving nothing, until it is back. */
#define OC_CALL_PART_AWAY 0x01u
/* ...and its camera is on (CALL_CAMERA): the others show its picture, and the
 * relay forwards its camera stream (REQ-160). */
#define OC_CALL_PART_CAMERA 0x02u
/* ...and it is the Recorder (CALLS.md §8): the daemon's, recording the call. It
 * sends no audio or video, is not counted toward the cap, and is shown as
 * "Recorder"; every device seals its key to it as to anyone in the call. */
#define OC_CALL_PART_RECORDER 0x04u
/* The Recorder's user id on a roster and in a sealed key's info: no account's. */
#define OC_CALL_RECORDER_ID UINT64_C(0xFFFFFFFFFFFFFF00)
/* The stream a call packet belongs to, in the clear in front of its ciphertext
 * and authenticated as the SFrame metadata (CALLS.md §5.4): the relay reads it
 * to decide who gets a camera's packets, and cannot change it unnoticed.
 * Audio carries the state and control packets too. */
#define OC_CALL_STREAM_AUDIO  0u
#define OC_CALL_STREAM_SHARE  1u
#define OC_CALL_STREAM_CAMERA 2u
#define OC_CALL_STREAMS       3u
/* The video codecs a participant can decode, as bits (ARCH-87). VP9 is the one
 * every client has; a later codec is a new bit, chosen only when everyone has it. */
#define OC_CALL_CODEC_VP9 0x01u
/* Start a call (CALLS.md §1): its subject, the people asked, and -- when it is
 * started from a conversation -- that conversation, which gets one message
 * about it and nothing else; 0 from Calls home. The starter joins it at once,
 * with its device key and the codecs it can decode, as CALL_JOIN would. */
typedef struct { uint64_t from_channel; oc_slice subject; uint8_t device_key[OC_CALL_DEVICE_KEY_LEN];
                 uint8_t codecs; uint16_t n_invite; const uint64_t *invite; } oc_call_start;
/* Join a call this user is invited to, or rejoin it. */
typedef struct { uint64_t call_id; uint8_t device_key[OC_CALL_DEVICE_KEY_LEN]; uint8_t codecs; } oc_call_join;
typedef struct { uint64_t call_id; } oc_call_leave;
typedef struct { uint64_t call_id; uint16_t udp_port; oc_slice token;
                 uint8_t slot; uint32_t epoch; uint64_t starter; uint64_t started_at;
                 uint16_t count; const oc_call_part *parts; } oc_call_joined;
typedef struct { uint64_t call_id; uint32_t epoch;
                 uint16_t count; const oc_call_part *parts; } oc_call_roster;
typedef struct { uint64_t call_id; uint16_t count; const uint64_t *users; } oc_call_invite;
typedef struct { uint64_t call_id; } oc_call_decline;
typedef struct { uint64_t call_id; } oc_call_end;
/* Rename the call: anyone in it may (CALLS.md §1). */
typedef struct { uint64_t call_id; oc_slice subject; } oc_call_subject;
/* A call as Calls home lists it, sent to its participants and invitees on
 * every change and at sign-in. `from_channel` is the conversation it was
 * started from, 0 for none; `chat_channel` is the call's own chat. `invited` is who is asked and has not yet joined
 * or declined. `ended` says the call is over: the last one about it. `sharer`
 * is who is sharing a screen, 0 for nobody (REQ-161). */
typedef struct { uint64_t call_id; oc_slice subject; uint64_t starter; uint64_t started_at;
                 uint64_t from_channel; uint64_t chat_channel; uint8_t flags;
                 uint8_t ended; uint16_t n_parts; const uint64_t *parts;
                 uint16_t n_invited; const uint64_t *invited; uint64_t sharer;
                 uint64_t rec_by; } oc_call_state;   /* rec_by: who started the recording going on, 0 none */
/* oc_call_state.flags: the call is being recorded (CALLS.md §8). */
#define OC_CALL_STATE_RECORDING 0x01u
/* Start (on = 1) or stop recording the call; anyone in it may (CALLS.md §8). */
typedef struct { uint64_t call_id; uint8_t on; } oc_call_record;
/* Start (on = 1) or stop sharing a screen. One sharer at a time: a start takes
 * over from whoever was sharing (REQ-161). */
typedef struct { uint64_t call_id; uint8_t on; } oc_call_share;
/* Turn this participant's camera on (1) or off (0); the roster carries it as
 * OC_CALL_PART_CAMERA (REQ-160). */
typedef struct { uint64_t call_id; uint8_t on; } oc_call_camera;
/* Whose cameras the relay sends this participant: every one (`all` = 1, and
 * `users` empty), or the `count` named. A join starts at every one. */
typedef struct { uint64_t call_id; uint8_t all; uint16_t count; const uint64_t *users; } oc_call_video_sub;
/* CALL_MEDIA (PROTOCOL.md §5.17): the relay's UDP datagram, carried over the
 * connection instead. Client to server it is {seq, stream, ct} -- no token: the
 * connection is authenticated and in one call -- and server to client
 * {sender, seq, stream, ct}, the fields the relay puts in front of a UDP one.
 * An empty `ct` is a keepalive, answered to its sender alone. */
typedef struct { uint64_t sender; uint16_t seq; oc_slice ct; uint8_t stream; } oc_call_media_pkt;
/* A media key sealed to each recipient (HPKE enc ‖ ciphertext, opaque to the
 * daemon). */
typedef struct { uint64_t recipient; oc_slice sealed; } oc_call_key_entry;
typedef struct { uint64_t call_id; uint32_t epoch;
                 uint16_t count; const oc_call_key_entry *entries; } oc_call_key;
typedef struct { uint64_t call_id; uint32_t epoch; uint64_t sender;
                 oc_slice sealed; } oc_call_key_for;
/* How a call ended (CALLS.md §1), on the wire: 0 while it runs. */
#define OC_CALL_RUNNING        0u
#define OC_CALL_ENDED_LEFT     1u   /* the last person left */
#define OC_CALL_ENDED_ALL      2u   /* ended for everyone */
#define OC_CALL_ENDED_STOPPED  3u   /* the daemon stopped with it open */
/* A call's timeline (SCHEMA.md call_events), on the wire. */
enum { OC_CALL_EV_CAMERA_ON = 1, OC_CALL_EV_CAMERA_OFF = 2, OC_CALL_EV_SHARE_ON = 3,
       OC_CALL_EV_SHARE_OFF = 4, OC_CALL_EV_RECORD_ON = 5, OC_CALL_EV_RECORD_OFF = 6,
       OC_CALL_EV_SUBJECT = 7 };
/* A recording's state (SCHEMA.md call_recordings). */
#define OC_CALL_REC_RECORDING  1u
#define OC_CALL_REC_PROCESSING 2u
#define OC_CALL_REC_READY      3u
#define OC_CALL_REC_FAILED     4u
/* CALL_HISTORY: a page of the calls this user was asked to, newest first,
 * those started before `before_ms` (0: from the newest), at most `limit`
 * (1..OC_CALL_HISTORY_PAGE). */
#define OC_CALL_HISTORY_PAGE 50u
typedef struct { uint64_t before_ms; uint16_t limit; } oc_call_history;
/* A call as the history lists it, as this user saw it: `flags` OC_CALL_HIST_*. */
#define OC_CALL_HIST_JOINED     0x01u   /* this user took part */
#define OC_CALL_HIST_MISSED     0x02u   /* asked, never joined nor declined, and it is over */
#define OC_CALL_HIST_DECLINED   0x04u
#define OC_CALL_HIST_PENDING    0x08u   /* running, and this user is asked and has not answered */
#define OC_CALL_HIST_RECORDING  0x10u   /* it has a recording ready */
#define OC_CALL_HIST_TRANSCRIPT 0x20u   /* it has a transcript */
/* `faces`: up to OC_CALL_HIST_FACES of who took part, in the order they first
 * joined, for a row's faces. */
#define OC_CALL_HIST_FACES 3u
typedef struct { uint64_t call_id; oc_slice subject; uint64_t starter; uint64_t started_at; uint64_t ended_at;
                 uint8_t end_reason; uint64_t from_channel; uint64_t chat_channel; uint16_t n_people;
                 uint8_t flags; uint8_t n_faces; uint64_t faces[OC_CALL_HIST_FACES]; } oc_call_hist_entry;
typedef struct { uint16_t count; const oc_call_hist_entry *entries; uint8_t more; } oc_call_history_page;
/* CALL_DETAIL: one call's page, its transcript's lines from `line_from`. */
typedef struct { uint64_t call_id; uint32_t line_from; } oc_call_detail;
#define OC_CALL_PAGE_STAYS      128u
#define OC_CALL_PAGE_INVITEES   128u
#define OC_CALL_PAGE_EVENTS     128u
#define OC_CALL_PAGE_RECORDINGS 16u
#define OC_CALL_PAGE_LINES      200u
#define OC_CALL_PAGE_TEXT       24576u   /* bytes of transcript text in one page, at most */
typedef struct { uint64_t user_id; uint64_t joined_at; uint64_t left_at; } oc_call_stay;
typedef struct { uint64_t user_id; uint64_t invited_by; uint64_t invited_at; uint64_t declined_at; } oc_call_invitee;
typedef struct { uint64_t at; uint64_t user_id; uint8_t kind; oc_slice detail; } oc_call_event;
/* A recording: who started it and when, its state, and once ready its length,
 * its size and the attachment it is played from (0 before). */
typedef struct { uint64_t id; uint8_t state; uint64_t started_by; uint64_t started_at; uint64_t stopped_at;
                 uint32_t duration_ms; uint64_t bytes; uint64_t attachment_id; } oc_call_recording;
/* A line of a transcript: who said it, from and to (ms from the call's start). */
typedef struct { uint64_t id; uint64_t speaker; uint32_t start_ms; uint32_t end_ms; oc_slice text; } oc_call_tline;
typedef struct {
    uint64_t call_id; oc_slice subject; uint64_t starter; uint64_t started_at; uint64_t ended_at;
    uint8_t end_reason; uint64_t from_channel; uint64_t chat_channel;
    uint16_t n_stays; const oc_call_stay *stays;
    uint16_t n_invitees; const oc_call_invitee *invitees;
    uint16_t n_events; const oc_call_event *events;
    uint16_t n_recordings; const oc_call_recording *recordings;
    uint8_t has_transcript; oc_slice transcript_lang; uint32_t n_lines_total; uint32_t line_from;
    uint16_t n_lines; const oc_call_tline *lines;
} oc_call_page;
/* CALL_DELETE / CALL_DELETED: `what` OC_CALL_DEL_*; `id` the recording's. */
#define OC_CALL_DEL_TRANSCRIPT 1u
#define OC_CALL_DEL_RECORDING  2u
typedef struct { uint64_t call_id; uint8_t what; uint64_t id; } oc_call_delete;
/* Private DMs (PRIVATE-DM.md). The handshake and the ciphertext are opaque to the
 * daemon; it only routes them between the two devices bound to a private DM. */
#define OC_PDM_MAX_HS     256u     /* one Noise XX message with a short payload */
#define OC_PDM_HEADER_LEN 40u      /* the ratchet's header (shared/ratchet.h) */
#define OC_PDM_MAX_CT     16400u   /* 16 KB of text and the AEAD tag */
/* Why a private DM ended. */
enum {
    OC_PDM_END_CLOSED   = 1,   /* the other side closed it */
    OC_PDM_END_TAKEN    = 2,   /* accepted on another of this person's devices */
    OC_PDM_END_GONE     = 3,   /* the other device signed out, or stayed away 24 hours */
    OC_PDM_END_LOST     = 4,   /* a device no longer holds the session (it restarted) */
    OC_PDM_END_REFUSED  = 5,   /* the daemon would not open or carry it */
    OC_PDM_END_DECLINED = 6,   /* the invited person declined */
};
typedef struct { uint64_t peer; oc_slice hs; } oc_pdm_open;
typedef struct { uint64_t pdm_id; uint64_t peer; } oc_pdm_opened;
typedef struct { uint64_t pdm_id; uint64_t from; oc_slice hs; } oc_pdm_invite;
typedef struct { uint64_t pdm_id; oc_slice hs; } oc_pdm_hs;               /* PDM_HS and PDM_HS_FOR */
typedef struct { uint64_t pdm_id; oc_slice header; oc_slice ct; } oc_pdm_msg; /* PDM_SEND and PDM_MSG */
typedef struct { uint64_t pdm_id; uint8_t reason; } oc_pdm_end;

/* Attachment transfer (REQ-140/141, ARCH-69). `data` chunks are zero-copy views.
 * sha256 is a 32-byte digest carried as `bytes`. */
/* `media_kind` (as of 44): OC_MEDIA_SNIPPET declares a snippet's text, which the
 * daemon refuses here past OC_SNIPPET_MAX_SIZE; 0 for any other upload. */
typedef struct { uint64_t channel_id; uint8_t idem[OC_IDEM_SIZE]; oc_slice filename; oc_slice mime; uint64_t total_size;
                 uint8_t media_kind; } oc_upload_begin;
typedef struct { uint64_t attachment_id; uint32_t chunk_size; uint32_t window_bytes; } oc_upload_ready;
typedef struct { uint64_t attachment_id; uint32_t seq; oc_slice data; } oc_upload_chunk;
typedef struct { uint64_t attachment_id; uint32_t acked_through; } oc_upload_ack;
typedef struct { uint64_t attachment_id; } oc_upload_end;
typedef struct { uint64_t attachment_id; uint64_t size; oc_slice sha256; } oc_upload_ok;
typedef struct { uint64_t attachment_id; } oc_download_begin;
typedef struct { uint64_t attachment_id; oc_slice filename; oc_slice mime; uint64_t total_size; oc_slice sha256; } oc_download_info;
typedef struct { uint64_t attachment_id; uint32_t seq; oc_slice data; } oc_download_chunk;
typedef struct { uint64_t attachment_id; } oc_download_end;
typedef struct { uint64_t attachment_id; } oc_transfer_cancel;

/* Read-aloud (REQ-291-295, ARCH-111). A voice is named by a stable id and shown
 * by its label; `preview` is the sentence a client plays to audition it. */
#define OC_TTS_VOICE_MAX 16
/* `lang` is the BCP 47 tag the voice speaks ("en-US"). It rides on the voice
 * rather than on the frame because a voice belongs to a language -- an English
 * model cannot read German -- so a client can offer the right ones without a
 * second lookup, and a daemon that grows a second language needs no new frame. */
typedef struct { oc_slice id; oc_slice label; oc_slice lang; } oc_tts_voice;
typedef struct { oc_slice model_version; uint8_t count;
                 oc_tts_voice voices[OC_TTS_VOICE_MAX]; oc_slice preview; } oc_tts_info;
/* The features this daemon offers, by name (REQ-295): a name present means the
 * feature is available on this connection, absent means a client shows nothing
 * of it. Names rather than bit positions, so there is no ceiling to run into and
 * nothing to misnumber; a client ignores a name it does not know. */
#define OC_CAP_MAX 16
#define OC_CAP_TTS "tts"   /* read a conversation aloud (REQ-291) */
#define OC_CAP_STT "stt"   /* speak a message and have it land as text */
#define OC_CAP_CALLS "calls" /* talk in a call (REQ-150, REQ-301) */
#define OC_CAP_CALLS_TCP "calls-tcp" /* call media over the connection (CALL_MEDIA) */
#define OC_CAP_SUMMARIZE "summarize" /* summaries of a channel or DM (REQ-310) */
#define OC_CAP_PDM "pdm" /* private DMs, end to end between two devices (PRIVATE-DM.md) */
#define OC_CAP_POLLS "polls" /* post a poll and vote in one (REQ-225) */
#define OC_CAP_H264_EXPORT "h264-export" /* an H.264 + MP3 copy of a video message (ARCH-135) */
#define OC_CAP_CALL_RECORDING "call-recording" /* record a call (CALLS.md §8) */
typedef struct { uint8_t count; oc_slice names[OC_CAP_MAX]; } oc_capabilities;
/* The workspace's settings as clients are told them, read-only: each a key and
 * its effective value. They are the daemon's configuration (CONFIG.md, the
 * client-visible rows), set by the control plane or the operator; no frame
 * changes one. Sent at sign-in after WORKSPACE_INFO. */
#define OC_WS_SETTINGS_MAX 64
typedef struct { uint8_t count; oc_slice keys[OC_WS_SETTINGS_MAX]; oc_slice values[OC_WS_SETTINGS_MAX]; } oc_workspace_settings;
/* READ_RECEIPTS: whether this person shares their read position with the
 * other members (seen-by, REQ-090). C->S `share` 0 or 1 sets it, OC_RECEIPTS_ASK
 * asks; S->C tells it, to every device of theirs when it changes. Theirs
 * alone: not sharing still shows them everyone else's. */
#define OC_RECEIPTS_ASK 2u
typedef struct { uint8_t share; } oc_read_receipts;
typedef struct { uint64_t message_id; } oc_audio_get;
/* Hear voice `voice_id` (an id TTS_INFO listed) say TTS_INFO's preview sentence.
 * Answered by AUDIO_INFO/AUDIO_CHUNK/AUDIO_END for message_id 0. */
typedef struct { oc_slice voice_id; } oc_voice_preview_get;
typedef struct { uint64_t message_id; uint32_t duration_ms; uint64_t total_size; } oc_audio_info;
typedef struct { uint64_t message_id; uint32_t seq; oc_slice data; } oc_audio_chunk;
typedef struct { uint64_t message_id; } oc_audio_end;

/* The export of a video message (ARCH-135). EXPORT_GET asks for the H.264 + MP3
 * copy of attachment `attachment_id`, which must be a video message the caller
 * may read; it is answered as a download is, by EXPORT_INFO, EXPORT_CHUNKs and
 * EXPORT_END, or by an ERROR naming the attachment. */
typedef struct { uint64_t attachment_id; } oc_export_get;
typedef struct { uint64_t attachment_id; uint32_t duration_ms; uint64_t total_size; } oc_export_info;
typedef struct { uint64_t attachment_id; uint32_t seq; oc_slice data; } oc_export_chunk;
typedef struct { uint64_t attachment_id; } oc_export_end;

/* Image previews (ARCH-137). PREVIEW_BEGIN asks for rung `rung` of attachment
 * `attachment_id` (OC_PREVIEW_RUNG_*), under the download's own gate; it is
 * answered by PREVIEW_INFO, PREVIEW_CHUNKs and PREVIEW_END, or by an ERROR
 * naming the attachment -- PREVIEW_MISSING when there is no such preview, and
 * the client then downloads the original. `mime` is the preview's, always its
 * original's format. */
#define OC_PREVIEW_RUNG_INLINE_WIRE   1u
#define OC_PREVIEW_RUNG_EXPANDED_WIRE 2u
typedef struct { uint64_t attachment_id; uint8_t rung; } oc_preview_begin;
typedef struct { uint64_t attachment_id; uint8_t rung; uint32_t width; uint32_t height; oc_slice mime;
                 uint64_t total_size; } oc_preview_info;
typedef struct { uint64_t attachment_id; uint8_t rung; uint32_t seq; oc_slice data; } oc_preview_chunk;
typedef struct { uint64_t attachment_id; uint8_t rung; } oc_preview_end;

/* Agents and their tokens. `scopes` is scope names from the catalog
 * (shared/scopes.h) separated by single spaces; `token` is
 * OC_PRINCIPAL_TOKEN_PREFIX and 32 bytes in base64url. */
#define OC_AGENT_TOKEN_LIST_MAX 16

/* Outgoing webhooks. `events` is event names separated by single spaces;
 * `channels` the conversations whose events it receives (none: only
 * `user_change`). */
#define OC_OUTWH_MAX_CHANNELS 32
#define OC_OUTWH_LIST_MAX     32
typedef struct { oc_slice url; oc_slice events; uint16_t n_channels; uint64_t channels[OC_OUTWH_MAX_CHANNELS]; }
    oc_create_outgoing_webhook;
typedef struct { uint64_t webhook_id; oc_slice secret; } oc_outgoing_webhook_secret;
/* RELEASE_NOTES_GET: a build id (CLIENT.md). RELEASE_NOTES: that build id,
 * central's HTTP status (200 notes, 404 not a release) and its body, at most
 * OC_RELEASE_NOTES_MAX bytes. */
#define OC_RELEASE_NOTES_MAX   60000u
#define OC_BUILD_ID_MAX        64u
typedef struct { oc_slice build_id; } oc_release_notes_get;
/* SYNC and SYNC_DONE: the token the barrier is named by, echoed back. */
typedef struct { uint64_t token; } oc_sync;
typedef struct { oc_slice build_id; uint16_t status; oc_slice body; } oc_release_notes;
typedef struct { uint64_t webhook_id; oc_slice url; oc_slice events; uint8_t enabled; oc_slice disabled_reason;
                 uint64_t created_by; uint64_t created_at_ms; uint16_t n_channels;
                 uint64_t channels[OC_OUTWH_MAX_CHANNELS]; } oc_outgoing_webhook_entry;
typedef struct { uint16_t count; const oc_outgoing_webhook_entry *entries; } oc_outgoing_webhook_list;
typedef struct { uint64_t webhook_id; uint8_t enabled; } oc_set_outgoing_webhook;
typedef struct { uint64_t webhook_id; } oc_delete_outgoing_webhook;
typedef struct { oc_slice name; oc_slice token_name; oc_slice scopes; } oc_create_agent;
typedef struct { uint64_t agent_id; uint64_t token_id; oc_slice token; oc_slice scopes; } oc_agent_token;
typedef struct { uint64_t agent_id; } oc_remove_agent;
typedef struct { uint64_t agent_id; oc_slice name; oc_slice scopes; } oc_mint_agent_token;
typedef struct { uint64_t agent_id; } oc_list_agent_tokens;
typedef struct { uint64_t token_id; oc_slice name; oc_slice scopes; uint64_t created_by; uint64_t created_at_ms;
                 uint64_t last_used_at_ms; oc_slice last_used_from; } oc_agent_token_entry;
typedef struct { uint64_t agent_id; uint16_t count; const oc_agent_token_entry *entries; } oc_agent_token_list;
typedef struct { uint64_t agent_id; uint64_t token_id; } oc_revoke_agent_token;

/* A person's AI clients (AUTH.md §8.13). `code` is the eight letters as typed
 * (either case, a dash anywhere); `lifetime_days` 0 (never), 30, 90 or 365;
 * `all` 1 asks for, or revokes from, everyone's (an owner or admin). */
#define OC_CONNECTION_LIST_MAX 500
typedef struct { oc_slice code; } oc_connection_code;
typedef struct { oc_slice code; oc_slice client_name; oc_slice redirect_uri; } oc_connection_request;
typedef struct { oc_slice code; uint8_t approve; uint32_t lifetime_days; } oc_connection_decide;
typedef struct { uint8_t approved; oc_slice client_name; } oc_connection_decided;
typedef struct { uint8_t all; } oc_list_connections;
typedef struct { uint64_t connection_id; uint64_t user_id; oc_slice user_name; oc_slice client_name;
                 uint64_t created_at_ms; uint64_t last_used_at_ms; uint64_t expires_at_ms; uint32_t lifetime_days; } oc_connection_entry;
typedef struct { uint8_t all; uint16_t count; const oc_connection_entry *entries; } oc_connection_list;
typedef struct { uint64_t connection_id; uint8_t all; } oc_revoke_connection;

/* Voice input (REQ-296-300, ARCH-112). A segment is 16 kHz mono signed 16-bit
 * little-endian PCM, at most max_segment_ms long. */
#define OC_STT_RATE        16000u
#define OC_STT_MODE_PTT    0u   /* push to talk: the words come back */
#define OC_STT_MODE_FREE   1u   /* free talk: the daemon posts them */
typedef struct { oc_slice model_version; oc_slice lang; uint32_t max_segment_ms; } oc_stt_info;
typedef struct { uint32_t segment_id; uint8_t mode; uint64_t channel_id; uint64_t thread_root;
                 uint8_t idem[OC_IDEM_SIZE]; uint32_t sample_count; } oc_stt_begin;
typedef struct { uint32_t segment_id; uint32_t seq; oc_slice data; } oc_stt_chunk;
typedef struct { uint32_t segment_id; } oc_stt_end;
/* message_id is the message free talk posted; 0 in push to talk or when nothing
 * was said. */
typedef struct { uint32_t segment_id; uint64_t message_id; oc_slice text; } oc_stt_text;
typedef struct { uint16_t count; const oc_channel_list_entry *entries; } oc_channel_list;
/* `title`, `timezone` and the custom status ride here as of protocol 7 (REQ-289).
 * They were on PROFILE_INFO alone, which the daemon sends ONLY to the user who
 * edited them — so no client ever learned anyone else's, and the profile card had
 * to say the fields were not built although REQ-240 shipped them. A directory
 * cannot exist without them, and neither could the card. */
typedef struct { uint64_t user_id; uint8_t role; uint8_t disabled; oc_slice email;
                 oc_slice display_name; uint64_t avatar_id;
                 oc_slice title; oc_slice timezone;
                 oc_slice status_emoji; oc_slice status_text;
                 /* Both are drawn BESIDE a name, so the directory (REQ-289) and
                  * every roster need them from here — PROFILE_INFO reaches only
                  * the person who edited it. `phone` is deliberately absent. */
                 oc_slice full_name; oc_slice pronouns;
                 /* Everyone hears the same voice for the same author (REQ-292),
                  * so it travels with the roster, not only with the card. */
                 oc_slice voice_id;
                 /* OC_USER_SYSTEM: the workspace's own sender, which posts
                  * what the workspace says (its welcome); not a person. */
                 uint8_t flags;
                 /* As of protocol 41: out of office, as stored. In force while
                  * start <= now < end; the reader decides. */
                 uint64_t ooo_start, ooo_end; oc_slice ooo_message; } oc_user_list_entry;
#define OC_USER_SYSTEM 0x01u
/* An agent (docs/details/MCP.md §3.1, §7): not a person, but an account a
 * token acts as; every surface that names it says so. A bit beside
 * OC_USER_SYSTEM in the same byte, so the entry's layout is unchanged. */
#define OC_USER_AGENT  0x02u
/* An agent's token as it is shown once and presented: this prefix, then its
 * 32 random bytes in base64url, so a secret scanner can recognise a leaked
 * one (docs/details/MCP.md §10.1). */
#define OC_PRINCIPAL_TOKEN_PREFIX "ocpt_"
typedef struct { uint16_t count; const oc_user_list_entry *entries; } oc_user_list;
typedef struct { uint64_t user_id; uint8_t role; } oc_set_role;
/* `email` binds the invite to an address, consumed at that address's first
 * verified sign-in (AUTH.md §8.4); empty mints a bearer token for a local account. */
/* `uses`: how many may redeem it (REQ-026): 1 for one person, N, or 0 for no
 * limit until it expires. More than one makes a member-role link to share. */
typedef struct { uint8_t role; oc_slice email; uint16_t uses; } oc_invite_user;
/* Whether `s` has the shape of an address an invite can be bound to: one "@",
 * a local part of 1-64 bytes with no spaces, controls or list separators, and a
 * domain of dot-separated labels (at least two, none empty). 254 bytes at most.
 * The daemon refuses INVITE_USER with any other email; a client asks first, so
 * the person hears it before anything is sent. */
int oc_email_plausible(const char *s);
typedef struct { uint64_t user_id; } oc_remove_user;
/* An administrator's reset of a local account (AUTH.md §2): `clear_factors` 1
 * also turns its second step off when the link is used. The answer carries the
 * link's token, hex, which the page `/account/reset?t=` takes. */
typedef struct { uint64_t user_id; uint8_t clear_factors; } oc_reset_credential;
typedef struct { uint64_t user_id; oc_slice token; } oc_credential_reset;
/* A removed member brought back (REQ-033): answered with USER_UPDATED
 * (disabled 0), and for a local account a CREDENTIAL_RESET too -- removal took
 * its password, so the link is how it gets one. */
typedef struct { uint64_t user_id; } oc_enable_user;
/* Ask for a member's whole profile, `user_id` 0 meaning mine; answered with
 * PROFILE_INFO, whose phone is filled for one's own profile only. A client
 * that changes one field fetches first, since SET_PROFILE replaces them all. */
typedef struct { uint64_t user_id; } oc_get_profile;
/* Sign one of your own sessions out (REQ-182): its row goes and its connection
 * closes. Answered with a fresh SESSION_LIST. */
typedef struct { uint64_t session_id; } oc_revoke_session;
/* A local account's own address: recorded unverified, so it admits nobody
 * anywhere; answered with PROFILE_INFO. */
typedef struct { oc_slice email; } oc_set_email;
#define OC_MAX_EMAIL 254u
typedef struct { uint64_t user_id; uint8_t role; uint8_t disabled; } oc_user_updated;
typedef struct { oc_slice token; uint8_t role; uint64_t expires_at; uint16_t uses; } oc_invite_created;
/* An outstanding invite, identified by a server-side id rather than its
 * token: the token is not recoverable (only its hash is stored) and putting one on
 * the wire again would hand it to anyone who could read a list. */
typedef struct { uint64_t invite_id; uint8_t role; uint64_t created_at; uint64_t expires_at;
                 uint64_t created_by; uint16_t uses, used; } oc_invite_entry;
typedef struct { uint16_t count; const oc_invite_entry *entries; } oc_invite_list;
typedef struct { uint64_t invite_id; } oc_revoke_invite;
/* Self-service profile (REQ-020). */
typedef struct { oc_slice name; } oc_set_display_name;
typedef struct { uint64_t user_id; oc_slice display_name; } oc_profile_updated;
/* SEARCH carries the parsed FILTERS as fields and the leftover text as the FTS
 * query (REQ-081): `from:`/`in:`/`has:`/dates are predicates on columns, and
 * MATCHing them as literal text would find messages that merely mention them.
 * Parsing lives in shared/searchq.c so both frontends mean the same thing.
 *
 * `before_id` is the paging cursor: the id of the last row of the page before,
 * 0 for the first page. With `sort` newest first (0) the next page is the ids
 * below it, oldest first (1) the ids above it, and by relevance (2) the rows
 * after (`cursor_rank`, `before_id`) in (rank, id) order — a keyset cursor in
 * every order, stable under concurrent posting, unlike an offset. A rank is
 * bm25 × 1,000,000, rounded, so the wire carries no floating point; lower is
 * the better match. A message posted since moves every bm25 score, so the
 * daemon measures the cursor row's rank afresh and uses `cursor_rank` only when
 * that row no longer matches. Relevance with no text to rank falls back to
 * newest first. */
enum { OC_SEARCH_NEWEST = 0, OC_SEARCH_OLDEST = 1, OC_SEARCH_RELEVANCE = 2 };
typedef struct {
    oc_slice query;          /* free text for FTS; may be empty when filters carry it */
    uint16_t limit;
    uint64_t before_id;      /* */
    oc_slice from_name;      /* author, as typed; "" = any */
    oc_slice in_channel;     /* channel name, as typed; "" = any */
    uint8_t  has_mask;       /* OC_SQ_HAS_* */
    uint64_t after_ms, before_ms;   /* 0 = unbounded; resolved by the CLIENT, which
                                     * knows the user's timezone */
    uint8_t  sort;           /* OC_SEARCH_*; 0 = newest first */
    int64_t  cursor_rank;    /* relevance paging: the last row's rank */
    uint64_t channel_id;     /* one conversation, by id; 0 = no conversation scope.
                              * Since protocol 53 (REQ-080) */
} oc_search;
/* `action` 1: the message is an action and the snippet is cut from its action
 * text (REQ-058). */
/* `rank` the row's relevance (bm25 × 1,000,000; 0 unless sorted by relevance),
 * which the next page's cursor carries. */
/* A hit in a call's transcript (CALLS.md §1) has `call_id` and `line_id` set,
 * `message_id` 0, `channel_id` the call's chat, `author_id` the speaker and
 * `server_time` the moment it was said; a message's has both 0. */
typedef struct { uint64_t message_id; uint64_t channel_id; uint64_t author_id; uint64_t server_time; oc_slice snippet;
                 uint8_t action; int64_t rank; uint64_t call_id; uint64_t line_id; } oc_search_result_entry;
typedef struct { uint16_t count; const oc_search_result_entry *entries; uint8_t truncated; } oc_search_results;
typedef struct { uint64_t channel_id; uint64_t after_message_id; } oc_cursor;
typedef struct { uint16_t count; const oc_cursor *cursors; } oc_backfill_request;
/* Page backwards: the newest `limit` messages STRICTLY OLDER than
 * `before_message_id`. BACKFILL_REQUEST's cursor only points forward, so
 * scrolling into older history needed its own request rather than a new field
 * on an existing frame. `before_message_id` of 0 means "from the newest". */
typedef struct { uint64_t channel_id; uint64_t before_message_id; uint16_t limit; } oc_history_request;
/* Fetch-around (REQ-232, ARCH-96): `limit` total, split either side of the id.
 * Replies as a BACKFILL replay — same rows, same encoding, only the WHERE
 * differs, so nothing downstream needs a second code path. */
typedef struct { uint64_t channel_id; uint64_t message_id; uint16_t limit; } oc_history_around;
/* Jump to a date: FIND_AT_TIME asks for the message at `at_ms` in a conversation
 * (`parent_id` 0) or a thread. FOUND_AT_TIME answers with the first message at
 * or after it, `exact` 1; with the last before it, `exact` 0, when none is
 * later; `message_id` 0 when the conversation has none. The client then opens
 * it as a permalink does (HISTORY_AROUND). */
typedef struct { uint64_t channel_id, parent_id, at_ms; } oc_find_at_time;
typedef struct { uint64_t channel_id, parent_id, message_id, server_time; uint8_t exact; } oc_found_at_time;
typedef struct { uint64_t high_water; uint8_t more; } oc_backfill_done;
typedef struct { uint16_t code; uint8_t fatal; oc_slice context; oc_slice message; } oc_error;

/* --- Frame encoders ----------------------------------------------------- */
/*
 * Each writes a complete frame (header + payload) into `w`. Frozen handshake
 * frames force version 1; the rest take the negotiated `version`. Returns
 * OC_OK, OC_E_OVERFLOW (buffer too small), OC_E_TOO_LARGE (frame over the
 * limit), or OC_E_BODY_TOO_LARGE (body over OC_MAX_BODY_SIZE).
 */
oc_result oc_encode_hello(oc_wbuf *w, const oc_hello *m);
oc_result oc_encode_welcome(oc_wbuf *w, const oc_welcome *m);
oc_result oc_encode_reject(oc_wbuf *w, const oc_reject *m);
oc_result oc_encode_auth_challenge(oc_wbuf *w, uint16_t version, const oc_auth_challenge *m);
oc_result oc_encode_auth_begin(oc_wbuf *w, uint16_t version, const oc_auth_begin *m);
oc_result oc_encode_auth_redirect(oc_wbuf *w, uint16_t version, const oc_auth_redirect *m);
oc_result oc_encode_auth_device_begin(oc_wbuf *w, uint16_t version, const oc_auth_device_begin *m);
oc_result oc_encode_auth_device(oc_wbuf *w, uint16_t version, const oc_auth_device *m);
oc_result oc_encode_auth_device_poll(oc_wbuf *w, uint16_t version, const oc_auth_device_poll *m);
oc_result oc_encode_auth_device_token(oc_wbuf *w, uint16_t version, const oc_auth_device_token *m);
oc_result oc_encode_auth_continue(oc_wbuf *w, uint16_t version, const oc_auth_continue *m);
oc_result oc_encode_auth(oc_wbuf *w, uint16_t version, const oc_auth *m);
oc_result oc_encode_auth_ok(oc_wbuf *w, uint16_t version, const oc_auth_ok *m);
oc_result oc_encode_workspace_info(oc_wbuf *w, uint16_t version, const oc_workspace_info *m);
oc_result oc_encode_workspace_address(oc_wbuf *w, uint16_t version, const oc_workspace_address *m);
oc_result oc_encode_server_build(oc_wbuf *w, uint16_t version, const oc_server_build *m);
oc_result oc_encode_logout(oc_wbuf *w, uint16_t version, const oc_logout *m);
oc_result oc_encode_send(oc_wbuf *w, uint16_t version, const oc_send *m);
oc_result oc_encode_send_ack(oc_wbuf *w, uint16_t version, const oc_send_ack *m);
oc_result oc_encode_broadcast(oc_wbuf *w, uint16_t version, const oc_broadcast *m);
oc_result oc_encode_client_ack(oc_wbuf *w, uint16_t version, const oc_client_ack *m);
oc_result oc_encode_read_cursor(oc_wbuf *w, uint16_t version, const oc_read_cursor *m);
oc_result oc_encode_edit(oc_wbuf *w, uint16_t version, const oc_edit *m);
oc_result oc_encode_delete(oc_wbuf *w, uint16_t version, const oc_delete *m);
oc_result oc_encode_msg_edited(oc_wbuf *w, uint16_t version, const oc_msg_edited *m);
oc_result oc_encode_msg_deleted(oc_wbuf *w, uint16_t version, const oc_msg_deleted *m);
oc_result oc_encode_react(oc_wbuf *w, uint16_t version, const oc_react *m);
oc_result oc_encode_reaction_updated(oc_wbuf *w, uint16_t version, const oc_reaction_updated *m);
oc_result oc_encode_list_reactions(oc_wbuf *w, uint16_t version, const oc_list_reactions *m);
oc_result oc_encode_pin(oc_wbuf *w, uint16_t version, const oc_pin *m);
oc_result oc_encode_pin_updated(oc_wbuf *w, uint16_t version, const oc_pin_updated *m);
oc_result oc_encode_unfurl(oc_wbuf *w, uint16_t version, const oc_unfurl *m);
oc_result oc_encode_forward(oc_wbuf *w, uint16_t version, const oc_forward *m);
oc_result oc_encode_action(oc_wbuf *w, uint16_t version, const oc_action *m);
oc_result oc_encode_post_poll(oc_wbuf *w, uint16_t version, const oc_post_poll *m);
oc_result oc_encode_vote(oc_wbuf *w, uint16_t version, const oc_vote *m);
oc_result oc_encode_poll(oc_wbuf *w, uint16_t version, const oc_poll_msg *m);
oc_result oc_encode_list_poll_voters(oc_wbuf *w, uint16_t version, const oc_list_poll_voters *m);
oc_result oc_encode_edit_poll(oc_wbuf *w, uint16_t version, const oc_edit_poll *m);
oc_result oc_encode_todo_add(oc_wbuf *w, uint16_t version, const oc_todo_add *m);
oc_result oc_encode_todo_mark(oc_wbuf *w, uint16_t version, const oc_todo_mark *m);
oc_result oc_encode_todo_rename(oc_wbuf *w, uint16_t version, const oc_todo_rename *m);
oc_result oc_encode_todo(oc_wbuf *w, uint16_t version, const oc_todo_msg *m);
oc_result oc_encode_poll_voters(oc_wbuf *w, uint16_t version, uint64_t message_id,
                                const oc_poll_voter *voters, uint16_t count);
oc_result oc_encode_summarize(oc_wbuf *w, uint16_t version, const oc_summarize *m);
oc_result oc_encode_summary(oc_wbuf *w, uint16_t version, const oc_summary *m);
oc_result oc_encode_summary_queued(oc_wbuf *w, uint16_t version, const oc_summary_queued *m);
oc_result oc_encode_summary_req(oc_wbuf *w, uint16_t version, uint16_t type, const oc_summary_req *m);
oc_result oc_encode_summary_ready(oc_wbuf *w, uint16_t version, const oc_summary_ready *m);
oc_result oc_encode_summary_open(oc_wbuf *w, uint16_t version, const oc_summary_open *m);
oc_result oc_encode_summary_dismiss(oc_wbuf *w, uint16_t version, const oc_summary_dismiss *m);
oc_result oc_encode_attach_media_set(oc_wbuf *w, uint16_t version, const oc_attach_media_set *m);
oc_result oc_encode_attach_media_ok(oc_wbuf *w, uint16_t version, const oc_attach_media_ok *m);
oc_result oc_encode_list_pins(oc_wbuf *w, uint16_t version, const oc_list_pins *m);
oc_result oc_encode_pinned_msg(oc_wbuf *w, uint16_t version, const oc_pinned_msg *m);
oc_result oc_encode_pins(oc_wbuf *w, uint16_t version, const oc_pins *m);
oc_result oc_encode_list_members(oc_wbuf *w, uint16_t version, const oc_list_members *m);
oc_result oc_encode_member_entry(oc_wbuf *w, uint16_t version, const oc_member_entry *m);
oc_result oc_encode_members(oc_wbuf *w, uint16_t version, const oc_members *m);
oc_result oc_encode_list_files(oc_wbuf *w, uint16_t version, const oc_list_files *m);
oc_result oc_encode_file_entry(oc_wbuf *w, uint16_t version, const oc_file_entry *m);
oc_result oc_encode_files(oc_wbuf *w, uint16_t version, const oc_files *m);
oc_result oc_encode_reactions(oc_wbuf *w, uint16_t version, const oc_reactions *m);
oc_result oc_encode_send_reply(oc_wbuf *w, uint16_t version, const oc_send_reply *m);
oc_result oc_encode_thread_reply(oc_wbuf *w, uint16_t version, const oc_thread_reply *m);
oc_result oc_encode_list_thread(oc_wbuf *w, uint16_t version, const oc_list_thread *m);
oc_result oc_encode_thread(oc_wbuf *w, uint16_t version, const oc_thread *m);
oc_result oc_encode_thread_meta(oc_wbuf *w, uint16_t version, const oc_thread_meta *m);
oc_result oc_encode_create_channel(oc_wbuf *w, uint16_t version, const oc_create_channel *m);
oc_result oc_encode_update_channel(oc_wbuf *w, uint16_t version, const oc_update_channel *m);
oc_result oc_encode_save_item(oc_wbuf *w, uint16_t version, const oc_save_item *m);
oc_result oc_encode_saved_updated(oc_wbuf *w, uint16_t version, const oc_saved_updated *m);
oc_result oc_encode_list_saved(oc_wbuf *w, uint16_t version);
oc_result oc_encode_saved_msg(oc_wbuf *w, uint16_t version, const oc_saved_msg *m);
oc_result oc_encode_saved(oc_wbuf *w, uint16_t version, const oc_saved *m);
oc_result oc_encode_set_collapsed(oc_wbuf *w, uint16_t version, const oc_set_collapsed *m);
oc_result oc_encode_set_profile_field(oc_wbuf *w, uint16_t version, const oc_set_profile_field *m);
oc_result oc_decode_set_profile_field(oc_rbuf *p, oc_set_profile_field *m);
oc_result oc_encode_profile_fields(oc_wbuf *w, uint16_t version, const oc_profile_fields *m);
/* Into `out`, which holds OC_MAX_PROFILE_FIELDS; more is refused. */
oc_result oc_decode_profile_fields(oc_rbuf *p, oc_profile_field *out, uint8_t *out_n);
oc_result oc_encode_set_profile_field_value(oc_wbuf *w, uint16_t version, const oc_profile_field_value *m);
oc_result oc_decode_set_profile_field_value(oc_rbuf *p, oc_profile_field_value *m);
oc_result oc_encode_set_out_of_office(oc_wbuf *w, uint16_t version, const oc_set_out_of_office *m);
oc_result oc_decode_set_out_of_office(oc_rbuf *p, oc_set_out_of_office *m);
oc_result oc_encode_collapsed_updated(oc_wbuf *w, uint16_t version, const oc_set_collapsed *m);
oc_result oc_encode_list_activity(oc_wbuf *w, uint16_t version, uint8_t filter);
oc_result oc_decode_list_activity(oc_rbuf *p, uint8_t *filter);
oc_result oc_encode_activity_entry(oc_wbuf *w, uint16_t version, const oc_activity_entry *m);
oc_result oc_encode_activity(oc_wbuf *w, uint16_t version, const oc_activity *m);
oc_result oc_encode_channel_info(oc_wbuf *w, uint16_t version, const oc_channel_info *m);
oc_result oc_encode_channel_add_manager(oc_wbuf *w, uint16_t version, const oc_channel_member_op *m);
oc_result oc_encode_channel_remove_manager(oc_wbuf *w, uint16_t version, const oc_channel_member_op *m);
oc_result oc_decode_channel_manager_op(oc_rbuf *p, oc_channel_member_op *m);   /* both frames */
oc_result oc_encode_mention_unresolved(oc_wbuf *w, uint16_t version, const oc_mention_unresolved *m);
oc_result oc_encode_list_channels(oc_wbuf *w, uint16_t version);
/* Bodyless request for the storage report (REQ-214); owner/admin only. */
oc_result oc_encode_storage_status_req(oc_wbuf *w, uint16_t version);
oc_result oc_encode_deactivate_self(oc_wbuf *w, uint16_t version);
oc_result oc_encode_channel_list(oc_wbuf *w, uint16_t version, const oc_channel_list *m);
oc_result oc_encode_join_channel(oc_wbuf *w, uint16_t version, const oc_channel_ref *m);
oc_result oc_encode_leave_channel(oc_wbuf *w, uint16_t version, const oc_channel_ref *m);
oc_result oc_encode_invite_to_channel(oc_wbuf *w, uint16_t version, const oc_channel_member_op *m);
oc_result oc_encode_remove_from_channel(oc_wbuf *w, uint16_t version, const oc_channel_member_op *m);
oc_result oc_encode_open_dm(oc_wbuf *w, uint16_t version, const oc_open_dm *m);
oc_result oc_encode_create_webhook(oc_wbuf *w, uint16_t version, const oc_create_webhook *m);
oc_result oc_encode_webhook_info(oc_wbuf *w, uint16_t version, const oc_webhook_info *m);
oc_result oc_encode_list_webhooks(oc_wbuf *w, uint16_t version, const oc_list_webhooks *m);
oc_result oc_encode_webhook_list(oc_wbuf *w, uint16_t version, const oc_webhook_list *m);
oc_result oc_encode_delete_webhook(oc_wbuf *w, uint16_t version, const oc_delete_webhook *m);
oc_result oc_encode_set_webhook_state(oc_wbuf *w, uint16_t version, const oc_set_webhook_state *m);
oc_result oc_encode_rotate_webhook(oc_wbuf *w, uint16_t version, const oc_rotate_webhook *m);
oc_result oc_encode_set_notify_default(oc_wbuf *w, uint16_t version, const oc_set_notify_default *m);
oc_result oc_encode_set_avatar(oc_wbuf *w, uint16_t version, const oc_set_avatar *m);
oc_result oc_encode_open_group_dm(oc_wbuf *w, uint16_t version, const oc_open_group_dm *m);
oc_result oc_encode_list_groups(oc_wbuf *w, uint16_t version);
oc_result oc_encode_create_group(oc_wbuf *w, uint16_t version, const oc_create_group *m);
oc_result oc_encode_update_group(oc_wbuf *w, uint16_t version, const oc_update_group *m);
oc_result oc_encode_delete_group(oc_wbuf *w, uint16_t version, const oc_group_ref *m);
/* `type` is OC_MSG_GROUP_ADD_MEMBERS or OC_MSG_GROUP_REMOVE_MEMBERS. */
oc_result oc_encode_group_members_op(oc_wbuf *w, uint16_t version, uint16_t type, const oc_group_members_op *m);
oc_result oc_encode_group_info(oc_wbuf *w, uint16_t version, const oc_group_info *m);
oc_result oc_encode_group_deleted(oc_wbuf *w, uint16_t version, const oc_group_ref *m);
oc_result oc_encode_groups_end(oc_wbuf *w, uint16_t version, const oc_groups_end *m);
/* `type` is OC_MSG_CHANNEL_ADD_GROUP or OC_MSG_CHANNEL_REMOVE_GROUP. */
oc_result oc_encode_channel_group_op(oc_wbuf *w, uint16_t version, uint16_t type, const oc_channel_group_op *m);
oc_result oc_encode_channel_groups(oc_wbuf *w, uint16_t version, const oc_channel_groups *m);
oc_result oc_encode_channel_via_group(oc_wbuf *w, uint16_t version, const oc_channel_via_group *m);
oc_result oc_encode_mention_unresolved_more(oc_wbuf *w, uint16_t version, const oc_mention_unresolved_more *m);
oc_result oc_encode_alerts_summary(oc_wbuf *w, uint16_t version, const oc_alerts_summary *m);
oc_result oc_encode_restore(oc_wbuf *w, uint16_t version, const oc_restore *m);
/* MSG_RESTORED: a BROADCAST under its own type; read with oc_decode_broadcast. */
oc_result oc_encode_msg_restored(oc_wbuf *w, uint16_t version, const oc_broadcast *m);
oc_result oc_encode_alerts_list(oc_wbuf *w, uint16_t version);
oc_result oc_encode_alerts(oc_wbuf *w, uint16_t version, const oc_alerts *m);
oc_result oc_encode_alert_ack(oc_wbuf *w, uint16_t version, const oc_alert_ack *m);
oc_result oc_encode_add_emoji(oc_wbuf *w, uint16_t version, const oc_add_emoji *m);
oc_result oc_encode_delete_emoji(oc_wbuf *w, uint16_t version, const oc_delete_emoji *m);
oc_result oc_encode_rename_emoji(oc_wbuf *w, uint16_t version, const oc_rename_emoji *m);
oc_result oc_decode_rename_emoji(oc_rbuf *p, oc_rename_emoji *m);
oc_result oc_encode_list_emoji(oc_wbuf *w, uint16_t version);
oc_result oc_encode_emoji_list(oc_wbuf *w, uint16_t version, const oc_emoji_list *m);
oc_result oc_decode_set_notify_default(oc_rbuf *p, oc_set_notify_default *m);
oc_result oc_decode_set_avatar(oc_rbuf *p, oc_set_avatar *m);
oc_result oc_decode_open_group_dm(oc_rbuf *p, oc_open_group_dm *m);
oc_result oc_decode_list_groups(oc_rbuf *p);
oc_result oc_decode_create_group(oc_rbuf *p, oc_create_group *m);
oc_result oc_decode_update_group(oc_rbuf *p, oc_update_group *m);
oc_result oc_decode_group_ref(oc_rbuf *p, oc_group_ref *m);
oc_result oc_decode_group_members_op(oc_rbuf *p, oc_group_members_op *m);
/* `members` receives up to `cap` ids; more than `cap` is malformed. */
oc_result oc_decode_group_info(oc_rbuf *p, oc_group_info *m, uint64_t *members, uint16_t cap);
oc_result oc_decode_groups_end(oc_rbuf *p, oc_groups_end *m);
oc_result oc_decode_channel_group_op(oc_rbuf *p, oc_channel_group_op *m);
oc_result oc_decode_channel_groups(oc_rbuf *p, oc_channel_groups *m, uint64_t *group_ids, uint16_t cap);
/* `user_ids` receives up to `cap`; more is malformed. */
oc_result oc_decode_channel_via_group(oc_rbuf *p, oc_channel_via_group *m, uint64_t *user_ids, uint16_t cap);
oc_result oc_decode_mention_unresolved_more(oc_rbuf *p, oc_mention_unresolved_more *m);
oc_result oc_decode_alerts_summary(oc_rbuf *p, oc_alerts_summary *m);
oc_result oc_decode_restore(oc_rbuf *p, oc_restore *m);
/* Into `out` (room for `cap`); the slices point into the frame. */
oc_result oc_decode_alerts(oc_rbuf *p, oc_alerts *m, oc_alert *out, uint16_t cap);
oc_result oc_decode_alert_ack(oc_rbuf *p, oc_alert_ack *m);
oc_result oc_decode_add_emoji(oc_rbuf *p, oc_add_emoji *m);
oc_result oc_decode_delete_emoji(oc_rbuf *p, oc_delete_emoji *m);
oc_result oc_decode_list_emoji(oc_rbuf *p);
oc_result oc_decode_emoji_list(oc_rbuf *p, oc_emoji_entry *entries, uint16_t cap, uint16_t *out_count);
oc_result oc_encode_list_sessions(oc_wbuf *w, uint16_t version);

/* MARK_ALL_READ carries no body, so there is nothing to decode: the frame's
 * presence is the whole message and the header already said who sent it. */
oc_result oc_encode_mark_all_read(oc_wbuf *w, uint16_t version);

/* A channel's description (REQ-034). `description` is empty when there is none;
 * the daemon never sends more than OC_MAX_DESCRIPTION bytes of it. */
typedef struct { uint64_t channel_id; } oc_get_channel_description;
typedef struct { uint64_t channel_id; oc_slice description; } oc_channel_description;
oc_result oc_encode_get_channel_description(oc_wbuf *w, uint16_t version,
                                            const oc_get_channel_description *m);
oc_result oc_decode_get_channel_description(oc_rbuf *r, oc_get_channel_description *m);
oc_result oc_encode_channel_description(oc_wbuf *w, uint16_t version,
                                        const oc_channel_description *m);
oc_result oc_decode_channel_description(oc_rbuf *r, oc_channel_description *m);
oc_result oc_encode_session_list(oc_wbuf *w, uint16_t version, const oc_session_list *m);
oc_result oc_decode_session_list(oc_rbuf *p, oc_session_entry *entries, uint16_t cap,
                                 uint16_t *out_count);
oc_result oc_encode_list_file_channels(oc_wbuf *w, uint16_t version);
oc_result oc_encode_file_channels(oc_wbuf *w, uint16_t version, const oc_file_channels *m);
oc_result oc_decode_file_channels(oc_rbuf *p, oc_file_channel_entry *entries, uint16_t cap,
                                  uint16_t *out_count);
oc_result oc_encode_set_status(oc_wbuf *w, uint16_t version, const oc_set_status *m);
oc_result oc_encode_set_profile(oc_wbuf *w, uint16_t version, const oc_set_profile *m);
oc_result oc_encode_profile_info(oc_wbuf *w, uint16_t version, const oc_profile_info *m);
oc_result oc_encode_set_mute(oc_wbuf *w, uint16_t version, const oc_set_mute *m);
oc_result oc_encode_set_read_cursor(oc_wbuf *w, uint16_t version, const oc_set_read_cursor *m);
oc_result oc_encode_list_invites(oc_wbuf *w, uint16_t version);
oc_result oc_encode_invite_list(oc_wbuf *w, uint16_t version, const oc_invite_list *m);
oc_result oc_encode_revoke_invite(oc_wbuf *w, uint16_t version, const oc_revoke_invite *m);
oc_result oc_encode_invite_revoked(oc_wbuf *w, uint16_t version, const oc_revoke_invite *m);
oc_result oc_encode_webhook_deleted(oc_wbuf *w, uint16_t version, const oc_webhook_deleted *m);
oc_result oc_encode_set_presence(oc_wbuf *w, uint16_t version, const oc_set_presence *m);
oc_result oc_encode_presence_update(oc_wbuf *w, uint16_t version, const oc_presence_update *m);
oc_result oc_encode_typing(oc_wbuf *w, uint16_t version, const oc_typing *m);
oc_result oc_encode_typing_update(oc_wbuf *w, uint16_t version, const oc_typing_update *m);
oc_result oc_encode_set_notify_pref(oc_wbuf *w, uint16_t version, const oc_set_notify_pref *m);
oc_result oc_encode_set_tz_offset(oc_wbuf *w, uint16_t version, const oc_set_tz_offset *m);
oc_result oc_encode_set_snooze(oc_wbuf *w, uint16_t version, const oc_set_snooze *m);
oc_result oc_encode_snooze(oc_wbuf *w, uint16_t version, const oc_snooze *m);
oc_result oc_encode_set_schedule(oc_wbuf *w, uint16_t version, const oc_schedule *m);
oc_result oc_encode_schedule(oc_wbuf *w, uint16_t version, const oc_schedule *m);
oc_result oc_encode_set_keywords(oc_wbuf *w, uint16_t version, const oc_set_keywords *m);
oc_result oc_encode_set_priority(oc_wbuf *w, uint16_t version, const oc_set_priority *m);
oc_result oc_encode_set_user_mute(oc_wbuf *w, uint16_t version, const oc_set_user_mute *m);
oc_result oc_decode_set_user_mute(oc_rbuf *r, oc_set_user_mute *m);
oc_result oc_encode_muted_users(oc_wbuf *w, uint16_t version, const oc_muted_users *m);
/* Into `ids`, which holds OC_MAX_MUTED_USERS; a frame with more is refused. */
oc_result oc_decode_muted_users(oc_rbuf *r, uint64_t *ids, uint16_t *out_n);
oc_result oc_encode_set_block(oc_wbuf *w, uint16_t version, const oc_set_block *m);
oc_result oc_decode_set_block(oc_rbuf *r, oc_set_block *m);
oc_result oc_encode_blocks(oc_wbuf *w, uint16_t version, const oc_blocks *m);
/* Into `ids`, which holds OC_MAX_BLOCKS; more is refused. */
oc_result oc_decode_blocks(oc_rbuf *r, uint8_t *dm_privacy, uint64_t *ids, uint16_t *out_n);
oc_result oc_encode_list_blocks(oc_wbuf *w, uint16_t version);
oc_result oc_encode_block_list(oc_wbuf *w, uint16_t version, const oc_block_list *m);
/* Into `out`, which holds OC_BLOCK_LIST_MAX; more is refused. */
oc_result oc_decode_block_list(oc_rbuf *r, oc_block_entry *out, uint16_t *out_n);
oc_result oc_encode_set_dm_privacy(oc_wbuf *w, uint16_t version, uint8_t value);
oc_result oc_decode_set_dm_privacy(oc_rbuf *r, uint8_t *value);
oc_result oc_encode_alert_prefs(oc_wbuf *w, uint16_t version, const oc_alert_prefs *m);
oc_result oc_encode_list_threads(oc_wbuf *w, uint16_t version, const oc_list_threads *m);
oc_result oc_encode_thread_summary(oc_wbuf *w, uint16_t version, const oc_thread_summary *m);
oc_result oc_encode_threads(oc_wbuf *w, uint16_t version, const oc_threads *m);
oc_result oc_encode_set_thread_follow(oc_wbuf *w, uint16_t version, const oc_set_thread_follow *m);
oc_result oc_encode_set_channel_thread_follow(oc_wbuf *w, uint16_t version, const oc_set_channel_thread_follow *m);
oc_result oc_encode_mark_thread_read(oc_wbuf *w, uint16_t version, const oc_mark_thread_read *m);
oc_result oc_encode_register_device_token(oc_wbuf *w, uint16_t version, const oc_register_device_token *m);
oc_result oc_encode_unregister_device_token(oc_wbuf *w, uint16_t version, oc_slice token);
oc_result oc_encode_device_token_ack(oc_wbuf *w, uint16_t version, const oc_device_token_ack *m);
oc_result oc_encode_list_notify_prefs(oc_wbuf *w, uint16_t version);
oc_result oc_encode_notify_prefs(oc_wbuf *w, uint16_t version, const oc_notify_prefs *m);
oc_result oc_encode_schedule_message(oc_wbuf *w, uint16_t version, const oc_schedule_message *m);
oc_result oc_encode_list_scheduled(oc_wbuf *w, uint16_t version);
oc_result oc_encode_cancel_scheduled(oc_wbuf *w, uint16_t version, const oc_cancel_scheduled *m);
oc_result oc_encode_update_scheduled(oc_wbuf *w, uint16_t version, const oc_update_scheduled *m);
oc_result oc_encode_scheduled(oc_wbuf *w, uint16_t version, const oc_scheduled *m);
oc_result oc_encode_scheduled_list(oc_wbuf *w, uint16_t version, const oc_scheduled_list *m);
oc_result oc_encode_set_draft(oc_wbuf *w, uint16_t version, const oc_set_draft *m);
oc_result oc_encode_list_drafts(oc_wbuf *w, uint16_t version);
oc_result oc_encode_draft(oc_wbuf *w, uint16_t version, const oc_draft *m);
oc_result oc_encode_drafts(oc_wbuf *w, uint16_t version, const oc_drafts *m);
oc_result oc_encode_set_client_setting(oc_wbuf *w, uint16_t version, const oc_set_client_setting *m);
oc_result oc_encode_list_client_settings(oc_wbuf *w, uint16_t version, const oc_list_client_settings *m);
oc_result oc_encode_audit_query(oc_wbuf *w, uint16_t ver, const oc_audit_query *m);
oc_result oc_decode_audit_query(oc_rbuf *r, oc_audit_query *m);
oc_result oc_encode_audit_page(oc_wbuf *w, uint16_t ver, const oc_audit_page *m);
/* Decodes into `out` (caller-provided, `cap` entries); slices point into `r`. */
oc_result oc_decode_audit_page(oc_rbuf *r, oc_audit_entry *out, uint16_t cap, uint16_t *n);

oc_result oc_encode_storage_status(oc_wbuf *w, uint16_t ver, const oc_storage_status *m);
oc_result oc_decode_storage_status(oc_rbuf *r, oc_storage_status *m);
oc_result oc_encode_usage_req(oc_wbuf *w, uint16_t ver, const oc_usage_req *m);
oc_result oc_decode_usage_req(oc_rbuf *r, oc_usage_req *m);
oc_result oc_encode_usage(oc_wbuf *w, uint16_t ver, const oc_usage *m);
/* Into the caller's arrays, which hold OC_USAGE_MAX_DAYS, OC_USAGE_MAX_WEEKS and
 * OC_USAGE_TOP_CHANNELS entries; a frame claiming more is refused. */
oc_result oc_decode_usage(oc_rbuf *r, oc_usage *m, oc_usage_day *days, oc_usage_week *weeks,
                          oc_usage_channel *channels);

oc_result oc_encode_client_settings(oc_wbuf *w, uint16_t version, const oc_client_settings *m);
oc_result oc_encode_call_start(oc_wbuf *w, uint16_t version, const oc_call_start *m);
oc_result oc_encode_call_join(oc_wbuf *w, uint16_t version, const oc_call_join *m);
oc_result oc_encode_call_subject(oc_wbuf *w, uint16_t version, const oc_call_subject *m);
oc_result oc_encode_call_history(oc_wbuf *w, uint16_t version, const oc_call_history *m);
oc_result oc_encode_call_record(oc_wbuf *w, uint16_t version, const oc_call_record *m);
oc_result oc_encode_call_history_page(oc_wbuf *w, uint16_t version, const oc_call_history_page *m);
oc_result oc_encode_call_detail(oc_wbuf *w, uint16_t version, const oc_call_detail *m);
oc_result oc_encode_call_page(oc_wbuf *w, uint16_t version, const oc_call_page *m);
oc_result oc_encode_call_delete(oc_wbuf *w, uint16_t version, uint16_t type, const oc_call_delete *m);
oc_result oc_encode_call_leave(oc_wbuf *w, uint16_t version, const oc_call_leave *m);
oc_result oc_encode_call_joined(oc_wbuf *w, uint16_t version, const oc_call_joined *m);
oc_result oc_encode_call_roster(oc_wbuf *w, uint16_t version, const oc_call_roster *m);
oc_result oc_encode_call_invite(oc_wbuf *w, uint16_t version, const oc_call_invite *m);
oc_result oc_encode_call_decline(oc_wbuf *w, uint16_t version, const oc_call_decline *m);
oc_result oc_encode_call_end(oc_wbuf *w, uint16_t version, const oc_call_end *m);
oc_result oc_encode_call_state(oc_wbuf *w, uint16_t version, const oc_call_state *m);
oc_result oc_encode_call_key(oc_wbuf *w, uint16_t version, const oc_call_key *m);
oc_result oc_encode_call_key_for(oc_wbuf *w, uint16_t version, const oc_call_key_for *m);
oc_result oc_encode_pdm_open(oc_wbuf *w, uint16_t version, const oc_pdm_open *m);
oc_result oc_encode_pdm_opened(oc_wbuf *w, uint16_t version, const oc_pdm_opened *m);
oc_result oc_encode_pdm_invite(oc_wbuf *w, uint16_t version, const oc_pdm_invite *m);
/* `type` is OC_MSG_PDM_HS or OC_MSG_PDM_HS_FOR: one layout, two directions. */
oc_result oc_encode_pdm_hs(oc_wbuf *w, uint16_t version, uint16_t type, const oc_pdm_hs *m);
/* `type` is OC_MSG_PDM_SEND or OC_MSG_PDM_MSG. */
oc_result oc_encode_pdm_msg(oc_wbuf *w, uint16_t version, uint16_t type, const oc_pdm_msg *m);
oc_result oc_encode_pdm_end(oc_wbuf *w, uint16_t version, const oc_pdm_end *m);
oc_result oc_encode_call_share(oc_wbuf *w, uint16_t version, const oc_call_share *m);
oc_result oc_encode_call_media_up(oc_wbuf *w, uint16_t version, const oc_call_media_pkt *m);
oc_result oc_encode_call_media_down(oc_wbuf *w, uint16_t version, const oc_call_media_pkt *m);
oc_result oc_encode_call_camera(oc_wbuf *w, uint16_t version, const oc_call_camera *m);
oc_result oc_encode_call_video_sub(oc_wbuf *w, uint16_t version, const oc_call_video_sub *m);
oc_result oc_encode_upload_begin(oc_wbuf *w, uint16_t version, const oc_upload_begin *m);
oc_result oc_encode_upload_ready(oc_wbuf *w, uint16_t version, const oc_upload_ready *m);
oc_result oc_encode_upload_chunk(oc_wbuf *w, uint16_t version, const oc_upload_chunk *m);
oc_result oc_encode_upload_ack(oc_wbuf *w, uint16_t version, const oc_upload_ack *m);
oc_result oc_encode_upload_end(oc_wbuf *w, uint16_t version, const oc_upload_end *m);
oc_result oc_encode_upload_ok(oc_wbuf *w, uint16_t version, const oc_upload_ok *m);
oc_result oc_encode_tts_info(oc_wbuf *w, uint16_t version, const oc_tts_info *m);
oc_result oc_encode_audio_get(oc_wbuf *w, uint16_t version, const oc_audio_get *m);
oc_result oc_encode_audio_info(oc_wbuf *w, uint16_t version, const oc_audio_info *m);
oc_result oc_encode_audio_chunk(oc_wbuf *w, uint16_t version, const oc_audio_chunk *m);
oc_result oc_encode_audio_end(oc_wbuf *w, uint16_t version, const oc_audio_end *m);
oc_result oc_encode_export_get(oc_wbuf *w, uint16_t version, const oc_export_get *m);
oc_result oc_encode_preview_begin(oc_wbuf *w, uint16_t version, const oc_preview_begin *m);
oc_result oc_encode_preview_info(oc_wbuf *w, uint16_t version, const oc_preview_info *m);
oc_result oc_encode_preview_chunk(oc_wbuf *w, uint16_t version, const oc_preview_chunk *m);
oc_result oc_encode_preview_end(oc_wbuf *w, uint16_t version, const oc_preview_end *m);
oc_result oc_encode_create_agent(oc_wbuf *w, uint16_t version, const oc_create_agent *m);
oc_result oc_encode_agent_token(oc_wbuf *w, uint16_t version, const oc_agent_token *m);
oc_result oc_encode_remove_agent(oc_wbuf *w, uint16_t version, const oc_remove_agent *m);
oc_result oc_encode_mint_agent_token(oc_wbuf *w, uint16_t version, const oc_mint_agent_token *m);
oc_result oc_encode_list_agent_tokens(oc_wbuf *w, uint16_t version, const oc_list_agent_tokens *m);
oc_result oc_encode_agent_token_list(oc_wbuf *w, uint16_t version, const oc_agent_token_list *m);
oc_result oc_encode_revoke_agent_token(oc_wbuf *w, uint16_t version, const oc_revoke_agent_token *m);
oc_result oc_encode_connection_code(oc_wbuf *w, uint16_t version, const oc_connection_code *m);
oc_result oc_encode_connection_request(oc_wbuf *w, uint16_t version, const oc_connection_request *m);
oc_result oc_encode_connection_decide(oc_wbuf *w, uint16_t version, const oc_connection_decide *m);
oc_result oc_encode_connection_decided(oc_wbuf *w, uint16_t version, const oc_connection_decided *m);
oc_result oc_encode_list_connections(oc_wbuf *w, uint16_t version, const oc_list_connections *m);
oc_result oc_encode_connection_list(oc_wbuf *w, uint16_t version, const oc_connection_list *m);
oc_result oc_encode_revoke_connection(oc_wbuf *w, uint16_t version, const oc_revoke_connection *m);
oc_result oc_encode_create_outgoing_webhook(oc_wbuf *w, uint16_t version, const oc_create_outgoing_webhook *m);
oc_result oc_encode_outgoing_webhook_secret(oc_wbuf *w, uint16_t version, const oc_outgoing_webhook_secret *m);
oc_result oc_encode_release_notes_get(oc_wbuf *w, uint16_t version, const oc_release_notes_get *m);
oc_result oc_encode_sync(oc_wbuf *w, uint16_t version, const oc_sync *m);
oc_result oc_encode_sync_done(oc_wbuf *w, uint16_t version, const oc_sync *m);
oc_result oc_encode_release_notes(oc_wbuf *w, uint16_t version, const oc_release_notes *m);
oc_result oc_encode_list_outgoing_webhooks(oc_wbuf *w, uint16_t version);
oc_result oc_encode_outgoing_webhook_list(oc_wbuf *w, uint16_t version, const oc_outgoing_webhook_list *m);
oc_result oc_encode_set_outgoing_webhook(oc_wbuf *w, uint16_t version, const oc_set_outgoing_webhook *m);
oc_result oc_encode_delete_outgoing_webhook(oc_wbuf *w, uint16_t version, const oc_delete_outgoing_webhook *m);
oc_result oc_encode_export_info(oc_wbuf *w, uint16_t version, const oc_export_info *m);
oc_result oc_encode_export_chunk(oc_wbuf *w, uint16_t version, const oc_export_chunk *m);
oc_result oc_encode_export_end(oc_wbuf *w, uint16_t version, const oc_export_end *m);
oc_result oc_encode_capabilities(oc_wbuf *w, uint16_t version, const oc_capabilities *m);
oc_result oc_encode_workspace_settings(oc_wbuf *w, uint16_t version, const oc_workspace_settings *m);
oc_result oc_encode_read_receipts(oc_wbuf *w, uint16_t version, const oc_read_receipts *m);
oc_result oc_encode_voice_preview_get(oc_wbuf *w, uint16_t version, const oc_voice_preview_get *m);
oc_result oc_encode_stt_info(oc_wbuf *w, uint16_t version, const oc_stt_info *m);
oc_result oc_encode_stt_begin(oc_wbuf *w, uint16_t version, const oc_stt_begin *m);
oc_result oc_encode_stt_chunk(oc_wbuf *w, uint16_t version, const oc_stt_chunk *m);
oc_result oc_encode_stt_end(oc_wbuf *w, uint16_t version, const oc_stt_end *m);
oc_result oc_encode_stt_text(oc_wbuf *w, uint16_t version, const oc_stt_text *m);
oc_result oc_encode_download_begin(oc_wbuf *w, uint16_t version, const oc_download_begin *m);
oc_result oc_encode_download_info(oc_wbuf *w, uint16_t version, const oc_download_info *m);
oc_result oc_encode_download_chunk(oc_wbuf *w, uint16_t version, const oc_download_chunk *m);
oc_result oc_encode_download_end(oc_wbuf *w, uint16_t version, const oc_download_end *m);
oc_result oc_encode_transfer_cancel(oc_wbuf *w, uint16_t version, const oc_transfer_cancel *m);
oc_result oc_encode_list_users(oc_wbuf *w, uint16_t version);
oc_result oc_encode_user_list(oc_wbuf *w, uint16_t version, const oc_user_list *m);
oc_result oc_encode_set_role(oc_wbuf *w, uint16_t version, const oc_set_role *m);
oc_result oc_encode_invite_user(oc_wbuf *w, uint16_t version, const oc_invite_user *m);
oc_result oc_encode_remove_user(oc_wbuf *w, uint16_t version, const oc_remove_user *m);
oc_result oc_encode_reset_credential(oc_wbuf *w, uint16_t version, const oc_reset_credential *m);
oc_result oc_encode_credential_reset(oc_wbuf *w, uint16_t version, const oc_credential_reset *m);
oc_result oc_encode_enable_user(oc_wbuf *w, uint16_t version, const oc_enable_user *m);
oc_result oc_encode_get_profile(oc_wbuf *w, uint16_t version, const oc_get_profile *m);
oc_result oc_encode_revoke_session(oc_wbuf *w, uint16_t version, const oc_revoke_session *m);
oc_result oc_encode_set_email(oc_wbuf *w, uint16_t version, const oc_set_email *m);
oc_result oc_encode_user_updated(oc_wbuf *w, uint16_t version, const oc_user_updated *m);
oc_result oc_encode_invite_created(oc_wbuf *w, uint16_t version, const oc_invite_created *m);
oc_result oc_encode_set_display_name(oc_wbuf *w, uint16_t version, const oc_set_display_name *m);
oc_result oc_encode_profile_updated(oc_wbuf *w, uint16_t version, const oc_profile_updated *m);
oc_result oc_encode_search(oc_wbuf *w, uint16_t version, const oc_search *m);
oc_result oc_encode_search_results(oc_wbuf *w, uint16_t version, const oc_search_results *m);
oc_result oc_encode_backfill_request(oc_wbuf *w, uint16_t version, const oc_backfill_request *m);
oc_result oc_encode_history_request(oc_wbuf *w, uint16_t version, const oc_history_request *m);
oc_result oc_encode_history_around(oc_wbuf *w, uint16_t version, const oc_history_around *m);
oc_result oc_encode_find_at_time(oc_wbuf *w, uint16_t version, const oc_find_at_time *m);
oc_result oc_encode_found_at_time(oc_wbuf *w, uint16_t version, const oc_found_at_time *m);
oc_result oc_encode_backfill_done(oc_wbuf *w, uint16_t version, const oc_backfill_done *m);
oc_result oc_encode_error(oc_wbuf *w, uint16_t version, const oc_error *m);

/* --- Frame decoders ----------------------------------------------------- */
/*
 * Each reads a payload (positioned by oc_parse_frame) into the out struct.
 * Returns OC_OK or OC_E_MALFORMED (payload underflow / trailing-length
 * mismatch). Backfill-request decode copies up to `cap` cursors into `cursors`
 * and reports the wire count in `*out_count` (which may exceed `cap`, meaning
 * the caller's array was too small).
 */
oc_result oc_decode_hello(oc_rbuf *p, oc_hello *m);
oc_result oc_decode_welcome(oc_rbuf *p, oc_welcome *m);
oc_result oc_decode_reject(oc_rbuf *p, oc_reject *m);
oc_result oc_decode_auth_challenge(oc_rbuf *p, oc_auth_challenge *m);
oc_result oc_decode_auth_begin(oc_rbuf *p, oc_auth_begin *m);
oc_result oc_decode_auth_redirect(oc_rbuf *p, oc_auth_redirect *m);
oc_result oc_decode_auth_device_begin(oc_rbuf *p, oc_auth_device_begin *m);
oc_result oc_decode_auth_device(oc_rbuf *p, oc_auth_device *m);
oc_result oc_decode_auth_device_poll(oc_rbuf *p, oc_auth_device_poll *m);
oc_result oc_decode_auth_device_token(oc_rbuf *p, oc_auth_device_token *m);
oc_result oc_decode_auth_continue(oc_rbuf *p, oc_auth_continue *m);
oc_result oc_decode_auth(oc_rbuf *p, oc_auth *m);
oc_result oc_decode_auth_ok(oc_rbuf *p, oc_auth_ok *m);
oc_result oc_decode_workspace_info(oc_rbuf *p, oc_workspace_info *m);
oc_result oc_decode_workspace_address(oc_rbuf *p, oc_workspace_address *m);
oc_result oc_decode_server_build(oc_rbuf *p, oc_server_build *m);
oc_result oc_decode_logout(oc_rbuf *p, oc_logout *m);
oc_result oc_decode_send(oc_rbuf *p, oc_send *m);
oc_result oc_decode_send_ack(oc_rbuf *p, oc_send_ack *m);
oc_result oc_decode_broadcast(oc_rbuf *p, oc_broadcast *m);
oc_result oc_decode_client_ack(oc_rbuf *p, oc_client_ack *m);
oc_result oc_decode_read_cursor(oc_rbuf *p, oc_read_cursor *m);
oc_result oc_decode_edit(oc_rbuf *p, oc_edit *m);
oc_result oc_decode_delete(oc_rbuf *p, oc_delete *m);
oc_result oc_decode_msg_edited(oc_rbuf *p, oc_msg_edited *m);
oc_result oc_decode_msg_deleted(oc_rbuf *p, oc_msg_deleted *m);
oc_result oc_decode_react(oc_rbuf *p, oc_react *m);
oc_result oc_decode_reaction_updated(oc_rbuf *p, oc_reaction_updated *m);
oc_result oc_decode_list_reactions(oc_rbuf *p, oc_list_reactions *m);
oc_result oc_decode_pin(oc_rbuf *p, oc_pin *m);
oc_result oc_encode_move_message(oc_wbuf *w, uint16_t version, const oc_move_message *m);
oc_result oc_decode_move_message(oc_rbuf *p, oc_move_message *m);
oc_result oc_encode_message_moved(oc_wbuf *w, uint16_t version, const oc_message_moved *m);
oc_result oc_decode_message_moved(oc_rbuf *p, oc_message_moved *m);
oc_result oc_decode_pin_updated(oc_rbuf *p, oc_pin_updated *m);
oc_result oc_decode_unfurl(oc_rbuf *p, oc_unfurl *m);
oc_result oc_decode_forward(oc_rbuf *p, oc_forward *m);
oc_result oc_decode_action(oc_rbuf *p, oc_action *m);
oc_result oc_decode_post_poll(oc_rbuf *p, oc_post_poll *m);
oc_result oc_decode_vote(oc_rbuf *p, oc_vote *m);
oc_result oc_decode_poll(oc_rbuf *p, oc_poll_msg *m);
oc_result oc_decode_list_poll_voters(oc_rbuf *p, oc_list_poll_voters *m);
oc_result oc_decode_edit_poll(oc_rbuf *p, oc_edit_poll *m);
oc_result oc_decode_todo_add(oc_rbuf *p, oc_todo_add *m);
oc_result oc_decode_todo_mark(oc_rbuf *p, oc_todo_mark *m);
oc_result oc_decode_todo_rename(oc_rbuf *p, oc_todo_rename *m);
oc_result oc_decode_todo(oc_rbuf *p, oc_todo_msg *m);
/* Fills up to `cap` entries; *out_count is how many the frame said. */
oc_result oc_decode_poll_voters(oc_rbuf *p, oc_poll_voter *voters, uint16_t cap,
                                uint16_t *out_count, uint64_t *out_message_id);
oc_result oc_decode_summarize(oc_rbuf *p, oc_summarize *m);
oc_result oc_decode_summary(oc_rbuf *p, oc_summary *m);
oc_result oc_decode_summary_queued(oc_rbuf *p, oc_summary_queued *m);
oc_result oc_decode_summary_req(oc_rbuf *p, oc_summary_req *m);
oc_result oc_decode_summary_ready(oc_rbuf *p, oc_summary_ready *m);
oc_result oc_decode_summary_open(oc_rbuf *p, oc_summary_open *m);
oc_result oc_decode_summary_dismiss(oc_rbuf *p, oc_summary_dismiss *m);
oc_result oc_decode_attach_media_set(oc_rbuf *p, oc_attach_media_set *m);
oc_result oc_decode_attach_media_ok(oc_rbuf *p, oc_attach_media_ok *m);
oc_result oc_decode_list_pins(oc_rbuf *p, oc_list_pins *m);
oc_result oc_decode_pinned_msg(oc_rbuf *p, oc_pinned_msg *m);
oc_result oc_decode_pins(oc_rbuf *p, oc_pins *m);
oc_result oc_decode_list_members(oc_rbuf *p, oc_list_members *m);
oc_result oc_decode_member_entry(oc_rbuf *p, oc_member_entry *m);
oc_result oc_decode_members(oc_rbuf *p, oc_members *m);
oc_result oc_decode_list_files(oc_rbuf *p, oc_list_files *m);
oc_result oc_decode_file_entry(oc_rbuf *p, oc_file_entry *m);
oc_result oc_decode_files(oc_rbuf *p, oc_files *m);
oc_result oc_decode_reactions(oc_rbuf *p, oc_reaction_entry *entries, uint16_t cap, uint16_t *out_count, uint64_t *out_message_id);
oc_result oc_decode_send_reply(oc_rbuf *p, oc_send_reply *m);
oc_result oc_decode_thread_reply(oc_rbuf *p, oc_thread_reply *m);
oc_result oc_decode_list_thread(oc_rbuf *p, oc_list_thread *m);
oc_result oc_decode_thread(oc_rbuf *p, oc_thread *m);
oc_result oc_decode_thread_meta(oc_rbuf *p, oc_thread_meta *m);
oc_result oc_decode_create_channel(oc_rbuf *p, oc_create_channel *m);
oc_result oc_decode_update_channel(oc_rbuf *p, oc_update_channel *m);
oc_result oc_decode_save_item(oc_rbuf *p, oc_save_item *m);
oc_result oc_decode_saved_updated(oc_rbuf *p, oc_saved_updated *m);
oc_result oc_decode_saved_msg(oc_rbuf *p, oc_saved_msg *m);
oc_result oc_decode_saved(oc_rbuf *p, oc_saved *m);
oc_result oc_decode_set_collapsed(oc_rbuf *p, oc_set_collapsed *m);   /* both frames */
oc_result oc_decode_activity_entry(oc_rbuf *p, oc_activity_entry *m);
oc_result oc_decode_activity(oc_rbuf *p, oc_activity *m);
oc_result oc_decode_channel_info(oc_rbuf *p, oc_channel_info *m);
oc_result oc_decode_mention_unresolved(oc_rbuf *p, oc_mention_unresolved *m);
oc_result oc_decode_list_channels(oc_rbuf *p);
oc_result oc_decode_channel_list(oc_rbuf *p, oc_channel_list_entry *entries, uint16_t cap, uint16_t *out_count);
oc_result oc_decode_join_channel(oc_rbuf *p, oc_channel_ref *m);
oc_result oc_decode_leave_channel(oc_rbuf *p, oc_channel_ref *m);
oc_result oc_decode_invite_to_channel(oc_rbuf *p, oc_channel_member_op *m);
oc_result oc_decode_remove_from_channel(oc_rbuf *p, oc_channel_member_op *m);
oc_result oc_decode_open_dm(oc_rbuf *p, oc_open_dm *m);
oc_result oc_decode_create_webhook(oc_rbuf *p, oc_create_webhook *m);
oc_result oc_decode_webhook_info(oc_rbuf *p, oc_webhook_info *m);
oc_result oc_decode_set_webhook_state(oc_rbuf *p, oc_set_webhook_state *m);
oc_result oc_decode_rotate_webhook(oc_rbuf *p, oc_rotate_webhook *m);
oc_result oc_decode_set_status(oc_rbuf *p, oc_set_status *m);
oc_result oc_decode_set_profile(oc_rbuf *p, oc_set_profile *m);
oc_result oc_decode_profile_info(oc_rbuf *p, oc_profile_info *m);
oc_result oc_decode_set_mute(oc_rbuf *p, oc_set_mute *m);
oc_result oc_decode_set_read_cursor(oc_rbuf *p, oc_set_read_cursor *m);
oc_result oc_decode_invite_list(oc_rbuf *p, oc_invite_entry *entries, uint16_t cap, uint16_t *out_count);
oc_result oc_decode_revoke_invite(oc_rbuf *p, oc_revoke_invite *m);
oc_result oc_decode_invite_revoked(oc_rbuf *p, oc_revoke_invite *m);
oc_result oc_decode_list_webhooks(oc_rbuf *p, oc_list_webhooks *m);
oc_result oc_decode_webhook_list(oc_rbuf *p, oc_webhook_list_entry *entries, uint16_t cap, uint16_t *out_count);
oc_result oc_decode_delete_webhook(oc_rbuf *p, oc_delete_webhook *m);
oc_result oc_decode_webhook_deleted(oc_rbuf *p, oc_webhook_deleted *m);
oc_result oc_decode_set_presence(oc_rbuf *p, oc_set_presence *m);
oc_result oc_decode_presence_update(oc_rbuf *p, oc_presence_update *m);
oc_result oc_decode_typing(oc_rbuf *p, oc_typing *m);
oc_result oc_decode_typing_update(oc_rbuf *p, oc_typing_update *m);
oc_result oc_decode_set_notify_pref(oc_rbuf *p, oc_set_notify_pref *m);
oc_result oc_decode_set_tz_offset(oc_rbuf *p, oc_set_tz_offset *m);
oc_result oc_decode_set_snooze(oc_rbuf *p, oc_set_snooze *m);
oc_result oc_decode_snooze(oc_rbuf *p, oc_snooze *m);
/* `days` must have room for OC_SCHEDULE_DAYS entries; `m->days` points at it. */
oc_result oc_decode_schedule(oc_rbuf *p, oc_schedule *m, oc_schedule_day *days);
oc_result oc_decode_set_keywords(oc_rbuf *p, oc_slice *terms, uint8_t cap, uint8_t *out_n);
oc_result oc_decode_set_priority(oc_rbuf *p, uint64_t *people, uint8_t cap, uint8_t *out_n);
oc_result oc_decode_alert_prefs(oc_rbuf *p, oc_slice *terms, uint8_t tcap, uint8_t *out_nt,
                                uint64_t *people, uint8_t pcap, uint8_t *out_np);
oc_result oc_decode_list_threads(oc_rbuf *p, oc_list_threads *m);
oc_result oc_decode_thread_summary(oc_rbuf *p, oc_thread_summary *m);
oc_result oc_decode_threads(oc_rbuf *p, oc_threads *m);
oc_result oc_decode_set_thread_follow(oc_rbuf *p, oc_set_thread_follow *m);
oc_result oc_decode_set_channel_thread_follow(oc_rbuf *p, oc_set_channel_thread_follow *m);
oc_result oc_decode_mark_thread_read(oc_rbuf *p, oc_mark_thread_read *m);
oc_result oc_decode_register_device_token(oc_rbuf *p, oc_register_device_token *m);
oc_result oc_decode_unregister_device_token(oc_rbuf *p, oc_slice *token);
oc_result oc_decode_device_token_ack(oc_rbuf *p, oc_device_token_ack *m);
oc_result oc_decode_list_notify_prefs(oc_rbuf *p);
oc_result oc_decode_notify_prefs(oc_rbuf *p, oc_notify_pref_entry *entries, uint16_t cap,
                                 uint16_t *out_count, uint8_t *out_default);
oc_result oc_decode_schedule_message(oc_rbuf *p, oc_schedule_message *m);
oc_result oc_decode_cancel_scheduled(oc_rbuf *p, oc_cancel_scheduled *m);
oc_result oc_decode_update_scheduled(oc_rbuf *p, oc_update_scheduled *m);
oc_result oc_decode_scheduled(oc_rbuf *p, oc_scheduled *m);
oc_result oc_decode_scheduled_list(oc_rbuf *p, oc_scheduled_list *m);
oc_result oc_decode_set_draft(oc_rbuf *p, oc_set_draft *m);
oc_result oc_decode_draft(oc_rbuf *p, oc_draft *m);
oc_result oc_decode_drafts(oc_rbuf *p, oc_drafts *m);
oc_result oc_decode_set_client_setting(oc_rbuf *p, oc_set_client_setting *m);
oc_result oc_decode_list_client_settings(oc_rbuf *p, oc_list_client_settings *m);
/* CLIENT_SETTINGS decodes the entries into a caller buffer; client_type stays a
 * view into the frame. */
oc_result oc_decode_client_settings(oc_rbuf *p, oc_client_settings *m,
                                    oc_client_setting_entry *entries, uint16_t cap);
/* The call frames decode their lists into caller buffers of `cap` entries; a
 * longer list is malformed rather than clamped, since a roster or a key list cut
 * short would be a wrong one. */
oc_result oc_decode_call_start(oc_rbuf *p, oc_call_start *m, uint64_t *invite, uint16_t cap);
oc_result oc_decode_call_join(oc_rbuf *p, oc_call_join *m);
oc_result oc_decode_call_subject(oc_rbuf *p, oc_call_subject *m);
oc_result oc_decode_call_history(oc_rbuf *p, oc_call_history *m);
oc_result oc_decode_call_record(oc_rbuf *p, oc_call_record *m);
oc_result oc_decode_call_history_page(oc_rbuf *p, oc_call_history_page *m, oc_call_hist_entry *entries, uint16_t cap);
oc_result oc_decode_call_detail(oc_rbuf *p, oc_call_detail *m);
/* Each array OC_CALL_PAGE_* long; more is malformed. */
oc_result oc_decode_call_page(oc_rbuf *p, oc_call_page *m, oc_call_stay *stays, oc_call_invitee *invitees,
                              oc_call_event *events, oc_call_recording *recordings, oc_call_tline *lines);
oc_result oc_decode_call_delete(oc_rbuf *p, oc_call_delete *m);
oc_result oc_decode_call_leave(oc_rbuf *p, oc_call_leave *m);
oc_result oc_decode_call_joined(oc_rbuf *p, oc_call_joined *m, oc_call_part *parts, uint16_t cap);
oc_result oc_decode_call_roster(oc_rbuf *p, oc_call_roster *m, oc_call_part *parts, uint16_t cap);
oc_result oc_decode_call_invite(oc_rbuf *p, oc_call_invite *m, uint64_t *users, uint16_t cap);
oc_result oc_decode_call_decline(oc_rbuf *p, oc_call_decline *m);
oc_result oc_decode_call_end(oc_rbuf *p, oc_call_end *m);
oc_result oc_decode_call_state(oc_rbuf *p, oc_call_state *m, uint64_t *parts, uint16_t pcap,
                               uint64_t *invited, uint16_t icap);
oc_result oc_decode_call_key(oc_rbuf *p, oc_call_key *m, oc_call_key_entry *entries, uint16_t cap);
oc_result oc_decode_call_key_for(oc_rbuf *p, oc_call_key_for *m);
oc_result oc_decode_pdm_open(oc_rbuf *p, oc_pdm_open *m);
oc_result oc_decode_pdm_opened(oc_rbuf *p, oc_pdm_opened *m);
oc_result oc_decode_pdm_invite(oc_rbuf *p, oc_pdm_invite *m);
oc_result oc_decode_pdm_hs(oc_rbuf *p, oc_pdm_hs *m);
oc_result oc_decode_pdm_msg(oc_rbuf *p, oc_pdm_msg *m);
oc_result oc_decode_pdm_end(oc_rbuf *p, oc_pdm_end *m);
oc_result oc_decode_call_share(oc_rbuf *p, oc_call_share *m);
oc_result oc_decode_call_media_up(oc_rbuf *p, oc_call_media_pkt *m);
oc_result oc_decode_call_media_down(oc_rbuf *p, oc_call_media_pkt *m);
oc_result oc_decode_call_camera(oc_rbuf *p, oc_call_camera *m);
/* `users` has room for `cap`; more is malformed. */
oc_result oc_decode_call_video_sub(oc_rbuf *p, oc_call_video_sub *m, uint64_t *users, uint16_t cap);
oc_result oc_decode_upload_begin(oc_rbuf *p, oc_upload_begin *m);
oc_result oc_decode_upload_ready(oc_rbuf *p, oc_upload_ready *m);
oc_result oc_decode_upload_chunk(oc_rbuf *p, oc_upload_chunk *m);
oc_result oc_decode_upload_ack(oc_rbuf *p, oc_upload_ack *m);
oc_result oc_decode_upload_end(oc_rbuf *p, oc_upload_end *m);
oc_result oc_decode_upload_ok(oc_rbuf *p, oc_upload_ok *m);
oc_result oc_decode_tts_info(oc_rbuf *p, oc_tts_info *m);
oc_result oc_decode_audio_get(oc_rbuf *p, oc_audio_get *m);
oc_result oc_decode_audio_info(oc_rbuf *p, oc_audio_info *m);
oc_result oc_decode_audio_chunk(oc_rbuf *p, oc_audio_chunk *m);
oc_result oc_decode_audio_end(oc_rbuf *p, oc_audio_end *m);
oc_result oc_decode_export_get(oc_rbuf *p, oc_export_get *m);
oc_result oc_decode_preview_begin(oc_rbuf *p, oc_preview_begin *m);
oc_result oc_decode_preview_info(oc_rbuf *p, oc_preview_info *m);
oc_result oc_decode_preview_chunk(oc_rbuf *p, oc_preview_chunk *m);
oc_result oc_decode_preview_end(oc_rbuf *p, oc_preview_end *m);
oc_result oc_decode_create_agent(oc_rbuf *p, oc_create_agent *m);
oc_result oc_decode_agent_token(oc_rbuf *p, oc_agent_token *m);
oc_result oc_decode_remove_agent(oc_rbuf *p, oc_remove_agent *m);
oc_result oc_decode_mint_agent_token(oc_rbuf *p, oc_mint_agent_token *m);
oc_result oc_decode_list_agent_tokens(oc_rbuf *p, oc_list_agent_tokens *m);
/* Entries past `cap` are read and dropped; *out_count is the frame's count. */
oc_result oc_decode_agent_token_list(oc_rbuf *p, uint64_t *agent_id, oc_agent_token_entry *entries, uint16_t cap,
                                     uint16_t *out_count);
oc_result oc_decode_revoke_agent_token(oc_rbuf *p, oc_revoke_agent_token *m);
oc_result oc_decode_connection_code(oc_rbuf *p, oc_connection_code *m);
oc_result oc_decode_connection_request(oc_rbuf *p, oc_connection_request *m);
oc_result oc_decode_connection_decide(oc_rbuf *p, oc_connection_decide *m);
oc_result oc_decode_connection_decided(oc_rbuf *p, oc_connection_decided *m);
oc_result oc_decode_list_connections(oc_rbuf *p, oc_list_connections *m);
/* Entries past `cap` are read and dropped; *out_count is the frame's count. */
oc_result oc_decode_connection_list(oc_rbuf *p, uint8_t *all, oc_connection_entry *entries, uint16_t cap,
                                    uint16_t *out_count);
oc_result oc_decode_revoke_connection(oc_rbuf *p, oc_revoke_connection *m);
/* More than OC_OUTWH_MAX_CHANNELS channels is MALFORMED. */
oc_result oc_decode_create_outgoing_webhook(oc_rbuf *p, oc_create_outgoing_webhook *m);
oc_result oc_decode_outgoing_webhook_secret(oc_rbuf *p, oc_outgoing_webhook_secret *m);
oc_result oc_decode_release_notes_get(oc_rbuf *p, oc_release_notes_get *m);
oc_result oc_decode_sync(oc_rbuf *p, oc_sync *m);   /* SYNC and SYNC_DONE alike */
oc_result oc_decode_release_notes(oc_rbuf *p, oc_release_notes *m);
/* Entries past `cap` are read and dropped; *out_count is the frame's count. */
oc_result oc_decode_outgoing_webhook_list(oc_rbuf *p, oc_outgoing_webhook_entry *entries, uint16_t cap,
                                          uint16_t *out_count);
oc_result oc_decode_set_outgoing_webhook(oc_rbuf *p, oc_set_outgoing_webhook *m);
oc_result oc_decode_delete_outgoing_webhook(oc_rbuf *p, oc_delete_outgoing_webhook *m);
oc_result oc_decode_export_info(oc_rbuf *p, oc_export_info *m);
oc_result oc_decode_export_chunk(oc_rbuf *p, oc_export_chunk *m);
oc_result oc_decode_export_end(oc_rbuf *p, oc_export_end *m);
oc_result oc_decode_capabilities(oc_rbuf *p, oc_capabilities *m);
oc_result oc_decode_workspace_settings(oc_rbuf *p, oc_workspace_settings *m);
oc_result oc_decode_read_receipts(oc_rbuf *p, oc_read_receipts *m);
oc_result oc_decode_voice_preview_get(oc_rbuf *p, oc_voice_preview_get *m);
oc_result oc_decode_stt_info(oc_rbuf *p, oc_stt_info *m);
oc_result oc_decode_stt_begin(oc_rbuf *p, oc_stt_begin *m);
oc_result oc_decode_stt_chunk(oc_rbuf *p, oc_stt_chunk *m);
oc_result oc_decode_stt_end(oc_rbuf *p, oc_stt_end *m);
oc_result oc_decode_stt_text(oc_rbuf *p, oc_stt_text *m);
oc_result oc_decode_download_begin(oc_rbuf *p, oc_download_begin *m);
oc_result oc_decode_download_info(oc_rbuf *p, oc_download_info *m);
oc_result oc_decode_download_chunk(oc_rbuf *p, oc_download_chunk *m);
oc_result oc_decode_download_end(oc_rbuf *p, oc_download_end *m);
oc_result oc_decode_transfer_cancel(oc_rbuf *p, oc_transfer_cancel *m);
oc_result oc_decode_list_users(oc_rbuf *p);
oc_result oc_decode_user_list(oc_rbuf *p, oc_user_list_entry *entries, uint16_t cap, uint16_t *out_count);
oc_result oc_decode_set_role(oc_rbuf *p, oc_set_role *m);
oc_result oc_decode_invite_user(oc_rbuf *p, oc_invite_user *m);
oc_result oc_decode_remove_user(oc_rbuf *p, oc_remove_user *m);
oc_result oc_decode_reset_credential(oc_rbuf *p, oc_reset_credential *m);
oc_result oc_decode_credential_reset(oc_rbuf *p, oc_credential_reset *m);
oc_result oc_decode_enable_user(oc_rbuf *p, oc_enable_user *m);
oc_result oc_decode_get_profile(oc_rbuf *p, oc_get_profile *m);
oc_result oc_decode_revoke_session(oc_rbuf *p, oc_revoke_session *m);
oc_result oc_decode_set_email(oc_rbuf *p, oc_set_email *m);
oc_result oc_decode_user_updated(oc_rbuf *p, oc_user_updated *m);
oc_result oc_decode_invite_created(oc_rbuf *p, oc_invite_created *m);
oc_result oc_decode_set_display_name(oc_rbuf *p, oc_set_display_name *m);
oc_result oc_decode_profile_updated(oc_rbuf *p, oc_profile_updated *m);
oc_result oc_decode_search(oc_rbuf *p, oc_search *m);
oc_result oc_decode_search_results(oc_rbuf *p, oc_search_result_entry *entries, uint16_t cap, uint16_t *out_count, uint8_t *out_truncated);
oc_result oc_decode_history_request(oc_rbuf *p, oc_history_request *m);
oc_result oc_decode_history_around(oc_rbuf *p, oc_history_around *m);
oc_result oc_decode_find_at_time(oc_rbuf *p, oc_find_at_time *m);
oc_result oc_decode_found_at_time(oc_rbuf *p, oc_found_at_time *m);
oc_result oc_decode_backfill_request(oc_rbuf *p, oc_cursor *cursors, uint16_t cap, uint16_t *out_count);
oc_result oc_decode_backfill_done(oc_rbuf *p, oc_backfill_done *m);
oc_result oc_decode_error(oc_rbuf *p, oc_error *m);

/* --- Inner credential codec (AUTH.md §2; PROTOCOL.md §4.2) --------------- */
/* A local credential is `str username` followed by `str password`, as the
 * daemon's sign-in pages hand it to the writer (an AUTH frame never carries
 * one, AUTH.md §8.10). These pack/parse that payload, kept here so every side
 * shares one definition of the format. Encode writes
 * into `w` (whose bytes then become the credential slice); parse reads a
 * credential slice, rejecting trailing garbage with OC_E_MALFORMED. */
oc_result oc_encode_local_credential(oc_wbuf *w, oc_slice username, oc_slice password);
oc_result oc_parse_local_credential(oc_slice credential, oc_slice *username, oc_slice *password);

#endif /* OPENCHIME_PROTOCOL_H */
