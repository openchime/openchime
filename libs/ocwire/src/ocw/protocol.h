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
 * (ARCH-9). Decoders return zero-copy views (ocw_slice) into the caller's frame
 * buffer, so that buffer must outlive any use of the decoded strings.
 */

#ifndef OCW_PROTOCOL_H
#define OCW_PROTOCOL_H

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
 * oct_notify_decide with its own mute, level, priority people, schedule and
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
 * after its codecs: OCW_CALL_PART_AWAY marks one whose connection went and whose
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
 * 30: each USER_LIST entry carries `flags`, OCW_USER_SYSTEM marking the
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
 * OCW_ACT_REMINDER, for one that fired. Fields appended to fixed layouts.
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
 * OCW_SNIPPET_MAX_SIZE is refused before its bytes are sent (REQ-226). A field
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
 * gains OCW_CALL_PART_CAMERA; CALL_CAMERA and CALL_VIDEO_SUB (0x00AC, 0x00AD) are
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
 * sent, and only with its test hooks enabled. New frames.
 *
 * 55: CLOCK_ADVANCE and CLOCK_ADVANCE_DONE (0x015E, 0x015F), a test harness's
 * clock: the daemon moves both its clocks by the frame's `ms`, runs every sweep
 * whose time has come and wakes every timed wait, and answers once everything
 * that started is done. SYNC, in the harness build, also waits for the work
 * done off the writer. Only with the test hooks enabled, and only in the
 * harness and test builds. New frames, and SYNC's answer comes later.
 *
 * 56: SET_SEARCH_EXCLUDE and SEARCH_EXCLUDED (0x0161, 0x0162): conversations a
 * person leaves out of their search, kept on the daemon and told to all their
 * connections. New frames.
 *
 * 57: SEARCH's has_mask carries four more filters (REQ-081): 0x10 a reaction,
 * 0x20 pinned, 0x40 in a thread, 0x80 saved by the searcher. The layout is
 * unchanged; a daemon that did not know them would have ignored them.
 *
 * 58: a call started from a thread (REQ-304). CALL_START carries `from_thread`
 * after `from_channel`; THREAD_REPLY carries `kind` and `call_id` after
 * `also_channel`, so a call's card in a thread is one.
 *
 * 59: ADD_TO_DM (0x0160) adds people to a DM in place, and ERROR DM_EXISTS
 * refuses it when they already have a conversation. A new frame.
 *
 * 60: an image's description. Each attachment entry for an image (mime image/...)
 * ends with `alt`; UPLOAD_BEGIN ends with `alt`; SET_ALT_TEXT (0x0163) changes
 * it, its uploader alone, and ALT_TEXT (0x0164) tells the message's readers.
 *
 * 61: SET_PROFILE_FIELD and each PROFILE_FIELDS entry carry `section` (str)
 * after `label`; profile fields may be a date or a person (REQ-240). Fields
 * appended to fixed layouts.
 *
 * 62: each CHANNEL_LIST entry gains `last_visit` (u64) and `may_leave` (u8),
 * appended: when the person last opened it (CHANNEL_VISITED, 0x0165), or
 * joined it, and whether they could leave it, so a client can offer to tidy
 * up channels not visited in a while.
 *
 * 63: CREATE_CHANNEL appends `topic` and `description`, each "" for none, so
 * a channel is made with them.
 *
 * 64: a channel's bookmarks: LIST_BOOKMARKS, BOOKMARKS, SET_BOOKMARK,
 * REMOVE_BOOKMARK, MOVE_BOOKMARK (0x0168..0x016C), and INVALID_BOOKMARK.
 *
 * 65: GET_MESSAGE_VERSIONS and MESSAGE_VERSIONS (0x016D, 0x016E): what an
 * edited message said before (REQ-051). New frames.
 *
 * 66: LIST_FILES appends `name`, a search over file names and types.
 *
 * 67: SET_REMINDER and REMINDERS (0x016F, 0x0170): reminders for oneself,
 * another person or a channel, once or repeating (REQ-283). New frames.
 *
 * 68: SUMMARIZE appends `thread_root` (u64) after `end_ms`, for the scope
 * OCW_SUM_THREAD: a thread, its root and every reply (REQ-310).
 *
 * 69: each USER_LIST entry ends with `last_seen`, for owners and admins alone.
 *
 * 70: LIST_DELETED_FILES, DELETED_FILES and RESTORE_FILE (0x0171-0x0173): files
 * a delete detached, kept OPENCHIME_FILE_RECOVERY_DAYS and posted again
 * (REQ-052). New frames.
 *
 * 71: CHANNEL_INFO and each CHANNEL_LIST entry end with `post_policy`; a
 * channel's posting is restricted by UPDATE_CHANNEL ops 7 and 8.
 *
 * 72: SET_LINKIFIER and LINKIFIERS (0x0174, 0x0175): the workspace's own
 * patterns that turn text into links (MARKDOWN.md §4). New frames.
 *
 * 73: a DM closed (SET_CLOSED, CONVERSATION_CLOSED, 0x0176..0x0177), and each
 * CHANNEL_LIST entry ends with `closed`.
 *
 * 74: a DM turned into a private channel by its people's agreement
 * (PROPOSE/ANSWER/WITHDRAW_DM_CONVERSION, DM_CONVERSION, 0x0178..0x017B).
 *
 * 75: an audio clip (REQ-273), media_kind 3 (OCW_MEDIA_AUDIO_CLIP), its
 * duration_ms alone after the kind on an attachment entry and in
 * ATTACH_MEDIA_SET.
 *
 * 76: HEAVY_QUEUED (0x017C), a read-aloud render or an export waiting for the
 * daemon's memory; USAGE gains the heavy work's budget, what it holds and what
 * waits per stream, appended.
 *
 * 77: To-do (REQ-231, REQ-283): SAVE_ITEM's ops done and not done;
 * SAVED_UPDATED and SAVED_MSG gain `done_at_ms`, appended; SET_TODO, TODO_ITEM
 * and TODOS (0x017D-0x017F), a person's free-standing to-do items; OCW_ACT_TODO,
 * a to-do's reminder come due.
 *
 * 78: SUMMARIZE's scope OCW_SUM_FILE, a text file's summary, with
 * `attachment_id` appended (REQ-310).
 *
 * 79: RECAP_SET and RECAP (0x0180, 0x0181), a person's daily recap of chosen
 * channels: the channels, the time, the days and their time-zone offset. New
 * frames.
 *
 * 80: CHANNEL_INFO and each CHANNEL_LIST entry end with `call_policy`; who may
 * start a call from a channel is set by UPDATE_CHANNEL ops 9 to 11, and a
 * CALL_START it does not allow is refused CALLS_RESTRICTED.
 *
 * 81: a person's own file folders: LIST_FILE_FOLDERS, SET_FILE_FOLDER,
 * FILE_FOLDER_ITEM and FILE_FOLDERS; LIST_FILES ends with `folder_id`.
 *
 * 82: a video message's transcript (VIDEO-MESSAGES.md §10b): a video entry and
 * ATTACH_MEDIA_SET for a video carry `transcript_id` after `poster_id`, and
 * ATTACH_MEDIA_SET its text, for search; STT_BEGIN takes OCW_STT_MODE_TRANSCRIPT.
 * Layout changes.
 *
 * 83: several people share screens at once (REQ-161, CALLS.md §6): CALL_STATE
 * lists every sharer after rec_by, `sharer` the one who began last;
 * CALL_SHARE_SUB (0x0186) chooses whose share the relay sends a viewer; and
 * SHARE_LIMIT (3100) refuses a fifth. Layout change and a new frame.
 *
 * 84: CALL_TRANSCRIBE and CALL_TRANSCRIPTION (0x0187, 0x0188), a call's
 * transcription and who consents to it, and STT_BEGIN's mode
 * OCW_STT_MODE_CALL, a consenting participant's speech for the call's
 * transcript (REQ-306). New frames and a new mode.
 *
 * 85: LIST_FILES carries `uploader_id` (u64) after `folder_id`: one person's
 * files only, 0 anyone's (a profile's View files). A field appended to a fixed
 * layout.
 *
 * 86: how a name is said (REQ-240). SET_PROFILE, PROFILE_INFO and each USER_LIST
 * entry end with `pronunciation`, at most OCW_MAX_PRONUNCIATION bytes; and
 * VOICE_PREVIEW_GET ends with `user_id`: not 0, the daemon speaks that person's
 * pronunciation in the voice named rather than the preview sentence.
 *
 * 87: GET_CHANNEL_INFO (0x0189), one channel's CHANNEL_INFO -- its creator and
 * managers among the rest -- read by the asker alone. A new frame.
 *
 * 88: SET_DRAFT carries `draft_id` (u64) and `name` (str) after `body`, and
 * DRAFT `name` (str) after `body`: named drafts beside the composer's
 * (REQ-223). Fields appended to fixed layouts.
 *
 * 89: CREATE_SEARCH_CHANNEL, SET_SEARCH_QUERY and SEARCH_CHANNEL_INFO (0x018A to
 * 0x018C), and a channel's kind OCW_CHANNEL_KIND_SEARCH: a conversation whose
 * contents are what its query matches (SEARCH-CHANNELS.md). New frames and a new
 * kind.
 *
 * 90: a channel's RSS and Atom feeds: LIST_CHANNEL_FEEDS, SET_CHANNEL_FEED and
 * CHANNEL_FEEDS (0x01C0..0x01C2), and FEED_LIMIT and FEED_INVALID. New frames.
 *
 * 91: FILE_ACCESS and FILE_ACCESS_INFO (0x01C3, 0x01C4): who can see a file,
 * as the members of the conversation it was posted in. New frames.
 *
 * 92: each CHANNEL_LIST entry ends with `member_count` (u32), the channel's
 * members, for the directory's sort by size. Appended.
 *
 * 93: INVITEE_JOINED (0x01C5), to an inviter's connections: someone their
 * invitation brought in has joined. A new frame.
 *
 * 94: EDIT_SNIPPET and SNIPPET_EDITED (0x01C6, 0x01C7), a snippet's text
 * replaced by its uploader (REQ-226); a snippet's attachment entry gains
 * `edited_at_ms` after its language. Appended to a fixed layout.
 *
 * 95: starred and recent files: a FILE_FOLDERS entry gains `kind`, the frame
 * ends with the files in Starred, and FILE_FOLDER_ITEM can star, unstar and
 * say a file was opened.
 *
 * 96: links as tabs: SET_BOOKMARK and each BOOKMARKS entry end with `as_tab`,
 * CHANNEL_INFO and each CHANNEL_LIST entry with `hidden_tabs`, set by
 * UPDATE_CHANNEL ops 12 to 15. Appended.
 *
 * 97: GET_SIDEBAR_SUGGESTIONS and SIDEBAR_SUGGESTIONS (0x01C8, 0x01C9): the
 * sections a person's sidebar could have, from what is posted where. New frames.
 *
 * 98: CALL_CAPTION (0x01CA), a line of a call's transcript told to everyone in
 * the call as it is heard. A new frame.
 *
 * 99: SET_EMAIL_PREFS and EMAIL_PREFS (0x01CB, 0x01CC), a person's email
 * settings, sent with the rest of their notification settings. New frames.
 *
 * 100: MAIL_ADDRESS and MAIL_ADDRESS_INFO (0x01CD, 0x01CE), a channel's or one's
 * own email address; OPEN_EMAIL_CONVERSATION (0x01CF), a conversation with
 * somebody outside by email, answered CHANNEL_INFO. New frames.
 *
 * 101: PREVIEW_PAGE and PREVIEW_PAGE_INFO (0x01D0, 0x01D1), one page of a PDF
 * drawn when it is asked for, its bytes on the preview's frames at rung 3. New frames.
 * 102: apps (docs/details/APPS.md §9), an owner's or admin's: APP_UPLOAD
 * (0x01D2) a package in pieces; LIST_APPS (0x01D3), answered APP_INFO
 * (0x01D4) for each install and upload waiting, then APPS_END (0x01D5);
 * DECIDE_APP (0x01D6), UNINSTALL_APP (0x01D7), SET_APP_RUNTIME (0x01D9);
 * APP_SECRETS (0x01D8), an install's secrets shown once; APP_DELEGATE and
 * APP_DELEGATES (0x01DA, 0x01DB), the delegate keys; APP_REFUSED (0x01DC),
 * why; APP_CODE (0x01DD), an install by OAuth the code its page shows names,
 * looked up, approved or declined, answered APP_CODE_INFO (0x01DE);
 * EPHEMERAL (0x01DF), a message one person sees, never stored. USER_LIST's
 * `flags` gains OCW_USER_BOT, an app's bot. APP_COMMANDS_GET (0x01E0),
 * answered APP_COMMANDS (0x01E1): the slash commands and shortcuts a person
 * may use in a conversation; APP_RUN (0x01E2), one run. MESSAGE_BLOCKS
 * (0x01E3), a message's blocks behind it; EPHEMERAL gains `blocks`.
 * APP_ACTION (0x01E4), an interaction with an app's blocks; APP_VIEW
 * (0x01E5), a modal or the Home tab; APP_VIEW_SUBMIT (0x01E6), a modal
 * submitted or closed; APP_HOME_GET (0x01E7), the Home tab opened.
 * SET_APP_SECRET (0x01E8), a secret an in-workspace app declares, set or
 * removed; ROTATE_APP_HOOK (0x01E9), its inbound webhook address made anew,
 * answered APP_HOOK (0x01EA), shown once; APP_LINKS_GET (0x01EB), answered
 * APP_LINKS (0x01EC): the accounts people connected to apps; APP_LINK_REVOKE
 * (0x01ED), one ended. APP_INFO gains `secrets_set` and `hook_set`. New frames.
 *
 * 103: the gaps an app written with Bolt meets (docs/details/APPS.md):
 * APP_SECRETS gains `client_secret`, an external app's OAuth client secret;
 * ROTATE_APP_CLIENT_SECRET (0x01F0) makes it anew; APP_OPTIONS_GET (0x01EE)
 * asks an app for an external select's options, answered APP_OPTIONS
 * (0x01EF).
 *
 * 104: an app's post under another name and icon (chat:write.customize,
 * docs/details/APPS.md §7.3). BROADCAST gains `author_icon`; THREAD_REPLY
 * gains `author_name` and `author_icon`; EPHEMERAL gains both. Each after
 * the fields before it in the fixed part, ahead of the body.
 *
 * 105: the apps that act as a person, by a user token (docs/details/APPS.md
 * §4, §9.2): APP_GRANTS_GET (0x01F1), answered APP_GRANTS (0x01F2), one's own
 * with each app's scopes; APP_GRANT_REVOKE (0x01F3), one ended, answered
 * APP_GRANTS. New frames. */
#define OCW_PROTOCOL_VERSION 105u
/* An icon a message was posted under: an emoji's `:name:` or an https
 * address, at most this many bytes. */
#define OCW_AUTHOR_ICON_MAX 500u
#define OCW_ALT_TEXT_MAX 1000u   /* bytes of UTF-8 */
/* A channel's bookmarks: how many, and how long a title and an address. */
#define OCW_MAX_BOOKMARKS        32u
#define OCW_MAX_TAB_BOOKMARKS    5u     /* of them, shown as tabs */
#define OCW_MAX_BOOKMARK_TITLE   80u    /* bytes */
#define OCW_MAX_BOOKMARK_ADDRESS 2048u  /* bytes */
#define OCW_MAX_FILE_SEARCH 128u   /* bytes of LIST_FILES' `name` */
#define OCW_MAX_PRONUNCIATION 100u

/* The version stamped on HELLO, WELCOME and REJECT, forever. Negotiation cannot
 * be allowed to depend on its own outcome: if the handshake frames carried the
 * current version, then the frames that exist to *discover* a version mismatch
 * would themselves be a version mismatch. Freezing them at 1 is what makes
 * "your peer is too old" expressible rather than undecodable — so their layout
 * can never change either, and a new handshake field means a new frame. */
#define OCW_HANDSHAKE_VERSION 1u

/* Transport conventions (see PROTOCOL.md §1). The binary protocol shares TLS
 * port 443 with the future HTTP/webhook surface, demultiplexed by ALPN: a
 * client offers OCW_ALPN_PROTO, and the daemon routes that to the binary
 * handler (anything else is HTTP). Clients dial OCW_DEFAULT_PORT unless a SRV
 * record or .well-known metadata overrides the port. */
#define OCW_ALPN_PROTO   "oc/1"     /* ALPN id for the binary protocol */
/* The daemon also advertises HTTP/1.1, because a webhook sender is an ordinary
 * HTTPS client that always offers an ALPN list: advertising oc/1 alone makes the
 * server abort every such handshake with `no_application_protocol` before the
 * HTTP handler is reached. Second in the server's preference order, so a peer
 * offering both still lands on the binary protocol. */
#define OCW_ALPN_HTTP11  "http/1.1" /* ALPN id for the HTTP/webhook surface */
#define OCW_DEFAULT_PORT 443        /* default client connect port */
#define OCW_HEADER_SIZE      8u     /* length(4) + version(2) + msg_type(2) */
#define OCW_LENGTH_MIN       4u     /* version(2) + msg_type(2), empty payload */
#define OCW_MAX_FRAME_SIZE   66560u /* 65 KiB, total on wire (4 + length) */
#define OCW_MAX_BODY_SIZE    65536u /* 64 KiB, message body cap (REQ-054) */
#define OCW_IDEM_SIZE        16u    /* 128-bit idempotency token, fixed width */
/* Attachment transfer (REQ-140, ARCH-69). A chunk's data must leave room for the
 * frame header + the chunk's fixed fields under OCW_MAX_FRAME_SIZE. */
#define OCW_ATTACH_CHUNK_SIZE   65024u /* 63.5 KiB data per UPLOAD/DOWNLOAD chunk  */
#define OCW_MAX_ATTACHMENT_SIZE (200ull * 1024 * 1024) /* 200 MiB cap, fixed       */

/* --- Message types (PROTOCOL.md §9) ------------------------------------- */

typedef enum {
    OCW_MSG_HELLO            = 0x0001, /* C->S, frozen@v1 */
    OCW_MSG_WELCOME          = 0x0002, /* S->C, frozen@v1 */
    OCW_MSG_REJECT           = 0x0003, /* S->C, frozen@v1, fatal */
    OCW_MSG_AUTH             = 0x0010, /* C->S */
    OCW_MSG_AUTH_OK          = 0x0011, /* S->C */
    OCW_MSG_AUTH_CHALLENGE   = 0x0012, /* S->C */
    OCW_MSG_LOGOUT           = 0x0013, /* C->S */
    OCW_MSG_WORKSPACE_INFO   = 0x0014, /* S->C, pushed after AUTH_OK */
    OCW_MSG_AUTH_BEGIN       = 0x0015, /* C->S, pre-auth: start a browser sign-in (AUTH.md §8.1) */
    OCW_MSG_AUTH_REDIRECT    = 0x0016, /* S->C: the authorize URL the daemon built */
    OCW_MSG_AUTH_CONTINUE    = 0x0017, /* S->C: a first step that is correct but not sufficient */
    OCW_MSG_AUTH_DEVICE_BEGIN = 0x0018, /* C->S, pre-auth: ask for a device code (AUTH.md §8.11) */
    OCW_MSG_AUTH_DEVICE      = 0x0019, /* S->C: the user code, where to enter it, and the device code */
    OCW_MSG_AUTH_DEVICE_POLL = 0x001A, /* C->S, pre-auth: has the code been approved? */
    OCW_MSG_AUTH_DEVICE_TOKEN = 0x001B, /* S->C: approved -- the token to present on AUTH */
    OCW_MSG_WORKSPACE_ADDRESS = 0x001C, /* S->C, after WORKSPACE_INFO: the workspace's address now */
    OCW_MSG_RESET_CREDENTIAL  = 0x001D, /* C->S, owner/admin: a one-time link to set a local password */
    OCW_MSG_CREDENTIAL_RESET  = 0x001E, /* S->C: the link's token, for the person it is for */
    OCW_MSG_ENABLE_USER       = 0x001F, /* C->S, owner/admin: bring a removed member back */
    OCW_MSG_SEND             = 0x0020, /* C->S */
    OCW_MSG_SEND_ACK         = 0x0021, /* S->C */
    OCW_MSG_BROADCAST        = 0x0022, /* S->C */
    OCW_MSG_CLIENT_ACK       = 0x0023, /* C->S */
    OCW_MSG_EDIT             = 0x0024, /* C->S (REQ-051) */
    OCW_MSG_DELETE           = 0x0025, /* C->S (REQ-052) */
    OCW_MSG_MSG_EDITED       = 0x0026, /* S->C, edit fan-out */
    OCW_MSG_MSG_DELETED      = 0x0027, /* S->C, tombstone fan-out */
    OCW_MSG_REACT            = 0x0028, /* C->S (REQ-070) */
    OCW_MSG_REACTION_UPDATED = 0x0029, /* S->C, reaction fan-out */
    OCW_MSG_LIST_REACTIONS   = 0x002A, /* C->S (REQ-071) */
    OCW_MSG_REACTIONS        = 0x002B, /* S->C */
    OCW_MSG_SEND_REPLY       = 0x002C, /* C->S (REQ-060), a threaded reply */
    OCW_MSG_THREAD_REPLY     = 0x002D, /* S->C, reply fan-out (not in main scroll) */
    OCW_MSG_LIST_THREAD      = 0x002E, /* C->S, open a thread */
    OCW_MSG_THREAD           = 0x002F, /* S->C, a thread's replies */
    OCW_MSG_THREAD_META      = 0x0032, /* S->C, a parent's reply count and repliers (backfill, live) */
    OCW_MSG_READ_CURSOR      = 0x0033, /* S->C, a member's read cursor advanced (REQ-090 seen-by) */
    OCW_MSG_HISTORY_REQUEST  = 0x0034, /* C->S, page BACKWARDS through a channel (§6.3) */
    OCW_MSG_HISTORY_AROUND   = 0x006A, /* C->S (REQ-232), the messages AROUND an id */
    OCW_MSG_PIN              = 0x0035, /* C->S (REQ-230), pin/unpin a message */
    OCW_MSG_PIN_UPDATED      = 0x0036, /* S->C, pin fan-out to every channel member */
    OCW_MSG_LIST_PINS        = 0x0037, /* C->S, a channel's pinned messages */
    OCW_MSG_PINNED_MSG       = 0x0038, /* S->C, one pinned message (streamed, body included) */
    OCW_MSG_PINS             = 0x0039, /* S->C, terminator of a LIST_PINS response */
    OCW_MSG_LIST_MEMBERS     = 0x003A, /* C->S (REQ-031), a channel's members */
    OCW_MSG_MEMBER_ENTRY     = 0x003B, /* S->C, one channel member (streamed) */
    OCW_MSG_MEMBERS          = 0x003C, /* S->C, terminator of a LIST_MEMBERS response */
    OCW_MSG_LIST_FILES       = 0x003D, /* C->S (REQ-143), files in a channel (0 = everywhere) */
    OCW_MSG_FILE_ENTRY       = 0x003E, /* S->C, one shared file (streamed) */
    OCW_MSG_FILES            = 0x003F, /* S->C, terminator of a LIST_FILES response */
    OCW_MSG_CREATE_CHANNEL     = 0x0050, /* C->S (REQ-050) */
    OCW_MSG_CHANNEL_INFO       = 0x0051, /* S->C, ack for create/join/leave/invite/remove */
    OCW_MSG_LIST_CHANNELS      = 0x0052, /* C->S */
    OCW_MSG_CHANNEL_LIST       = 0x0053, /* S->C */
    OCW_MSG_JOIN_CHANNEL       = 0x0054, /* C->S */
    OCW_MSG_LEAVE_CHANNEL      = 0x0055, /* C->S */
    OCW_MSG_INVITE_TO_CHANNEL  = 0x0056, /* C->S (REQ-033, channel-level) */
    OCW_MSG_REMOVE_FROM_CHANNEL= 0x0057, /* C->S (REQ-033, channel-level) */
    OCW_MSG_OPEN_DM            = 0x0058, /* C->S, open/get a 1:1 DM (REQ-050) */
    OCW_MSG_CREATE_WEBHOOK     = 0x0059, /* C->S, mint an incoming-webhook token (REQ-170) */
    OCW_MSG_WEBHOOK_INFO       = 0x005A, /* S->C, the minted webhook id + token (shown once) */
    OCW_MSG_LIST_WEBHOOKS      = 0x005B, /* C->S, list a channel's webhooks (REQ-170) */
    OCW_MSG_WEBHOOK_LIST       = 0x005C, /* S->C, the webhook list (no tokens) */
    OCW_MSG_DELETE_WEBHOOK     = 0x005D, /* C->S, remove a webhook */
    OCW_MSG_WEBHOOK_DELETED    = 0x005E, /* S->C, ack for DELETE_WEBHOOK */
    OCW_MSG_UPDATE_CHANNEL     = 0x005F, /* C->S (REQ-034/035/036), mutate a channel */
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
    OCW_MSG_SET_NOTIFY_DEFAULT = 0x0077,
    OCW_MSG_SET_AVATAR         = 0x0078, /* C->S, my avatar attachment id */
    OCW_MSG_OPEN_GROUP_DM      = 0x0079, /* C->S, open/create a group DM (REQ-056) */
    OCW_MSG_ADD_EMOJI          = 0x007A, /* C->S, name + attachment id (REQ-072) */
    OCW_MSG_DELETE_EMOJI       = 0x007B, /* C->S, name */
    OCW_MSG_LIST_EMOJI         = 0x007C, /* C->S, ask for the catalogue */
    OCW_MSG_EMOJI_LIST         = 0x007D, /* S->C, the catalogue (also a push) */ /* C->S */
    OCW_MSG_LIST_SESSIONS      = 0x0075, /* C->S */
    OCW_MSG_SESSION_LIST       = 0x0076, /* S->C, never the tokens */
    OCW_MSG_LIST_FILE_CHANNELS = 0x0073, /* C->S */
    OCW_MSG_FILE_CHANNELS      = 0x0074, /* S->C, (channel_id, count) pairs */
    OCW_MSG_SET_STATUS         = 0x006F, /* C->S, my custom status (empty text clears) */
    OCW_MSG_SET_PROFILE        = 0x00D8, /* C->S, my profile fields (REQ-240) */
    OCW_MSG_PROFILE_INFO       = 0x0072, /* S->C, a user's full profile (also a push) */
    OCW_MSG_SET_MUTE           = 0x006D, /* C->S, mute/unmute a conversation */
    OCW_MSG_SET_READ_CURSOR    = 0x006E, /* C->S, set the cursor (may move BACK) */
    OCW_MSG_SET_WEBHOOK_STATE  = 0x006B, /* C->S, enable/disable one */
    OCW_MSG_ROTATE_WEBHOOK     = 0x006C, /* C->S, mint a new token for it */
    /* Saved items + activity feed (REQ-231/139, ARCH-95). 0x0060-0x0061 are
     * taken; this family starts at the next free run. */
    OCW_MSG_SAVE_ITEM        = 0x0062, /* C->S, save/unsave a message (private) */
    OCW_MSG_SAVED_UPDATED    = 0x0063, /* S->C, ack to the actor only */
    OCW_MSG_LIST_SAVED       = 0x0064, /* C->S, my saved items */
    OCW_MSG_SAVED_MSG        = 0x0065, /* S->C, one saved message (streamed) */
    OCW_MSG_SAVED            = 0x0066, /* S->C, terminator */
    OCW_MSG_LIST_ACTIVITY    = 0x0067, /* C->S (REQ-139), what involved me — or what I have not read */
    OCW_MSG_ACTIVITY_ENTRY   = 0x0068, /* S->C, one activity item (streamed) */
    OCW_MSG_ACTIVITY         = 0x0069, /* S->C, terminator + the seen watermark */
    OCW_MSG_SET_PRESENCE     = 0x0070, /* C->S, set own presence (REQ-120) */
    OCW_MSG_PRESENCE_UPDATE  = 0x0071, /* S->C, a user's presence changed */
    /* Moved off 0x0072/0x0073 in v8: those two values were each carried by a
     * second message type (PROFILE_INFO, LIST_FILE_CHANNELS). Each pair was
     * direction-disjoint, so nothing misdecoded — but the safety came from the
     * dispatch chains happening to hold one branch per value, which is a
     * property the next inbound branch silently removes. Typing moves rather
     * than the other two because it is the only contiguous pair among them, so
     * two values buy back both collisions. Every opcode now carries exactly one
     * message type, with no exceptions (PROTOCOL.md's opcode table). */
    OCW_MSG_TYPING           = 0x007E, /* C->S, "I am typing" in a channel (REQ-121) */
    OCW_MSG_TYPING_UPDATE    = 0x007F, /* S->C, relay of a typing signal */
    OCW_MSG_UPLOAD_BEGIN     = 0x0080, /* C->S, declare an attachment upload (REQ-140) */
    OCW_MSG_UPLOAD_READY     = 0x0081, /* S->C, id + chunk size + in-flight window */
    OCW_MSG_UPLOAD_CHUNK     = 0x0082, /* C->S, one upload chunk */
    OCW_MSG_UPLOAD_ACK       = 0x0083, /* S->C, window advance */
    OCW_MSG_UPLOAD_END       = 0x0084, /* C->S, finish the upload */
    OCW_MSG_UPLOAD_OK        = 0x0085, /* S->C, upload finalized (id + size + sha256) */
    OCW_MSG_DOWNLOAD_BEGIN   = 0x0086, /* C->S, request an attachment (REQ-141) */
    OCW_MSG_DOWNLOAD_INFO    = 0x0087, /* S->C, metadata preceding the bytes */
    OCW_MSG_DOWNLOAD_CHUNK   = 0x0088, /* S->C, one download chunk */
    OCW_MSG_DOWNLOAD_END     = 0x0089, /* S->C, all bytes sent */
    OCW_MSG_TRANSFER_CANCEL  = 0x008A, /* C->S, abort an in-progress transfer */
    /* Catch-up in one round trip (REQ-238). CLIENT_ACK is per channel,
     * so "mark everything read" cost one frame per conversation and a workspace
     * with sixty of them paid sixty round trips for one menu item. Carries
     * nothing: the caller is the session, and the cursor each channel advances
     * to is that channel's newest message AT THE DAEMON -- which is the only
     * definition of "everything" that is true when the request arrives rather
     * than when it was sent. Not a replacement for CLIENT_ACK, which says
     * something narrower and is still what entering a conversation sends. */
    OCW_MSG_MARK_ALL_READ    = 0x008B, /* C->S, advance every membership's cursor */
    /* A channel's long-form description (REQ-034, ARCH-93), on frames of its own.
     * The topic rides every CHANNEL_LIST entry; a description up to
     * OCW_MAX_DESCRIPTION bytes on every entry is what would make the list of a
     * large workspace stop fitting one frame, so it is asked for when a
     * conversation's About is opened instead. CHANNEL_DESCRIPTION is both the
     * answer to that and the fan-out when UPDATE_CHANNEL changes it, the way
     * MSG_EDITED is both the edit's ack and its broadcast. */
    OCW_MSG_GET_CHANNEL_DESCRIPTION = 0x008C, /* C->S {channel_id} */
    OCW_MSG_CHANNEL_DESCRIPTION     = 0x008D, /* S->C {channel_id, description} */
    OCW_MSG_REVOKE_SESSION          = 0x008E, /* C->S {session_id}: sign one of your devices out */
    OCW_MSG_SET_NOTIFY_PREF  = 0x0090, /* C->S, set a channel's notification level (REQ-130) */
    /* 0x0091 was SET_DND, REQ-131's single quiet window. REQ-136 replaced it
     * with a schedule (0x00CC) that states ALLOWED hours, so the op is retired
     * rather than redefined: the same number meaning the opposite thing is how a
     * client and a daemon agree loudly and behave differently. */
    OCW_MSG_LIST_NOTIFY_PREFS= 0x0092, /* C->S, request all notification settings */
    OCW_MSG_NOTIFY_PREFS     = 0x0093, /* S->C, DND + per-channel levels (also a sync push) */
    OCW_MSG_SET_CLIENT_SETTING  = 0x0094, /* C->S, upsert a synced client setting (empty value = delete) */
    OCW_MSG_LIST_CLIENT_SETTINGS= 0x0095, /* C->S, request a client_type bucket's settings */
    OCW_MSG_CLIENT_SETTINGS     = 0x0096, /* S->C, a bucket snapshot (also a device-sync push) */
    OCW_MSG_STORAGE_STATUS_REQ  = 0x0097, /* C->S, owner/admin: ask for storage usage (REQ-214) */
    OCW_MSG_STORAGE_STATUS      = 0x0098, /* S->C, usage + policy + what maintenance reclaimed */
    OCW_MSG_AUDIT_QUERY         = 0x0099, /* C->S, owner/admin: page the audit log (REQ-251) */
    OCW_MSG_AUDIT_PAGE          = 0x009A, /* S->C, a page of entries, newest first */
    OCW_MSG_CALL_JOIN        = 0x00A0, /* C->S, join a call this user is invited to (REQ-150/301) */
    OCW_MSG_CALL_LEAVE       = 0x00A1, /* C->S, leave the call */
    OCW_MSG_CALL_JOINED      = 0x00A2, /* S->C, to the joiner: UDP endpoint/token, slot, epoch, roster */
    OCW_MSG_CALL_ROSTER      = 0x00A3, /* S->C, to participants: roster and epoch changed */
    OCW_MSG_CALL_INVITE      = 0x00A4, /* C->S, a participant invites more people (REQ-302) */
    OCW_MSG_CALL_DECLINE     = 0x00A5, /* C->S, an invitee declines */
    OCW_MSG_CALL_END         = 0x00A6, /* C->S, the starter ends the call for everyone */
    OCW_MSG_CALL_STATE       = 0x00A7, /* S->C, a call as the Calls section lists it (REQ-303) */
    OCW_MSG_CALL_KEY         = 0x00A8, /* C->S, a participant's media key sealed to each other (ARCH-113) */
    OCW_MSG_CALL_KEY_FOR     = 0x00A9, /* S->C, one sealed media key, from its sender */
    OCW_MSG_CALL_SHARE       = 0x00AA, /* C->S, start or stop sharing a screen in the call (REQ-161) */
    OCW_MSG_CALL_MEDIA       = 0x00AB, /* both ways: a media packet over the connection, when UDP cannot reach the relay */
    OCW_MSG_CALL_CAMERA      = 0x00AC, /* C->S, turn this participant's camera on or off in the call (REQ-160) */
    OCW_MSG_CALL_VIDEO_SUB   = 0x00AD, /* C->S, whose cameras the relay sends this participant (REQ-160) */
    OCW_MSG_CALL_SHARE_SUB   = 0x0186, /* C->S, whose shared screen the relay sends this participant (REQ-161) */
    OCW_MSG_CALL_START       = 0x00AE, /* C->S, start a call with a subject and invitees, and join it (CALLS.md §1) */
    OCW_MSG_CALL_SUBJECT     = 0x00AF, /* C->S, rename the call (CALLS.md §1) */
    OCW_MSG_REGISTER_DEVICE_TOKEN   = 0x00B0, /* C->S, register a mobile push token (REQ-132) */
    OCW_MSG_UNREGISTER_DEVICE_TOKEN = 0x00B1, /* C->S, drop a push token (logout / token change) */
    OCW_MSG_DEVICE_TOKEN_ACK        = 0x00B2, /* S->C, register/unregister acknowledged */
    OCW_MSG_CALL_HISTORY     = 0x00B4, /* C->S, a page of this user's calls, newest first (CALLS.md §1) */
    OCW_MSG_CALL_HISTORY_PAGE = 0x00B5, /* S->C, the page */
    OCW_MSG_CALL_DETAIL      = 0x00B6, /* C->S, one call's page, for its invitees */
    OCW_MSG_CALL_PAGE        = 0x00B7, /* S->C, the call's page: people, times, timeline, recordings, transcript */
    OCW_MSG_CALL_DELETE      = 0x00B8, /* C->S, delete a call's transcript (an admin) or a recording (its starter, an admin) */
    OCW_MSG_CALL_DELETED     = 0x00B9, /* S->C, it is gone */
    OCW_MSG_CALL_RECORD      = 0x00BA, /* C->S, start or stop recording the call (CALLS.md §8) */
    /* S->C, to the SENDER ONLY: names in the message that are people here but
     * are not in this channel, so the mention notified nobody (REQ-287). Not an
     * ERROR frame: nothing failed, the message was accepted and stored — it is a
     * notice about a consequence the sender cannot otherwise see, because the
     * highlight is syntactic and renders the same either way. */
    OCW_MSG_MENTION_UNRESOLVED      = 0x00B3,
    /* Drafts (REQ-223, ARCH-101). DRAFT is deliberately BOTH the streamed list
     * entry and the device-sync push, exactly as CLIENT_SETTINGS doubles as
     * snapshot and push: one frame the client folds the same way whatever
     * prompted it, rather than two that can disagree. */
    OCW_MSG_SET_DRAFT        = 0x00C0, /* C->S, upsert a draft (empty body = delete) */
    OCW_MSG_LIST_DRAFTS      = 0x00C1, /* C->S, all of my drafts */
    OCW_MSG_DRAFT            = 0x00C2, /* S->C, one draft: a list entry AND the sync push */
    OCW_MSG_DRAFTS           = 0x00C3, /* S->C, terminator */
    /* Scheduled messages (REQ-224, ARCH-102). SCHEDULED is the list entry AND
     * the push, as DRAFT is — same reasoning, one frame the client folds one
     * way. `state` carries the outcome, including a failure the author must be
     * told about rather than a row that quietly disappears. */
    OCW_MSG_SCHEDULE_MESSAGE = 0x00C4, /* C->S, hold this until send_at_ms */
    OCW_MSG_LIST_SCHEDULED   = 0x00C5, /* C->S, everything I have waiting */
    OCW_MSG_CANCEL_SCHEDULED = 0x00C6, /* C->S, drop one before it fires */
    OCW_MSG_UPDATE_SCHEDULED = 0x00C7, /* C->S, change its time or its text */
    OCW_MSG_SCHEDULED        = 0x00C8, /* S->C, one row: list entry AND push */
    OCW_MSG_SCHEDULED_LIST   = 0x00C9, /* S->C, terminator */
    /* Pausing notifications (REQ-278). Slack's `dnd.setSnooze` — the MANUAL,
     * one-shot half — deliberately named apart from the recurring schedule at
     * 0x0091: two mechanisms, two ways to cancel, and cancelling one has never
     * cancelled the other. A separate frame rather than a field on NOTIFY_PREFS
     * because that frame ends in a repeated list, so anything added to its fixed
     * part shifts every entry. */
    OCW_MSG_SET_SNOOZE       = 0x00CA, /* C->S, pause for N minutes from now (0 = end it) */
    OCW_MSG_SNOOZE           = 0x00CB, /* S->C, to that user's own connections: when it ends */
    /* The recurring SCHEDULE (REQ-136), the pause's opposite number: planned
     * rather than manual, and stating when notifications are ALLOWED. */
    OCW_MSG_SET_SCHEDULE     = 0x00CC, /* C->S, mode + base window + per-weekday rows */
    OCW_MSG_SCHEDULE         = 0x00CD, /* S->C, self only: the same, as stored */
    /* Keywords and priority people (REQ-135) — the recipient's own lists. */
    OCW_MSG_SET_KEYWORDS     = 0x00CE, /* C->S, replace my keyword list wholesale */
    OCW_MSG_SET_PRIORITY     = 0x00CF, /* C->S, replace my priority-people list */
    OCW_MSG_ALERT_PREFS      = 0x00D0, /* S->C, self only: both lists, as stored */
    /* Threads I am in, across channels (REQ-062, ARCH-104). Every existing thread
     * op is scoped to ONE parent; this is the aggregate Slack's Threads view
     * needs, and the only one that can answer "what have I missed" without
     * visiting every channel. */
    OCW_MSG_LIST_THREADS     = 0x00D1, /* C->S, {filter} 0 all / 1 unread only */
    OCW_MSG_THREAD_SUMMARY   = 0x00D2, /* S->C, one thread (streamed) */
    OCW_MSG_THREADS          = 0x00D3, /* S->C, terminator */
    OCW_MSG_SET_THREAD_FOLLOW= 0x00D4, /* C->S, follow/unfollow one thread */
    OCW_MSG_MARK_THREAD_READ = 0x00D5, /* C->S, its replies are read up to here */
    /* The client's current UTC offset, sent on every connect (ARCH-103). A
     * per-weekday quiet-hours schedule is evaluated on the user's local calendar
     * day, and only the client knows the zone — but the offset it implies moves
     * with travel and with daylight saving, so it cannot be captured once when
     * the schedule is edited and then trusted. Its own frame rather than a field
     * on SET_SCHEDULE because refreshing the offset must not require, or rewrite,
     * a schedule. */
    OCW_MSG_SET_TZ_OFFSET    = 0x00D6, /* C->S, minutes east of UTC, right now */
    /* A link unfurl (REQ-222, ARCH-105): the fetched title + description of a
     * URL in a message. Arrives asynchronously after the BROADCAST — when the
     * fetch completes, or never — and is REPLAYED on backfill, because state
     * that only travels on a live fan-out disappears on reload (the defect
     * class the reaction and pin replays exist to prevent). Adding a frame
     * needs no protocol-version bump: a peer that does not know it never
     * sends or expects it. */
    OCW_MSG_UNFURL           = 0x00D7, /* S->C, a URL's fetched preview */
    OCW_MSG_FORWARD          = 0x00D9, /* S->C, a forwarded message's source (REQ-057) */
    /* An action (REQ-058, ARCH-115): the daemon's record that a message
     * describes what its author is doing. Follows the BROADCAST, THREAD_REPLY,
     * MSG_EDITED or MSG_RESTORED it belongs to, and is replayed on backfill,
     * history and LIST_THREAD, as FORWARD is. text_len 0 says the message is
     * not (or no longer) an action. */
    OCW_MSG_ACTION           = 0x00FC, /* S->C, a message's action */
    /* A video message's media facts (REQ-162, ARCH-110): after both uploads and
     * before the SEND that links the video, the client names the poster and
     * reports the duration and size. The daemon checks what it can — owner,
     * type, byte cap, bounds — and stores the rest as display facts. */
    OCW_MSG_ATTACH_MEDIA_SET = 0x00DA, /* C->S, mark an upload as a video message */
    OCW_MSG_ATTACH_MEDIA_OK  = 0x00DB, /* S->C, accepted */
    /* Read-aloud (REQ-291-295, ARCH-111, docs/details/READ-ALOUD.md §6). TTS_INFO after
     * authentication says whether this daemon speaks messages and in which
     * voices; a client that never receives it shows nothing of the feature.
     * AUDIO_* then fetch one message's speech, on the shape of the attachment
     * download (ARCH-69) — the same gate, backpressure and chunking, over a
     * rendering the daemon made and cached rather than a file someone uploaded. */
    OCW_MSG_TTS_INFO         = 0x00DC, /* S->C, read-aloud availability and voices */
    OCW_MSG_AUDIO_GET        = 0x00DD, /* C->S, the speech of one message */
    OCW_MSG_AUDIO_INFO       = 0x00DE, /* S->C, its duration and size */
    OCW_MSG_AUDIO_CHUNK      = 0x00DF, /* S->C, a slice of the rendering */
    OCW_MSG_AUDIO_END        = 0x00E0, /* S->C, the whole rendering is sent */
    OCW_MSG_CAPABILITIES     = 0x00E1, /* S->C, the features this daemon offers, by name */
    OCW_MSG_VOICE_PREVIEW_GET = 0x00E2, /* C->S, hear a voice say its sample sentence */
    /* Voice input (REQ-296-300, ARCH-112). The client sends a segment of speech it
     * has cut at a pause; in push to talk the daemon answers with the words, in
     * free talk it posts them as the speaker through the ordinary send path. */
    OCW_MSG_STT_INFO         = 0x00E3, /* S->C, the recognizer, its language and segment cap */
    OCW_MSG_STT_BEGIN        = 0x00E4, /* C->S, a segment: mode, target, token, length */
    OCW_MSG_STT_CHUNK        = 0x00E5, /* C->S, a slice of its samples */
    OCW_MSG_STT_END          = 0x00E6, /* C->S, the whole segment is sent */
    OCW_MSG_STT_TEXT         = 0x00E7, /* S->C, what was said, and the message it became */
    /* User groups (REQ-307-309, ARCH-114): a named set of people with an
     * @handle. Owners and admins manage them; everyone sees them, since a
     * composer offers them and a profile lists them. A channel can take a group
     * as a member -- by reference, so the group's later changes follow. */
    OCW_MSG_LIST_GROUPS          = 0x00E8, /* C->S, every group, as GROUP_INFO frames then GROUPS_END */
    OCW_MSG_CREATE_GROUP         = 0x00E9, /* C->S, owner/admin */
    OCW_MSG_UPDATE_GROUP         = 0x00EA, /* C->S, owner/admin: handle, name, description */
    OCW_MSG_DELETE_GROUP         = 0x00EB, /* C->S, owner/admin */
    OCW_MSG_GROUP_ADD_MEMBERS    = 0x00EC, /* C->S, owner/admin */
    OCW_MSG_GROUP_REMOVE_MEMBERS = 0x00ED, /* C->S, owner/admin */
    OCW_MSG_GROUP_INFO           = 0x00EE, /* S->C, one group whole: listed, and pushed to all on a change */
    OCW_MSG_GROUP_DELETED        = 0x00EF, /* S->C, pushed to all */
    OCW_MSG_GROUPS_END           = 0x00F0, /* S->C, terminator of a LIST_GROUPS answer */
    OCW_MSG_CHANNEL_ADD_GROUP    = 0x00F1, /* C->S, any member of the channel */
    OCW_MSG_CHANNEL_REMOVE_GROUP = 0x00F2, /* C->S, any member of the channel */
    OCW_MSG_CHANNEL_GROUPS       = 0x00F3, /* S->C, the groups a channel has, beside its CHANNEL_INFO */
    OCW_MSG_CHANNEL_VIA_GROUP    = 0x00F4, /* S->C, after a LIST_MEMBERS answer: who is in only through a group */
    /* S->C, to the SENDER ONLY, right after MENTION_UNRESOLVED when a message
     * reached fewer people than it named -- a group larger than the notice's
     * eight names: how many it could not reach in all (REQ-308). */
    OCW_MSG_MENTION_UNRESOLVED_MORE = 0x00F5,
    /* The daemon's critical failures, for owners and admins only (REQ-263):
     * how many are unacknowledged and how many still hold, pushed at sign-in and
     * on every change; the entries, asked for; and an acknowledgement. */
    OCW_MSG_ALERTS_SUMMARY       = 0x00F6, /* S->C, owner/admin */
    OCW_MSG_ALERTS_LIST          = 0x00F7, /* C->S, owner/admin */
    OCW_MSG_ALERTS               = 0x00F8, /* S->C, the answer: newest first */
    OCW_MSG_ALERT_ACK            = 0x00F9, /* C->S, owner/admin: one entry, or 0 for every one */
    /* A delete taken back (REQ-052): the person who deleted a message asks, for
     * a short while after, and every member is told it is back -- the message
     * whole, in BROADCAST's layout, replacing its tombstone. */
    OCW_MSG_RESTORE              = 0x00FA, /* C->S { channel_id, message_id } */
    OCW_MSG_MSG_RESTORED         = 0x00FB, /* S->C, BROADCAST's layout */
    /* A summary of a channel or DM (REQ-310, ARCH-116, SUMMARIES.md): the
     * client names the span -- unread, the last seven days, a range, the daily
     * recap -- and the daemon answers once it is built, which on a small
     * machine may take minutes. Only when the "summarize" capability was sent. */
    OCW_MSG_SUMMARIZE            = 0x00FD, /* C->S */
    OCW_MSG_SUMMARY              = 0x00FE, /* S->C, the answer to one SUMMARIZE */
    OCW_MSG_SUMMARY_QUEUED       = 0x0100, /* S->C, where one SUMMARIZE is in the queue */
    /* A summary is the asker's, not the connection's: they may stop watching
     * it (DETACH: "notify me", or the pane closed) and be told when it is
     * ready (READY, on every connection they have, and again at sign-in until
     * seen), or cancel it. A notice is opened (OPEN, answered by SUMMARY with
     * the summary as it was made) or dismissed. */
    OCW_MSG_SUMMARY_DETACH       = 0x0101, /* C->S { req_id } */
    OCW_MSG_SUMMARY_CANCEL       = 0x0102, /* C->S { req_id } */
    OCW_MSG_SUMMARY_READY        = 0x0103, /* S->C, a notice */
    OCW_MSG_SUMMARY_OPEN         = 0x0104, /* C->S { req_id, notice_id } */
    OCW_MSG_SUMMARY_DISMISS      = 0x0105, /* C->S { notice_id } */
    /* The daemon's build id, so a client can say which build it is talking to
     * (a person reporting a problem reads both off one screen). After
     * WORKSPACE_INFO, signed in only: an address does not learn a build. */
    OCW_MSG_SERVER_BUILD         = 0x0106, /* S->C { build } */
    /* Private DMs (PRIVATE-DM.md): a Noise handshake and then ratchet messages
     * between two devices, relayed as bytes the daemon cannot read. Sent only to
     * a daemon that offers OCW_CAP_PDM. */
    OCW_MSG_PDM_OPEN             = 0x0107, /* C->S { peer, handshake 1 } */
    OCW_MSG_PDM_OPENED           = 0x0108, /* S->C { pdm, peer }, to the opener */
    OCW_MSG_PDM_INVITE           = 0x0109, /* S->C { pdm, from, handshake 1 }, to the peer's devices */
    OCW_MSG_PDM_HS               = 0x010A, /* C->S { pdm, handshake 2 or 3 } */
    OCW_MSG_PDM_HS_FOR           = 0x010B, /* S->C { pdm, handshake 2 or 3 }, to the other device */
    OCW_MSG_PDM_SEND             = 0x010C, /* C->S { pdm, header, ciphertext } */
    OCW_MSG_PDM_MSG              = 0x010D, /* S->C { pdm, header, ciphertext }, to the other device */
    OCW_MSG_PDM_END              = 0x010E, /* C->S and S->C { pdm, reason } */
    /* Polls (REQ-225, ARCH-119). A poll is a message whose body is its
     * question; POST_POLL makes both at once and is answered as SEND (or
     * SEND_REPLY, with a parent) is. POLL follows the message's ACTION live,
     * goes out again on every vote, and is replayed on backfill and history. */
    OCW_MSG_POST_POLL            = 0x010F, /* C->S, a new poll in a channel, DM or thread */
    OCW_MSG_VOTE                 = 0x0110, /* C->S, my whole selection, replacing what I had */
    OCW_MSG_POLL                 = 0x0111, /* S->C, a poll's definition and tallies */
    OCW_MSG_LIST_POLL_VOTERS     = 0x0112, /* C->S, who picked what */
    OCW_MSG_POLL_VOTERS          = 0x0113, /* S->C, the answer; refused for an anonymous poll */
    OCW_MSG_EDIT_POLL            = 0x0114, /* C->S, the author changes a poll: options and settings until the first vote */
    OCW_MSG_DEACTIVATE_SELF      = 0x0115, /* C->S, no payload: deactivate my own account, as a removal does */
    OCW_MSG_GET_PROFILE          = 0x0116, /* C->S, a member's whole profile, 0 for mine: answered with PROFILE_INFO */
    OCW_MSG_SET_COLLAPSED        = 0x0117, /* C->S, fold a message away for me, or open it again */
    OCW_MSG_COLLAPSED_UPDATED    = 0x0118, /* S->C, to my connections: a message folded or opened; and replayed */
    OCW_MSG_WORKSPACE_SETTINGS   = 0x0119, /* S->C, read-only: the workspace settings clients act on, after WORKSPACE_INFO */
    OCW_MSG_READ_RECEIPTS        = 0x011A, /* both: whether I share my read receipts; C->S sets or asks, S->C tells */
    /* Follow every thread in a conversation (REQ-282): the answer is the
     * setter's NOTIFY_PREFS, to each of their connections. */
    OCW_MSG_SET_CHANNEL_THREAD_FOLLOW = 0x011B, /* C->S {channel_id, on} */
    /* Moving a message, or a whole thread, to another channel or into a
     * thread (REQ-053). Its id, history and replies go with it. */
    OCW_MSG_MOVE_MESSAGE         = 0x011C, /* C->S {message_id, dest_channel_id, dest_parent_id, leave_marker} */
    OCW_MSG_MESSAGE_MOVED        = 0x011D, /* S->C {message_id, from_channel, to_channel, to_parent, count} */
    OCW_MSG_FIND_AT_TIME         = 0x011E, /* C->S, the message at a time in a conversation or thread */
    OCW_MSG_FOUND_AT_TIME        = 0x011F, /* S->C, its answer: the first at or after it, else the last before */
    OCW_MSG_USAGE_REQ            = 0x0120, /* C->S, owner/admin: the workspace's usage over the last days */
    OCW_MSG_USAGE                = 0x0121, /* S->C, active members by day and week, messages by day, busiest channels */
    OCW_MSG_SET_USER_MUTE        = 0x0130, /* C->S, mute or unmute one person, for me alone */
    OCW_MSG_MUTED_USERS          = 0x0131, /* S->C, to my connections: everyone I have muted, at sign-in and on change */
    OCW_MSG_SET_BLOCK            = 0x0132, /* C->S, block or unblock one person, for me alone */
    OCW_MSG_BLOCKS               = 0x0133, /* S->C, to my connections: whom I block, and who may start a DM with me */
    OCW_MSG_LIST_BLOCKS          = 0x0134, /* C->S, owner/admin: every block in the workspace */
    OCW_MSG_BLOCK_LIST           = 0x0135, /* S->C, the answer: blocker, blocked and since, per block */
    OCW_MSG_SET_DM_PRIVACY       = 0x0136, /* C->S, who may start a new direct conversation with me */
    OCW_MSG_SET_PROFILE_FIELD    = 0x0137, /* C->S, owner/admin: add, rename or delete one of the workspace's profile fields */
    OCW_MSG_PROFILE_FIELDS       = 0x0138, /* S->C, the workspace's profile fields: at sign-in, and to everyone on a change */
    OCW_MSG_SET_PROFILE_FIELD_VALUE = 0x0139, /* C->S, my value for one profile field; empty clears it */
    OCW_MSG_SET_OUT_OF_OFFICE    = 0x013A, /* C->S, my out-of-office span and message; an end of 0 or past clears it */
    OCW_MSG_CHANNEL_ADD_MANAGER    = 0x013B, /* C->S, a manager, admin or owner names a member of the channel its manager */
    OCW_MSG_CHANNEL_REMOVE_MANAGER = 0x013C, /* C->S, and takes the role from any manager, the creator included */
    OCW_MSG_RENAME_EMOJI         = 0x013D, /* C->S, a custom emoji's new name; the old one stays as an alias */
    /* The export of a video message (ARCH-135): an H.264 + MP3 copy, made by the
     * daemon when its operator turned it on, and downloaded as an attachment is. */
    OCW_MSG_EXPORT_GET           = 0x013E, /* C->S, the playable copy of a video message */
    OCW_MSG_EXPORT_INFO          = 0x013F, /* S->C, its duration and size */
    OCW_MSG_EXPORT_CHUNK         = 0x0140, /* S->C, a slice of the copy */
    OCW_MSG_EXPORT_END           = 0x0141, /* S->C, the whole copy is sent */
    /* Image previews (ARCH-137): a smaller copy of an image attachment, made by
     * the daemon at upload, at one of two rungs. Downloaded as an attachment is,
     * on frames of their own so a preview and the original are never mistaken
     * for each other. New frames, so no version bump. */
    OCW_MSG_PREVIEW_BEGIN        = 0x0142, /* C->S, a rung of an attachment's preview */
    OCW_MSG_PREVIEW_INFO         = 0x0143, /* S->C, its size, dimensions and type */
    OCW_MSG_PREVIEW_CHUNK        = 0x0144, /* S->C, a slice of the preview */
    OCW_MSG_PREVIEW_END          = 0x0145, /* S->C, the whole preview is sent */
    /* Agents and their tokens (docs/details/MCP.md §3.1, §10):
     * an owner's or admin's. A token is answered once, to the connection that
     * minted it, and never listed. New frames, so no version bump. */
    OCW_MSG_CREATE_AGENT         = 0x0146, /* C->S, an agent, and its first token */
    OCW_MSG_AGENT_TOKEN          = 0x0147, /* S->C, a token minted: shown once */
    OCW_MSG_REMOVE_AGENT         = 0x0148, /* C->S, an agent, its tokens and its memberships */
    OCW_MSG_MINT_AGENT_TOKEN     = 0x0149, /* C->S, another token for an agent */
    OCW_MSG_LIST_AGENT_TOKENS    = 0x014A, /* C->S, an agent's tokens */
    OCW_MSG_AGENT_TOKEN_LIST     = 0x014B, /* S->C, the list: never a token */
    OCW_MSG_REVOKE_AGENT_TOKEN   = 0x014C, /* C->S, revoke one token */
    /* A person's own AI clients (docs/details/AUTH.md §8.13): the code an
     * authorize page shows, looked up and approved or declined in the app, and
     * the connections it made, listed and revoked -- one's own, or everyone's
     * for an owner or admin. Never a token. */
    OCW_MSG_CONNECTION_CODE      = 0x014D, /* C->S, the code a person typed: what is asking */
    OCW_MSG_CONNECTION_REQUEST   = 0x014E, /* S->C, the client and where it returns */
    OCW_MSG_CONNECTION_DECIDE    = 0x014F, /* C->S, approve (with a lifetime) or decline */
    OCW_MSG_CONNECTION_DECIDED   = 0x0150, /* S->C, done */
    OCW_MSG_LIST_CONNECTIONS     = 0x0151, /* C->S, one's own, or everyone's */
    OCW_MSG_CONNECTION_LIST      = 0x0152, /* S->C, the list */
    OCW_MSG_REVOKE_CONNECTION    = 0x0153, /* C->S, revoke one; answered with the list */
    /* Outgoing webhooks (docs/details/WEBHOOKS.md): an owner's or admin's. The
     * signing secret is answered once, to the connection that created the
     * webhook, and never listed. New frames, so no version bump. */
    OCW_MSG_CREATE_OUTGOING_WEBHOOK = 0x0154, /* C->S, a webhook: URL, events, channels */
    OCW_MSG_OUTGOING_WEBHOOK_SECRET = 0x0155, /* S->C, its signing secret, shown once */
    OCW_MSG_LIST_OUTGOING_WEBHOOKS  = 0x0156, /* C->S, the workspace's webhooks */
    OCW_MSG_OUTGOING_WEBHOOK_LIST   = 0x0157, /* S->C, the list: never a secret */
    OCW_MSG_SET_OUTGOING_WEBHOOK    = 0x0158, /* C->S, enable or disable one */
    OCW_MSG_DELETE_OUTGOING_WEBHOOK = 0x0159, /* C->S, delete one */
    /* A build's release notes, asked of the client's own daemon, which asks
     * central with its workspace credential (CLIENT.md, "What's new"). New
     * frames, so no version bump. */
    OCW_MSG_RELEASE_NOTES_GET       = 0x015A, /* C->S, the notes of a build id */
    OCW_MSG_RELEASE_NOTES           = 0x015B, /* S->C, central's answer: its status and body */
    /* A test harness's barrier (protocol 54): answered only with the daemon's
     * test hooks on, once every earlier frame of the connection is done. */
    OCW_MSG_SYNC                    = 0x015C, /* C->S, a token */
    OCW_MSG_SYNC_DONE               = 0x015D, /* S->C, the same token */
    /* A test harness's clock (protocol 55): answered only with the daemon's
     * test hooks on, once what the advance brought due is done. */
    OCW_MSG_CLOCK_ADVANCE           = 0x015E, /* C->S, a token and the ms to move */
    OCW_MSG_CLOCK_ADVANCE_DONE      = 0x015F, /* S->C, the same token */
    OCW_MSG_ADD_TO_DM               = 0x0160, /* C->S, people added to a DM, in place (ocw_add_to_dm) */
    /* Conversations left out of my search (REQ-081), mine alone, on every device. */
    OCW_MSG_SET_SEARCH_EXCLUDE      = 0x0161, /* C->S, leave one out, or put it back */
    OCW_MSG_SEARCH_EXCLUDED         = 0x0162, /* S->C, to my connections: all I left out, at sign-in and on change */
    /* An image's description, changed by its uploader, and the change told. */
    OCW_MSG_SET_ALT_TEXT            = 0x0163, /* C->S {attachment_id, alt} */
    OCW_MSG_ALT_TEXT                = 0x0164, /* S->C {channel_id, message_id, attachment_id, alt} */

    /* I opened this channel: stamps `last_visit_ms`, at most once an hour a
     * channel; nothing is answered (protocol 62). */
    OCW_MSG_CHANNEL_VISITED         = 0x0165, /* C->S, a channel_ref */

    /* A channel's bookmarks: its standing links, under its header. */
    OCW_MSG_LIST_BOOKMARKS          = 0x0168, /* C->S {channel_id} */
    OCW_MSG_BOOKMARKS               = 0x0169, /* S->C {channel_id, count, (id, title, address)...} */
    OCW_MSG_SET_BOOKMARK            = 0x016A, /* C->S {channel_id, bookmark_id (0 adds), title, address} */
    OCW_MSG_REMOVE_BOOKMARK         = 0x016B, /* C->S {channel_id, bookmark_id} */
    OCW_MSG_MOVE_BOOKMARK           = 0x016C, /* C->S {channel_id, bookmark_id, position} */

    /* An edited message's earlier versions (REQ-051, protocol 65). */
    OCW_MSG_GET_MESSAGE_VERSIONS    = 0x016D, /* C->S, a channel and a message */
    OCW_MSG_MESSAGE_VERSIONS        = 0x016E, /* S->C, its earlier versions, newest first */

    /* Reminders for oneself, another person or a channel (REQ-283, protocol 67). */
    OCW_MSG_SET_REMINDER            = 0x016F, /* C->S, add, change, delete or list */
    OCW_MSG_REMINDERS               = 0x0170, /* S->C, the creator's own, whole */

    /* Files a delete detached, while they are kept (REQ-052, protocol 70). */
    OCW_MSG_LIST_DELETED_FILES      = 0x0171, /* C->S, empty */
    OCW_MSG_DELETED_FILES           = 0x0172, /* S->C, those the asker may restore */
    OCW_MSG_RESTORE_FILE            = 0x0173, /* C->S, one of them, posted again */

    /* Workspace linkifiers (MARKDOWN.md §4, protocol 72). */
    OCW_MSG_SET_LINKIFIER           = 0x0174, /* C->S, owner or admin: add, change or delete one */
    OCW_MSG_LINKIFIERS              = 0x0175, /* S->C, the list: after sign-in, and to everyone on a change */

    /* A DM or group DM put out of one person's sidebar until a message comes. */
    OCW_MSG_SET_CLOSED              = 0x0176, /* C->S {channel_id, closed} */
    OCW_MSG_CONVERSATION_CLOSED     = 0x0177, /* S->C {channel_id, closed}, to the person's connections */

    /* A DM or group DM turned into a private channel, everyone in it agreeing. */
    OCW_MSG_PROPOSE_DM_CONVERSION   = 0x0178, /* C->S {channel_id, name} */
    OCW_MSG_ANSWER_DM_CONVERSION    = 0x0179, /* C->S {channel_id, agree} */
    OCW_MSG_WITHDRAW_DM_CONVERSION  = 0x017A, /* C->S {channel_id} */
    OCW_MSG_DM_CONVERSION           = 0x017B, /* S->C {channel_id, proposed_by (0 none), name, count, agreed...} */
    OCW_MSG_HEAVY_QUEUED            = 0x017C, /* S->C, a render or export waiting for memory */
    OCW_MSG_SET_TODO                = 0x017D, /* C->S, add, edit, delete, done or not done one of my to-dos */
    OCW_MSG_TODO_ITEM               = 0x017E, /* S->C, one of my to-dos (streamed, or one changed) */
    OCW_MSG_TODOS                   = 0x017F, /* S->C, the end of my to-dos, and their number */
    OCW_MSG_RECAP_SET               = 0x0180, /* C->S, a person's daily recap, whole */
    OCW_MSG_RECAP                   = 0x0181, /* S->C, the same, as stored */

    /* A person's own file folders (REQ-143). */
    OCW_MSG_LIST_FILE_FOLDERS       = 0x0182, /* C->S, my folders */
    OCW_MSG_SET_FILE_FOLDER         = 0x0183, /* C->S, make, rename, delete or move one */
    OCW_MSG_FILE_FOLDER_ITEM        = 0x0184, /* C->S, a file put in a folder or taken out */
    OCW_MSG_FILE_FOLDERS            = 0x0185, /* S->C, all my folders, to every connection of mine */

    /* A call's transcript (protocol 84, REQ-306): started, consented to and
     * stopped by its participants, and its state told to each of them. */
    OCW_MSG_CALL_TRANSCRIBE         = 0x0187, /* C->S, start, stop, allow or refuse */
    OCW_MSG_CALL_TRANSCRIPTION      = 0x0188, /* S->C, whether it runs, who started it, who consents */
    /* One channel's CHANNEL_INFO, to the asker alone: who made it and who
     * manages it, which CHANNEL_LIST does not carry (REQ-036b). */
    OCW_MSG_GET_CHANNEL_INFO        = 0x0189, /* C->S {channel_id} */
    /* Search channels (protocol 89, SEARCH-CHANNELS.md). */
    OCW_MSG_CREATE_SEARCH_CHANNEL   = 0x018A, /* C->S, a name, a query and a scope */
    OCW_MSG_SET_SEARCH_QUERY        = 0x018B, /* C->S, the creator's new query */
    OCW_MSG_SEARCH_CHANNEL_INFO     = 0x018C, /* S->C, a search channel's query, scope and creator */
    /* A channel's feeds (REQ-403). */
    OCW_MSG_LIST_CHANNEL_FEEDS      = 0x01C0, /* C->S, a channel's feeds */
    OCW_MSG_SET_CHANNEL_FEED        = 0x01C1, /* C->S, a feed added or removed */
    OCW_MSG_CHANNEL_FEEDS           = 0x01C2, /* S->C, a channel's feeds: to the asker, and on a change to its members */
    /* Who can see a file (REQ-143). */
    OCW_MSG_FILE_ACCESS             = 0x01C3, /* C->S {attachment_id} */
    OCW_MSG_FILE_ACCESS_INFO        = 0x01C4, /* S->C, where it was posted and how many can read it there */
    /* Someone your invitation brought in has joined (protocol 93). */
    OCW_MSG_INVITEE_JOINED          = 0x01C5, /* S->C {user_id}, to the inviter's connections */
    OCW_MSG_EDIT_SNIPPET            = 0x01C6, /* C->S, a snippet's new text put on its message */
    OCW_MSG_SNIPPET_EDITED          = 0x01C7, /* S->C, to the conversation: the snippet as it is now */
    OCW_MSG_GET_SIDEBAR_SUGGESTIONS = 0x01C8, /* C->S, empty */
    OCW_MSG_SIDEBAR_SUGGESTIONS     = 0x01C9, /* S->C, sections my sidebar could have, at most three */
    OCW_MSG_CALL_CAPTION            = 0x01CA, /* S->C, to the call: a line of its transcript as it is heard */
    OCW_MSG_SET_EMAIL_PREFS         = 0x01CB, /* C->S, my email settings, all of them */
    OCW_MSG_EMAIL_PREFS             = 0x01CC, /* S->C, them, and what the server and the workspace allow */
    OCW_MSG_MAIL_ADDRESS            = 0x01CD, /* C->S, show, turn on, renew or turn off an email address */
    OCW_MSG_MAIL_ADDRESS_INFO       = 0x01CE, /* S->C, the address as it is */
    OCW_MSG_OPEN_EMAIL_CONVERSATION = 0x01CF, /* C->S, write to an address outside; answered CHANNEL_INFO */
    OCW_MSG_PREVIEW_PAGE         = 0x01D0, /* C->S, one page of a PDF */
    OCW_MSG_PREVIEW_PAGE_INFO    = 0x01D1, /* S->C, that page's size, and how many there are */
    /* Apps (docs/details/APPS.md §9), an owner's or admin's. */
    OCW_MSG_APP_UPLOAD           = 0x01D2, /* C->S, a piece of a package: when the last arrives it waits for approval */
    OCW_MSG_LIST_APPS            = 0x01D3, /* C->S, empty */
    OCW_MSG_APP_INFO             = 0x01D4, /* S->C, one install or upload waiting */
    OCW_MSG_APPS_END             = 0x01D5, /* S->C, the list is whole */
    OCW_MSG_DECIDE_APP           = 0x01D6, /* C->S, an upload approved or declined */
    OCW_MSG_UNINSTALL_APP        = 0x01D7, /* C->S, an install ended */
    OCW_MSG_APP_SECRETS          = 0x01D8, /* S->C, an install's secrets: shown once, to the approver */
    OCW_MSG_SET_APP_RUNTIME      = 0x01D9, /* C->S, an in-workspace app's runtime on or off */
    OCW_MSG_APP_DELEGATE         = 0x01DA, /* C->S, the delegate keys listed, one added or removed */
    OCW_MSG_APP_DELEGATES        = 0x01DB, /* S->C, the delegate keys */
    OCW_MSG_APP_REFUSED          = 0x01DC, /* S->C, why an app or a key was refused */
    OCW_MSG_APP_CODE             = 0x01DD, /* C->S, an install by OAuth by its page's code: looked up, approved or declined */
    OCW_MSG_APP_CODE_INFO        = 0x01DE, /* S->C, the app that code names, and where it returns */
    OCW_MSG_EPHEMERAL            = 0x01DF, /* S->C, a message only this person sees, never stored */
    OCW_MSG_APP_COMMANDS_GET     = 0x01E0, /* C->S, the commands and shortcuts usable in a conversation */
    OCW_MSG_APP_COMMANDS         = 0x01E1, /* S->C, those */
    OCW_MSG_APP_RUN              = 0x01E2, /* C->S, a slash command or a shortcut run */
    OCW_MSG_MESSAGE_BLOCKS       = 0x01E3, /* S->C, a message's Block Kit, right behind the message */
    OCW_MSG_APP_ACTION           = 0x01E4, /* C->S, a button pressed, an option picked, a value set in an app's blocks */
    OCW_MSG_APP_VIEW             = 0x01E5, /* S->C, a modal opened, pushed, updated, closed or answered; the App Home tab */
    OCW_MSG_APP_VIEW_SUBMIT      = 0x01E6, /* C->S, a modal submitted, or closed */
    OCW_MSG_APP_HOME_GET         = 0x01E7, /* C->S, an app's Home tab opened */
    OCW_MSG_SET_APP_SECRET       = 0x01E8, /* C->S, an in-workspace app's secret set, or removed with no value */
    OCW_MSG_ROTATE_APP_HOOK      = 0x01E9, /* C->S, its inbound webhook address made anew */
    OCW_MSG_APP_HOOK             = 0x01EA, /* S->C, that address: shown once, to who asked */
    OCW_MSG_APP_LINKS_GET        = 0x01EB, /* C->S, the accounts connected to apps: one's own, or everyone's */
    OCW_MSG_APP_LINKS            = 0x01EC, /* S->C, those */
    OCW_MSG_APP_LINK_REVOKE      = 0x01ED, /* C->S, one ended */
    OCW_MSG_APP_OPTIONS_GET      = 0x01EE, /* C->S, an external select's options, for what was typed */
    OCW_MSG_APP_OPTIONS          = 0x01EF, /* S->C, those, or why there are none */
    OCW_MSG_ROTATE_APP_CLIENT_SECRET = 0x01F0, /* C->S, an external app's OAuth client secret made anew; APP_SECRETS */
    OCW_MSG_APP_GRANTS_GET       = 0x01F1, /* C->S, the apps that act as me (user tokens) */
    OCW_MSG_APP_GRANTS           = 0x01F2, /* S->C, those, each with its scopes */
    OCW_MSG_APP_GRANT_REVOKE     = 0x01F3, /* C->S, one ended: its token stops at once; APP_GRANTS */
    /* To-do lists in messages: made by a "/todo" body, worked by
     * these, and told as TODO, a list's whole state in one or more frames. */
    OCW_MSG_TODO_ADD             = 0x0122, /* C->S, a task added to a list */
    OCW_MSG_TODO_MARK            = 0x0123, /* C->S, a task marked done or not done */
    OCW_MSG_TODO_RENAME          = 0x0124, /* C->S, the author renames a list */
    OCW_MSG_TODO                 = 0x0125, /* S->C, a list's state, a range of its tasks per frame */
    OCW_MSG_LIST_USERS       = 0x0040, /* C->S, tenant user enumeration */
    OCW_MSG_USER_LIST        = 0x0041, /* S->C */
    OCW_MSG_SET_ROLE         = 0x0042, /* C->S (ARCH-60, REQ-030) */
    OCW_MSG_INVITE_USER      = 0x0043, /* C->S (REQ-033, tenant-level; owner/admin) */
    OCW_MSG_REMOVE_USER      = 0x0044, /* C->S (REQ-033, tenant-level; owner/admin) */
    OCW_MSG_USER_UPDATED     = 0x0045, /* S->C, ack/push for SET_ROLE + REMOVE_USER */
    OCW_MSG_INVITE_CREATED   = 0x0046, /* S->C, the minted invite token */
    /* 0x0047 was REDEEM_INVITE and 0x0049 CHANGE_PASSWORD: a password in a
     * frame. Retired, never reused; accounts are made and passwords changed on
     * the daemon's pages (AUTH.md §8.10). */
    OCW_MSG_SET_DISPLAY_NAME = 0x0048, /* C->S, change your own display name (REQ-020) */
    OCW_MSG_PROFILE_UPDATED  = 0x004A, /* S->C, a user's display name changed (also the self ack) */
    /* Invite management (REQ-026). The `invites` table has always carried
     * role, expires_at_ms and consumed_at_ms — nothing could READ them, so a minted
     * invite was write-only: no way to see what was outstanding or to revoke one.
     * No migration; two ops and a list frame. */
    OCW_MSG_LIST_INVITES     = 0x004B, /* C->S, outstanding invites (owner/admin) */
    OCW_MSG_INVITE_LIST      = 0x004C, /* S->C, the list (token HASHES only, never tokens) */
    OCW_MSG_REVOKE_INVITE    = 0x004D, /* C->S, revoke one by id */
    OCW_MSG_SET_EMAIL        = 0x004F, /* C->S, a local account's own address (unverified) */
    OCW_MSG_INVITE_REVOKED   = 0x004E, /* S->C, ack */
    OCW_MSG_SEARCH           = 0x0060, /* C->S (REQ-080) */
    OCW_MSG_SEARCH_RESULTS   = 0x0061, /* S->C */
    OCW_MSG_BACKFILL_REQUEST = 0x0030, /* C->S */
    OCW_MSG_BACKFILL_DONE    = 0x0031, /* S->C */
    OCW_MSG_ERROR            = 0x00FF  /* S->C */
} ocw_msg_type;

/* --- Reason codes (PROTOCOL.md §8.2) ------------------------------------ */

typedef enum {
    OCW_ERR_VERSION_TOO_OLD     = 1001,
    OCW_ERR_VERSION_TOO_NEW     = 1002,
    OCW_ERR_MALFORMED_FRAME     = 1003,
    OCW_ERR_FRAME_TOO_LARGE     = 1004,
    OCW_ERR_UNEXPECTED_MSG_TYPE = 1005,
    /* A post-handshake frame stamped with a version other than the one this
     * session negotiated. Distinct from VERSION_TOO_OLD/TOO_NEW, which answer a
     * HELLO and precede a session: this one says the peer already agreed and
     * then sent something else, so the disagreement is about a frame rather
     * than about the connection. Fatal — the negotiated layout is the only
     * basis on which the payload could be read at all. */
    OCW_ERR_VERSION_MISMATCH    = 1006,
    OCW_ERR_AUTH_REQUIRED       = 2001,
    OCW_ERR_AUTH_INVALID_TOKEN  = 2002,
    OCW_ERR_AUTH_RATE_LIMITED   = 2003,
    OCW_ERR_USER_LIMIT          = 2004, /* workspace at its registered-user cap (OPENCHIME_MANAGED_MAX_USERS) */
    OCW_ERR_AUTH_SOURCE_UNAVAILABLE = 2006, /* AUTH_BEGIN named a source this deployment does not offer, or cannot reach */
    OCW_ERR_AUTH_NOT_ALLOWED    = 2005, /* a valid identity that no join rule or invite admits (AUTH.md §8.4) */
    /* A device code's wait (AUTH.md §8.11), all non-fatal: not approved yet;
     * polled sooner than asked; gone (never was, expired, or already spent);
     * refused on the page. */
    OCW_ERR_AUTH_PENDING        = 2007,
    OCW_ERR_AUTH_SLOW_DOWN      = 2008,
    OCW_ERR_AUTH_EXPIRED        = 2009,
    OCW_ERR_AUTH_DENIED         = 2010,
    /* An emailed code for a person who signs in here with a provider: they use
     * that provider (AUTH.md §8.4). */
    OCW_ERR_AUTH_USE_PROVIDER   = 2011,
    /* A local account with no second step, where the workspace requires one: it
     * sets one up on the daemon's page first (AUTH.md §8.6). */
    OCW_ERR_AUTH_SETUP_REQUIRED = 2012,
    OCW_ERR_BODY_TOO_LARGE      = 3001,
    OCW_ERR_NOT_A_MEMBER        = 3002,
    OCW_ERR_UNKNOWN_CHANNEL     = 3003,
    OCW_ERR_SEND_RATE_LIMITED   = 3004,
    OCW_ERR_FORBIDDEN           = 3005, /* actor may not perform the action (role, or not the author) */
    OCW_ERR_LAST_OWNER          = 3006, /* would remove/demote the last owner (REQ-030) */
    OCW_ERR_UNKNOWN_MESSAGE     = 3007, /* no such message in the channel (edit/delete) */
    OCW_ERR_INVALID_CHANNEL     = 3008, /* bad channel name on CREATE_CHANNEL (empty/too long) */
    OCW_ERR_INVALID_REACTION    = 3009, /* empty/oversized emoji on REACT */
    OCW_ERR_ATTACHMENT_TOO_LARGE = 3010, /* upload exceeds MAX_ATTACHMENT_SIZE (REQ-140) */
    OCW_ERR_UNKNOWN_ATTACHMENT  = 3011, /* no such attachment, or not finalized (REQ-141) */
    OCW_ERR_STORAGE_FULL        = 3012, /* upload refused: below the DB reserve (REQ-216) */
    OCW_ERR_ATTACHMENT_GONE     = 3013, /* reclaimed by age or storage pressure (REQ-215/217), or not in the object store */
    OCW_ERR_INVALID_DEVICE_TOKEN = 3014, /* empty token or unknown platform on REGISTER_DEVICE_TOKEN */
    OCW_ERR_TRANSFER_PROTOCOL   = 3015, /* out-of-order/oversized chunk or bad transfer state */
    OCW_ERR_UNKNOWN_WEBHOOK     = 3016, /* no such (or disabled) incoming webhook token (REQ-170) */
    OCW_ERR_CHANNEL_EXISTS      = 3017, /* a channel of that name already exists (names are unique, case-insensitively) */
    OCW_ERR_TOO_MANY_PINS       = 3018, /* channel already holds OCW_MAX_PINS pins (REQ-230) */
    OCW_ERR_CHANNEL_ARCHIVED    = 3019, /* channel is archived: read-only (REQ-035) */
    OCW_ERR_INVALID_MESSAGE     = 3020, /* nothing to send: an empty body (REQ-224) */
    OCW_ERR_MEDIA_INVALID       = 3021, /* ATTACH_MEDIA_SET refused: kind, bounds, type or poster (REQ-164) */
    OCW_ERR_MEDIA_TOO_LARGE     = 3022, /* the video exceeds WORKSPACE_INFO's max_video_size (REQ-164) */
    OCW_ERR_NOT_RENDERABLE      = 3023, /* the message has nothing to say aloud (REQ-294) */
    OCW_ERR_TTS_UNAVAILABLE     = 3024, /* read-aloud is off, busy or the render failed (REQ-295) */
    OCW_ERR_CALL_UNAVAILABLE    = 3025, /* the audio relay is down and could not be restarted (REQ-150) */
    OCW_ERR_SEGMENT_TOO_LONG    = 3026, /* a voice-input segment exceeds the cap (REQ-298) */
    OCW_ERR_STT_UNAVAILABLE     = 3027, /* voice input is off, busy or recognition failed (REQ-300) */
    OCW_ERR_CALL_FULL           = 3028, /* the call is at the call cap (REQ-305) */
    OCW_ERR_NOT_CALL_STARTER    = 3029, /* only the call's starter may end it for everyone (REQ-301) */
    OCW_ERR_NOT_IN_CALL         = 3030, /* no such call, or the sender is not in it */
    OCW_ERR_INVITE_UNREDEEMABLE = 3031, /* an invite bound to an address, where no sign-in source here could spend it */
    OCW_ERR_GROUP_HANDLE_TAKEN  = 3032, /* a group, a person or a broadcast already answers to that @name (REQ-307) */
    OCW_ERR_UNKNOWN_GROUP       = 3033, /* no such group */
    OCW_ERR_MEMBER_VIA_GROUP    = 3034, /* in the channel through a group: leaving or removing them alone cannot (REQ-309) */
    OCW_ERR_INVALID_GROUP       = 3035, /* a handle, name or description out of bounds, or a group or channel at its cap */
    OCW_ERR_SIGNUP_LIMITED      = 3036, /* too many accounts made from one address in the hour (the sign-up page) */
    OCW_ERR_DEMO_LIMIT          = 3037, /* a public demo's daily limit (AUTH.md §8.12); the message says which */
    OCW_ERR_INVALID_POLL        = 3038, /* a poll's options or a vote out of bounds (REQ-225) */
    OCW_ERR_POLL_CLOSED         = 3039, /* the poll is past its deadline: no more votes (REQ-225) */
    OCW_ERR_POLL_HAS_VOTES      = 3040, /* a poll's options or settings, once anyone has voted (REQ-225) */
    OCW_ERR_TODO_NO_EDIT        = 3044, /* a message carrying a to-do list is not edited */
    OCW_ERR_TODO_INVALID        = 3045, /* a list's title or a task blank, too long, or no such task */
    OCW_ERR_TODO_DUPLICATE      = 3046, /* a task named as one already in the list */
    OCW_ERR_TODO_FULL           = 3047, /* a list already holding OCW_TODO_MAX_TASKS tasks */
    OCW_ERR_EDIT_WINDOW_CLOSED  = 3041, /* an author's edit or delete of their own message, past the workspace's window (REQ-051/052) */
    OCW_ERR_WORKSPACE_SENDER    = 3042, /* a message to the workspace's own sender, whose DMs nobody reads */
    OCW_ERR_CANNOT_MOVE         = 3043, /* a move that cannot be made: into or out of an encrypted DM, a thread's
                                        * root into a thread, into a thread elsewhere, or to where it already is */
    OCW_ERR_DM_REFUSED          = 3070, /* a new direct conversation this person does not take: never says why */
    OCW_ERR_INVALID_PROFILE_FIELD = 3071, /* a profile field without a label, past the cap, or a value too long or not a link */
    OCW_ERR_INVALID_OUT_OF_OFFICE = 3072, /* an out-of-office ending before it starts, or its message too long */
    OCW_ERR_EMOJI_ALIAS_LIMIT   = 3073, /* a rename past the old names an emoji, or the workspace, may keep */
    OCW_ERR_EXPORT_UNAVAILABLE  = 3074, /* no export here: not built in or turned off, or the person's or the daemon's queue is full (ARCH-135) */
    OCW_ERR_CALL_SUBJECT        = 3075, /* a call started, or renamed, without a subject, or with one too long (CALLS.md §1) */
    OCW_ERR_RECORDING_UNAVAILABLE = 3076, /* no recording here: not built in, turned off, a demo, or the recordings' space is used up (CALLS.md §8) */
    OCW_ERR_PREVIEW_MISSING     = 3077, /* the attachment has no preview at that rung: never made, or reclaimed; download the original (ARCH-137) */
    OCW_ERR_PREVIEW_RUNG        = 3078, /* PREVIEW_BEGIN named a rung that does not exist (ARCH-137) */
    OCW_ERR_UNKNOWN_SCOPE       = 3079, /* a token minted with a scope outside the catalog (docs/details/API.md §2) */
    OCW_ERR_TOO_MANY_TOKENS     = 3080, /* the agent already holds the most tokens it may (docs/details/MCP.md §3.1) */
    OCW_ERR_UNKNOWN_CODE        = 3081, /* no AI client is waiting on that approval code: unknown, expired or already used (AUTH.md §8.13) */
    OCW_ERR_UNKNOWN_CONNECTION  = 3082, /* no such AI-client connection, or not the caller's to revoke (AUTH.md §8.13) */
    OCW_ERR_BAD_LIFETIME        = 3083, /* a connection's lifetime other than never, 30, 90 or 365 days (AUTH.md §8.13) */
    OCW_ERR_CONNECTIONS_OFF     = 3084, /* the workspace does not let people connect AI clients (OPENCHIME_MCP_CONNECTIONS) */
    OCW_ERR_WEBHOOK_URL         = 3085, /* an outgoing webhook's URL is not https (docs/details/WEBHOOKS.md) */
    OCW_ERR_WEBHOOK_EVENT       = 3086, /* an outgoing webhook named an event it may not select */
    OCW_ERR_WEBHOOK_UNVERIFIED  = 3087, /* the endpoint did not answer the url_verification challenge */
    OCW_ERR_RELEASE_NOTES_UNAVAILABLE = 3088, /* the box is not connected to the OpenChime services, or central did not answer */
    OCW_ERR_EMOJI_LIMIT         = 3089, /* the workspace already holds OCW_MAX_CUSTOM_EMOJI custom emoji (REQ-072) */
    OCW_ERR_DM_EXISTS           = 3091, /* ADD_TO_DM: those people already have a conversation; its id is the context */
    OCW_ERR_INVALID_BOOKMARK    = 3095, /* a bookmark's title or address out of bounds or not a link, or a channel at its cap */
    OCW_ERR_INVALID_REMINDER    = 3092, /* a reminder with no text or time, a target that cannot be reminded, a bad repeat, or past the cap */
    OCW_ERR_POSTING_RESTRICTED  = 3096, /* a post where only the channel's managers and admins may post */
    OCW_ERR_INVALID_LINKIFIER   = 3093, /* a linkifier whose pattern or address cannot work, past the cap, or unknown */
    OCW_ERR_CALLS_RESTRICTED    = 3097, /* a call started from a channel whose call policy the starter does not meet */
    OCW_ERR_FOLDER_LIMIT        = 3098, /* OCW_MAX_FILE_FOLDERS folders, or OCW_MAX_FOLDER_FILES files in one */
    OCW_ERR_UNKNOWN_FOLDER      = 3099, /* no such folder of yours, or a name blank or over OCW_FOLDER_NAME_MAX */
    OCW_ERR_SHARE_LIMIT         = 3100, /* OCW_MAX_CALL_SHARERS people are sharing screens in the call already (REQ-161) */
    OCW_ERR_TOO_MANY_DRAFTS     = 3090, /* the conversation already holds OCW_MAX_NAMED_DRAFTS named drafts (REQ-223) */
    /* Search channels (protocol 89, SEARCH-CHANNELS.md): one is read-only, and
     * managed only as itself; a personal one has its creator alone; a person
     * holds at most OCW_MAX_SEARCH_CHANNELS. */
    OCW_ERR_SEARCH_CHANNEL      = 3101, /* not done to a search channel: a post, an archive, a rename... */
    OCW_ERR_SEARCH_PERSONAL     = 3102, /* a personal search channel takes no second member */
    OCW_ERR_SEARCH_LIMIT        = 3103, /* the creator holds OCW_MAX_SEARCH_CHANNELS already */
    OCW_ERR_SEARCH_QUERY        = 3104, /* the query is empty, too long, or not one search reads */
    OCW_ERR_FEED_LIMIT          = 3150, /* the channel already follows OCW_MAX_CHANNEL_FEEDS feeds */
    OCW_ERR_FEED_INVALID        = 3151, /* not an http(s) address of at most OCW_FEED_URL_MAX bytes, already followed, or no such feed */
    /* Send-time data-loss prevention (REQ-277, DLP.md): non-fatal, the
     * refused send's idempotency token or upload's id as the context. */
    OCW_ERR_DLP_BLOCKED         = 3152, /* the workspace's content check refused it; the message is its reason */
    OCW_ERR_DLP_UNAVAILABLE     = 3153, /* content checking could not be done, so it was not sent */
    OCW_ERR_WEBHOOK_LIMIT       = 3154, /* the workspace has OCW_OUTWH_LIST_MAX outgoing webhooks already */
    OCW_ERR_APP_REFUSED         = 3155, /* an app's package or its install refused; the frame says why (docs/details/APPS.md §9) */
    OCW_ERR_INTERNAL            = 9001
} ocw_reason_code;
/* What a reason code means, in words a person reads: the client shows this, not
 * the server's own text. NULL for a code this build does not know. */
const char *ocw_error_text(uint16_t code);

/* --- Codec result codes ------------------------------------------------- */

typedef enum {
    OCW_OK               =  0,
    OCW_E_OVERFLOW       = -1, /* writer ran out of buffer space */
    OCW_E_MALFORMED      = -2, /* reader underflow / bad length / short frame */
    OCW_E_TOO_LARGE      = -3, /* frame exceeds OCW_MAX_FRAME_SIZE */
    OCW_E_BODY_TOO_LARGE = -4  /* body exceeds OCW_MAX_BODY_SIZE */
} ocw_result;

/* --- Buffers and primitive encodings (PROTOCOL.md §7) ------------------- */

/* A zero-copy view into a frame buffer, returned by string/bytes decoders. */
typedef struct {
    const uint8_t *ptr;
    size_t         len;
} ocw_slice;

/* Write cursor over a caller-provided buffer. Once `overflow` is set, further
 * writes are no-ops and the frame is unusable -- and every encoder takes a frame
 * that failed back out, so `len` only ever ends on a whole frame: sending `len`
 * after a failure sends the frames before it and nothing of the one that failed. */
typedef struct {
    uint8_t *data;
    size_t   cap;
    size_t   len;
    int      overflow;
} ocw_wbuf;

/* Read cursor over a caller-provided buffer. Once `underflow` is set, further
 * reads are no-ops and yield zeroed values. */
typedef struct {
    const uint8_t *data;
    size_t         len;
    size_t         pos;
    int            underflow;
} ocw_rbuf;

void ocw_wbuf_init(ocw_wbuf *w, uint8_t *data, size_t cap);
void ocw_rbuf_init(ocw_rbuf *r, const uint8_t *data, size_t len);

/* Convenience: view a NUL-terminated C string as a slice (length = strlen). */
ocw_slice ocw_slice_str(const char *s);

/* Primitive writers. Each is a no-op once the buffer has overflowed. */
void ocw_w_u8(ocw_wbuf *w, uint8_t v);
void ocw_w_u16(ocw_wbuf *w, uint16_t v);
void ocw_w_u32(ocw_wbuf *w, uint32_t v);
void ocw_w_u64(ocw_wbuf *w, uint64_t v);
void ocw_w_str(ocw_wbuf *w, ocw_slice s);   /* u16 length + bytes; >65535 overflows */
void ocw_w_lstr(ocw_wbuf *w, ocw_slice s);  /* u32 length + bytes */
void ocw_w_bytes(ocw_wbuf *w, ocw_slice s); /* u32 length + bytes */
void ocw_w_idem(ocw_wbuf *w, const uint8_t idem[OCW_IDEM_SIZE]);

/* Primitive readers. Each is a no-op once the buffer has underflowed. */
uint8_t  ocw_r_u8(ocw_rbuf *r);
uint16_t ocw_r_u16(ocw_rbuf *r);
uint32_t ocw_r_u32(ocw_rbuf *r);
uint64_t ocw_r_u64(ocw_rbuf *r);
ocw_slice ocw_r_str(ocw_rbuf *r);
ocw_slice ocw_r_lstr(ocw_rbuf *r);
ocw_slice ocw_r_bytes(ocw_rbuf *r);
void     ocw_r_idem(ocw_rbuf *r, uint8_t idem[OCW_IDEM_SIZE]);

/* --- Frame header (PROTOCOL.md §2) -------------------------------------- */

typedef struct {
    uint32_t length;
    uint16_t version;
    uint16_t msg_type;
} ocw_header;

/* Parse and validate a complete frame. `data`/`len` must span at least one
 * full frame (4 + length bytes). On OCW_OK, `hdr` is filled and `payload` is a
 * reader positioned at the first payload byte, bounded to the payload length.
 * Returns OCW_E_MALFORMED (short frame / length below minimum) or
 * OCW_E_TOO_LARGE (length beyond OCW_MAX_FRAME_SIZE). */
ocw_result ocw_parse_frame(const uint8_t *data, size_t len,
                         ocw_header *hdr, ocw_rbuf *payload);

/* --- Version negotiation (PROTOCOL.md §3.2) ----------------------------- */

/* Given the client's advertised [min,max] and the server's supported [min,max],
 * compute the chosen version (OCW_OK, *chosen set) or the REJECT reason
 * (OCW_E_MALFORMED, *reject_code set to OCW_ERR_VERSION_TOO_OLD/TOO_NEW). */
ocw_result ocw_negotiate_version(uint16_t client_min, uint16_t client_max,
                               uint16_t server_min, uint16_t server_max,
                               uint16_t *chosen, uint16_t *reject_code);

/* --- Auth methods and roles (PROTOCOL.md §4, AUTH.md) ------------------- */

/* AUTH `method` discriminator; also the bitset in AUTH_CHALLENGE.methods. */
#define OCW_AUTH_LOCAL   0x01u   /* username + password (ARCH-59) */
#define OCW_AUTH_OIDC    0x02u   /* central-issued ES256 JWT (ARCH-56/57) */
#define OCW_AUTH_SESSION 0x04u   /* a prior session token (reconnect, ARCH-58) */

/* AUTH_OK.role (ARCH-60). */
#define OCW_ROLE_MEMBER  0u
#define OCW_ROLE_ADMIN   1u
#define OCW_ROLE_OWNER   2u

#define OCW_SESSION_TOKEN_LEN 32u  /* random session token; only its hash is stored */

/* Presence status (REQ-120). offline is implicit (no connection); a client sets
 * online/away. */
#define OCW_PRESENCE_OFFLINE 0u
#define OCW_PRESENCE_ONLINE  1u
#define OCW_PRESENCE_AWAY    2u

/* Audio calls (REQ-150-152, REQ-301-305): one call per conversation. The daemon
 * caps a call at OCD_CALL_MAX, clamped to this; it also bounds a frame's
 * participant and invitee lists. */
#define OCW_MAX_CALL_PARTICIPANTS 32u
#define OCW_CALL_DEVICE_KEY_LEN   32u   /* an X25519 public key (ARCH-113) */
#define OCW_CALL_SEALED_LEN       64u   /* HPKE enc(32) + a 16-byte key + its 16-byte tag */
#define OCW_CALL_SUBJECT_MAX     200u   /* a call's subject, in bytes of UTF-8 (CALLS.md §1) */
#define OCW_MAX_CALL_INVITES      OCW_MAX_CALL_PARTICIPANTS

/* What a message is (SCHEMA.md messages.kind): said by someone, or a call event
 * the daemon wrote (REQ-304, ARCH-90). */
#define OCW_MSG_KIND_MESSAGE 0u
#define OCW_MSG_KIND_CALL    1u

/* Per-channel notification level (REQ-130). */
#define OCW_NOTIFY_ALL      0u
#define OCW_NOTIFY_MENTIONS 1u
#define OCW_NOTIFY_NONE     2u
#define OCW_MAX_NOTIFY_PREFS 1024u   /* cap on a NOTIFY_PREFS list */

/* Synced client settings (the daemon-side settings bucket). */
#define OCW_MAX_CLIENT_SETTINGS 128u /* cap on a CLIENT_SETTINGS snapshot */
#define OCW_MAX_INVITES     64u  /* cap on an INVITE_LIST */
#define OCW_MAX_FILE_CHANNELS 128u /* cap on a FILE_CHANNELS list */
#define OCW_MAX_SESSIONS      32u  /* cap on a SESSION_LIST (REQ-182) */
#define OCW_CLIENT_TYPE_MAX     32u  /* client_type string cap (bytes) */
#define OCW_SETTING_KEY_MAX     64u  /* setting key string cap (bytes) */
#define OCW_SETTING_VALUE_MAX   512u /* setting value string cap (bytes) */
/* A draft is bounded by the COMPOSER, not by an invented number (ARCH-101): the
 * field holds ED_MAX = 4000 UTF-16 units, which is at most 12000 bytes of UTF-8
 * (surrogate pairs are cheaper still, 4 bytes per 2 units). 16 KB clears that
 * with room and stays far under REQ-054's 64 KB body cap. */
#define OCW_DRAFT_BODY_MAX    16384u
/* Which question LIST_ACTIVITY is asking (REQ-139). The first is the original
 * feed — mentions, reactions, thread replies. The other three are "what have I
 * not read", which share one shape: messages past my read cursor in a
 * conversation I belong to, narrowed by the channel's kind or its notify level. */
#define OCW_ACTF_INVOLVED   0u
#define OCW_ACTF_UNREADS    1u
#define OCW_ACTF_DMS        2u
#define OCW_ACTF_CHANNELS   3u
/* A row that is simply an unread message rather than something aimed at you. */
#define OCW_ACT_UNREAD      3u
#define OCW_MAX_DRAFTS          256u /* cap on a LIST_DRAFTS reply */
#define OCW_MAX_SCHEDULED       256u /* cap on a LIST_SCHEDULED reply */

/* Channel kind (SCHEMA.md channels.kind) and the name cap for CREATE_CHANNEL. */
#define OCW_CHANNEL_KIND    0u   /* a named channel */
#define OCW_CHANNEL_KIND_DM 1u   /* a direct-message conversation (reserved) */
#define OCW_CHANNEL_KIND_SEARCH 2u /* a search channel: what its query matches (protocol 89) */
#define OCW_MAX_CHANNEL_NAME 64u /* channel-name length cap (bytes) */
#define OCW_MAX_DISPLAY_NAME 48u /* display-name length cap (bytes), self-service rename */

/* Account-creation invite token (AUTH.md §2); like a session token, only its
 * SHA-256 is stored. Presented on the sign-up page to set a password. */
#define OCW_INVITE_TOKEN_LEN 32u

/* Emoji reaction op (REQ-070) and the emoji length cap (bytes; fits multi-
 * codepoint sequences like flags/ZWJ). */
#define OCW_REACT_REMOVE 0u
#define OCW_REACT_ADD    1u
#define OCW_MAX_EMOJI    32u

/* Saved-item op (REQ-231) and activity kinds (REQ-139), ARCH-95. */
#define OCW_SAVE_REMOVE 0u
#define OCW_SAVE_ADD    1u
#define OCW_SAVE_DONE   2u   /* a saved message checked off (its reminder kept, not fired) */
#define OCW_SAVE_UNDONE 3u
#define OCW_ACT_MENTION  0u   /* someone named me */
#define OCW_ACT_REACTION 1u   /* someone reacted to something I wrote */
#define OCW_ACT_REPLY    2u   /* someone replied in a thread I started */
/* A summary I asked for, made while I was not watching (REQ-310): message_id
 * is the notice (SUMMARY_OPEN), text its scope (OC_SUM_*) in digits, action
 * its status. */
#define OCW_ACT_SUMMARY  4u
/* A reminder I set on a saved message, come due (REQ-283): message_id is the
 * message, created_at the moment it fired. Mine alone. */
#define OCW_ACT_REMINDER 5u
/* A reminder on one of my to-do items, come due: message_id is the item's id,
 * channel_id 0, text its text. Mine alone. */
#define OCW_ACT_TODO     6u
#define OCW_MAX_SAVED    200u
#define OCW_MAX_ACTIVITY 200u

/* Channel mutation ops (REQ-034/035/036, ARCH-93). One frame carries all four
 * because they all mutate one row and all fan out the same CHANNEL_INFO — the
 * op IS the difference. `value` is the new topic or name; unused for archive. */
#define OCW_CHUP_TOPIC     0u   /* any member */
#define OCW_CHUP_RENAME    1u   /* owner/admin */
#define OCW_CHUP_ARCHIVE   2u   /* owner/admin */
#define OCW_CHUP_UNARCHIVE 3u   /* owner/admin */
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
#define OCW_CHUP_PRIVATE   4u   /* owner/admin */
#define OCW_CHUP_PUBLIC    5u   /* owner/admin — see the asymmetry above */
/* The long-form description (REQ-034). Set through this same frame, because it
 * is one more column of one row and the op is still the difference -- but it is
 * ANNOUNCED on CHANNEL_DESCRIPTION rather than CHANNEL_INFO, and never rides the
 * channel list (ARCH-93): see OCW_MSG_GET_CHANNEL_DESCRIPTION. */
#define OCW_CHUP_DESCRIPTION 6u /* any member, as for the topic */
/* Who may post (protocol 71): its managers, admins and owners alone, or
 * everyone again. By a manager of the channel, an admin or an owner. */
#define OCW_CHUP_POST_MANAGERS 7u
#define OCW_CHUP_POST_EVERYONE 8u
#define OCW_POST_EVERYONE 0u
#define OCW_POST_MANAGERS 1u

/* Who may start a call from the channel (protocol 80): everyone, its managers
 * and admins, or nobody. By a manager of the channel, an admin or an owner.
 * (7 and 8 are who may post.) */
#define OCW_CHUP_CALLS_EVERYONE 9u
#define OCW_CHUP_CALLS_MANAGERS 10u
#define OCW_CHUP_CALLS_NOBODY   11u
/* Two of a channel's tabs, hidden for everyone in it or shown again, by those
 * who may change its bookmarks. `hidden_tabs` is the mask of the hidden ones. */
#define OCW_CHUP_HIDE_FILES     12u
#define OCW_CHUP_SHOW_FILES     13u
#define OCW_CHUP_HIDE_PINS      14u
#define OCW_CHUP_SHOW_PINS      15u
#define OCW_TAB_FILES           1u
#define OCW_TAB_PINS            2u
#define OCW_CALLS_EVERYONE 0u
#define OCW_CALLS_MANAGERS 1u
#define OCW_CALLS_NOBODY   2u
#define OCW_MAX_TOPIC      250u /* bytes; Slack's cap, and a topic is one header line */
/* Room for a purpose, a few norms and the links a channel keeps coming back to,
 * and small enough that one of them is never a question for the frame budget. */
#define OCW_MAX_DESCRIPTION 1000u
#define OCW_MAX_PREVIEW    120u /* bytes of last-message preview in CHANNEL_LIST */
/* The most entries one CHANNEL_LIST frame carries. A list is as many frames as
 * it takes -- the client upserts each entry, so several frames merge -- and every
 * one of them also fits OCW_MAX_FRAME_SIZE, which on its own would allow more
 * short entries than this. The bound is the RECEIVER's: a client decodes a frame
 * into an array this size, and one entry past it was dropped with no error, so
 * the daemon sending more is how a sidebar silently lost channels. One constant,
 * read by both sides, is what stops the two drifting apart again. */
#define OCW_CHANNEL_LIST_PAGE 256u

/* Pin op (REQ-230, ARCH-90) and the per-channel cap. A pin belongs to the
 * channel, not to the pinner: pinning an already-pinned message is a no-op
 * rather than a second pin. The cap bounds both the list frame and the work of
 * opening the pins view; Slack's is the same number. */
#define OCW_PIN_REMOVE 0u
#define OCW_PIN_ADD    1u
#define OCW_MAX_PINS   100u

/* Response caps for the two channel-details listings (REQ-031, REQ-143). Both
 * are "show me this channel" views, not paged datasets: a bound keeps one frame
 * burst bounded, and a client that wants an older file has search. */
#define OCW_MAX_MEMBER_LIST 500u
#define OCW_MAX_FILE_LIST   200u

/* LOGOUT scope (PROTOCOL.md §4; REQ-182). */
#define OCW_LOGOUT_THIS 0u   /* revoke just the presented session token */
#define OCW_LOGOUT_ALL  1u   /* revoke every session of the authenticated user */

/* --- Frame payload structs ---------------------------------------------- */

/* Attachment linkage (REQ-140, ARCH-69). A message may reference up to
 * OCW_MAX_ATTACH uploaded attachments. On the wire the list is an *optional
 * trailing field* on SEND/BROADCAST: it is written only when non-empty, and the
 * decoder reads it only if bytes remain after the base fields — so a message
 * with no attachments is byte-identical to the pre-attachment format and no
 * protocol-version bump is needed (client and daemon share this codec). SEND
 * carries just the ids to link; BROADCAST carries each linked attachment's
 * metadata so every reader can render/fetch it. */
#define OCW_MAX_ATTACH 16u
/* One attachment's metadata as carried on a message (REQ-140). `reclaimed` is
 * set when the bytes have been removed by age or storage pressure (REQ-215/217)
 * while the row survives as a tombstone — so a client can render "no longer
 * available" in place, instead of offering a download that will fail. */
/* `media_kind` is OCW_MEDIA_NONE for an ordinary file. For OCW_MEDIA_VIDEO_MESSAGE
 * the four fields after it are on the wire too (REQ-165, ARCH-110); otherwise
 * they are absent and read as zero. */
/* For OCW_MEDIA_SNIPPET, `title` and `language` follow instead (REQ-226), then
 * `edited_at_ms`, 0 for a snippet never edited (protocol 94). For
 * OCW_MEDIA_AUDIO_CLIP, `duration_ms` alone (REQ-273). */
typedef struct {
    uint64_t id;
    ocw_slice filename;
    ocw_slice mime;
    uint64_t size;
    uint8_t  reclaimed;
    uint8_t  media_kind;
    uint32_t duration_ms;
    uint16_t width, height;
    uint64_t poster_id;
    uint64_t transcript_id;     /* a video message's transcript, a text upload; 0 for none */
    ocw_slice title, language;
    /* As of protocol 60: an image's description (mime image/...), "" for none. */
    ocw_slice alt;
    uint64_t edited_at_ms;
} ocw_attach_entry;

/* EDIT_SNIPPET (REQ-226): the snippet `attachment_id` on `message_id`
 * replaced by `new_attachment_id`, the uploader's own finished, unsent snippet
 * in the same conversation. SNIPPET_EDITED tells the conversation: `entry` now
 * stands where `attachment_id` stood. */
typedef struct { uint64_t message_id, attachment_id, new_attachment_id; } ocw_edit_snippet;
typedef struct { uint64_t message_id, channel_id, attachment_id; ocw_attach_entry entry; } ocw_snippet_edited;
ocw_result ocw_encode_edit_snippet(ocw_wbuf *w, uint16_t version, const ocw_edit_snippet *m);
ocw_result ocw_decode_edit_snippet(ocw_rbuf *p, ocw_edit_snippet *m);
ocw_result ocw_encode_snippet_edited(ocw_wbuf *w, uint16_t version, const ocw_snippet_edited *m);
ocw_result ocw_decode_snippet_edited(ocw_rbuf *p, ocw_snippet_edited *m);

/* Media kinds and the bounds ATTACH_MEDIA_SET enforces (REQ-162/164). */
#define OCW_MEDIA_NONE             0u
#define OCW_MEDIA_VIDEO_MESSAGE    1u
/* A snippet (REQ-226): a text/plain upload with a title and an optional
 * language, shown highlighted. Its bytes ride the attachment path; the first
 * OCW_SNIPPET_INDEX_MAX of them come with ATTACH_MEDIA_SET to be searchable. */
#define OCW_MEDIA_SNIPPET          2u
#define OCW_SNIPPET_MAX_SIZE       (1024u * 1024u)
/* An audio clip (REQ-273): a recorded voice message, Opus in an audio-only MP4
 * (ARCH-110), with its duration and no size or poster. */
#define OCW_MEDIA_AUDIO_CLIP       3u
#define OCW_SNIPPET_TITLE_MAX      120u
#define OCW_SNIPPET_LANG_MAX       16u
/* The most a `str` carries (its length is two bytes). 65,536 could not be
 * written at all, so the app's ATTACH_MEDIA_SET for any snippet of 64 KiB or
 * more failed to encode, and the snippet was never posted. */
#define OCW_SNIPPET_INDEX_MAX      65535u
/* Past either, a paste is offered as a snippet. */
#define OCW_SNIPPET_PASTE_LINES    40u
#define OCW_SNIPPET_PASTE_BYTES    4096u
#define OCW_MEDIA_MAX_DURATION_MS  300000u      /* five minutes, the recording cap */
#define OCW_MEDIA_MAX_WIDTH        1920u
#define OCW_MEDIA_MAX_HEIGHT       1080u
#define OCW_MEDIA_MAX_POSTER_SIZE  (1024u * 1024u)

/* For OCW_MEDIA_SNIPPET the video fields are absent and `title`, `language` and
 * `text` (the body's first OCW_SNIPPET_INDEX_MAX bytes, for search) follow. */
/* For OCW_MEDIA_VIDEO_MESSAGE, `transcript_id` (0 for none) and the
 * transcript's text, for search, follow `poster_id`. */
typedef struct { uint64_t attachment_id; uint8_t media_kind; uint32_t duration_ms;
                 uint16_t width, height; uint64_t poster_id;
                 ocw_slice title, language, text;
                 uint64_t transcript_id; ocw_slice transcript; } ocw_attach_media_set;
typedef struct { uint64_t attachment_id; } ocw_attach_media_ok;

typedef struct { uint16_t min_version; uint16_t max_version; ocw_slice client_info; } ocw_hello;
typedef struct { uint16_t chosen_version; uint64_t server_time; } ocw_welcome;
typedef struct { uint16_t code; ocw_slice message; } ocw_reject;
/* What a deployment signs people in with (AUTH.md §8.1). A client draws one
 * control per source; resuming a session is always accepted and is not listed. */
#define OCW_SOURCE_LOCAL 1u   /* daemon-managed accounts: username + password */
#define OCW_SOURCE_RELAY 2u   /* the central service's relay: a browser sign-in */
#define OCW_SOURCE_OIDC  3u   /* the operator's own provider: a browser sign-in */
#define OCW_MAX_SOURCES  8
#define OCW_SOURCE_ID_LOCAL "local"
#define OCW_SOURCE_ID_RELAY "relay"
typedef struct { ocw_slice id; uint8_t kind; ocw_slice label; } ocw_auth_source;
typedef struct { uint8_t n_sources; ocw_auth_source sources[OCW_MAX_SOURCES]; } ocw_auth_challenge;
/* `source` names an entry of the challenge ("" for a session resume). `proof` is
 * the verifier whose hash the client sent in AUTH_BEGIN (§8.2); empty otherwise. */
/* `state` is a direct connection's (AUTH.md §8.5): what the provider sent
 * back beside the code; empty for any other source. */
typedef struct { uint8_t method; ocw_slice source; ocw_slice credential; ocw_slice proof; ocw_slice state; } ocw_auth;
typedef struct { ocw_slice source; ocw_slice redirect_uri; ocw_slice challenge; } ocw_auth_begin;
typedef struct { ocw_slice authorize_url; } ocw_auth_redirect;
/* A device code (AUTH.md §8.11): asked for with the client's PKCE challenge;
 * answered with the code the person types, the page path to type it on, and the
 * secret the client polls with; polled; answered with the token once approved. */
typedef struct { ocw_slice source; ocw_slice challenge; } ocw_auth_device_begin;
typedef struct { ocw_slice device_code; ocw_slice user_code; ocw_slice verification_path;
                 uint16_t interval_s; uint16_t expires_in_s; } ocw_auth_device;
typedef struct { ocw_slice device_code; } ocw_auth_device_poll;
typedef struct { ocw_slice token; } ocw_auth_device_token;
#define OCW_AUTH_STEP_TOTP 1u
typedef struct { uint8_t step; } ocw_auth_continue;
typedef struct { uint64_t user_id; uint8_t role; uint64_t session_expiry; ocw_slice session_token; } ocw_auth_ok;
typedef struct { uint8_t scope; ocw_slice session_token; } ocw_logout;
/* Pushed after AUTH_OK: infra facts about this workspace, from the daemon's
 * static config. deployment_mode ∈ {0 self-hosted, 1 managed};
 * workspace_name may be empty (client falls back to the host subdomain). */
/* call_max is the most people in one call (OCD_CALL_MAX, REQ-305), so a
 * client starting one in a large channel knows when the starter has to pick.
 * mode is OPENCHIME_MODE: 0 normal, 1 development, 2 demo -- a public demo,
 * which a client says it is in (AUTH.md §8.12). max_video_size is the most
 * bytes a video message may hold (OPENCHIME_MAX_VIDEO_SIZE, REQ-164): a
 * client's recorder stops short of it, and the daemon refuses more. */
#define OCW_WS_MODE_NORMAL      0
#define OCW_WS_MODE_DEVELOPMENT 1
#define OCW_WS_MODE_DEMO        2
/* audience is the workspace's audience id with OpenChime's services (AUTH.md
 * §3.3), empty when it is not enrolled: what an email link names it by. */
typedef struct { uint8_t deployment_mode; uint32_t max_users; ocw_slice workspace_name;
                 uint8_t call_max; uint8_t mode; uint64_t max_video_size; ocw_slice audience; } ocw_workspace_info;
/* Pushed after WORKSPACE_INFO, only where the deployment names the workspace's
 * canonical address (OPENCHIME_MANAGED_ADDRESS): a workspace moved to a new
 * address still answers at the old one for a while, and a client that connected
 * by it re-files its stored workspace under the new one (CLIENT.md). */
typedef struct { ocw_slice address; } ocw_workspace_address;
/* Pushed after WORKSPACE_INFO: the daemon's build id (libs/ocwire/src/ocw/build_id.h), the
 * short commit it was built from or "dev". */
typedef struct { ocw_slice build; } ocw_server_build;
/* src_channel/src_message are the forward source (REQ-057), zero when the
 * message is not a forward. The client asserts nothing but the two ids: the
 * daemon resolves the author, the excerpt and the attachment count from the
 * row it already holds, so a client cannot claim someone said something they
 * did not. They sit in the fixed part, ahead of the optional attachment tail. */
typedef struct { uint64_t channel_id; uint8_t idem[OCW_IDEM_SIZE]; ocw_slice body;
                 uint64_t src_channel; uint64_t src_message;
                 uint16_t n_attach; uint64_t attach_ids[OCW_MAX_ATTACH]; } ocw_send;
typedef struct { uint8_t idem[OCW_IDEM_SIZE]; uint64_t channel_id; uint64_t message_id; uint64_t server_time; } ocw_send_ack;
/* `kind` is OCW_MSG_KIND_*: an ordinary message, or a call event the daemon wrote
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
 * is about (kind OCW_MSG_KIND_CALL, CALLS.md §1), 0 for any other message and
 * for a missed-call line from before calls were kept; it follows `parent_id`.
 * `via` names the AI client a person posted through (AUTH.md §8.13), empty for
 * any other message; it follows `call_id`, ahead of the body (version 51). */
typedef struct { uint64_t message_id; uint64_t channel_id; uint64_t author_id; uint64_t server_time;
                 uint8_t kind; ocw_slice body;
                 uint16_t n_attach; ocw_attach_entry attach[OCW_MAX_ATTACH];
                 ocw_slice author_name;   /* override name (webhooks); empty = use author_id */
                 uint8_t broadcast_stored;
                 uint64_t parent_id;
                 uint64_t call_id;
                 ocw_slice via;
                 /* The icon an app posted it under, empty for none (version
                  * 104): after `via`, ahead of the body. */
                 ocw_slice author_icon; } ocw_broadcast;
typedef struct { uint64_t channel_id; uint64_t message_id; } ocw_client_ack;
/* A member's read cursor in a channel advanced (REQ-090 seen-by). */
typedef struct { uint64_t channel_id; uint64_t user_id; uint64_t message_id; } ocw_read_cursor;
typedef struct { uint64_t channel_id; uint64_t message_id; ocw_slice body; } ocw_edit;
typedef struct { uint64_t channel_id; uint64_t message_id; } ocw_delete;
typedef struct { uint64_t message_id; uint64_t channel_id; uint64_t author_id; uint64_t edited_at; ocw_slice body; } ocw_msg_edited;
typedef struct { uint64_t message_id; uint64_t channel_id; uint64_t author_id; uint64_t deleted_by; uint64_t deleted_at; } ocw_msg_deleted;
typedef struct { uint64_t channel_id; uint64_t message_id; ocw_slice emoji; uint8_t op; } ocw_react;
typedef struct { uint64_t message_id; uint64_t channel_id; uint64_t user_id; ocw_slice emoji; uint8_t op; uint64_t count; } ocw_reaction_updated;
typedef struct { uint64_t channel_id; uint64_t message_id; } ocw_list_reactions;
typedef struct { ocw_slice emoji; uint64_t user_id; } ocw_reaction_entry;
typedef struct { uint64_t message_id; uint16_t count; const ocw_reaction_entry *entries; } ocw_reactions;
/* Pins (REQ-230). PIN carries the op; PIN_UPDATED is the fan-out every member
 * receives. LIST_PINS streams PINNED_MSG frames — each self-framed, so a full
 * body is fine — terminated by PINS, exactly as LIST_THREAD does, because a
 * pinned message is often scrolled out of a client's loaded history. */
typedef struct { uint64_t channel_id; uint64_t message_id; uint8_t op; } ocw_pin;
/* MOVE_MESSAGE: `dest_parent_id` 0 moves it to the destination's top level, else
 * into that thread there; `leave_marker` 1 leaves a line where it was. A root
 * moves with its replies. */
typedef struct { uint64_t message_id, dest_channel_id, dest_parent_id; uint8_t leave_marker; } ocw_move_message;
/* MESSAGE_MOVED: to the readers of both channels. `count` is how many messages
 * moved -- a root and its replies -- and `to_parent` 0 means its top level. */
typedef struct { uint64_t message_id, from_channel, to_channel, to_parent; uint32_t count; } ocw_message_moved;
typedef struct { uint64_t message_id; uint64_t channel_id; uint64_t user_id; uint8_t op; uint64_t pinned_at; } ocw_pin_updated;
typedef struct { uint64_t channel_id; } ocw_list_pins;
/* A channel's bookmarks (protocol 64). */
typedef struct { uint64_t channel_id; } ocw_list_bookmarks;
typedef struct { uint64_t id; ocw_slice title, address; uint8_t as_tab; } ocw_bookmark;   /* as_tab: shown as a tab; 96 */
typedef struct { uint64_t channel_id; uint16_t n; ocw_bookmark items[OCW_MAX_BOOKMARKS]; } ocw_bookmarks;
typedef struct { uint64_t channel_id, bookmark_id; ocw_slice title, address; uint8_t as_tab; } ocw_set_bookmark;
typedef struct { uint64_t channel_id, bookmark_id; } ocw_remove_bookmark;
typedef struct { uint64_t channel_id, bookmark_id; uint16_t position; } ocw_move_bookmark;
ocw_result ocw_encode_list_bookmarks(ocw_wbuf *w, uint16_t version, const ocw_list_bookmarks *m);
ocw_result ocw_decode_list_bookmarks(ocw_rbuf *r, ocw_list_bookmarks *m);
ocw_result ocw_encode_bookmarks(ocw_wbuf *w, uint16_t version, const ocw_bookmarks *m);
ocw_result ocw_decode_bookmarks(ocw_rbuf *r, ocw_bookmarks *m);
ocw_result ocw_encode_set_bookmark(ocw_wbuf *w, uint16_t version, const ocw_set_bookmark *m);
ocw_result ocw_decode_set_bookmark(ocw_rbuf *r, ocw_set_bookmark *m);
ocw_result ocw_encode_remove_bookmark(ocw_wbuf *w, uint16_t version, const ocw_remove_bookmark *m);
ocw_result ocw_decode_remove_bookmark(ocw_rbuf *r, ocw_remove_bookmark *m);
ocw_result ocw_encode_move_bookmark(ocw_wbuf *w, uint16_t version, const ocw_move_bookmark *m);
ocw_result ocw_decode_move_bookmark(ocw_rbuf *r, ocw_move_bookmark *m);

/* SET_CLOSED and CONVERSATION_CLOSED (protocol 73). */
typedef struct { uint64_t channel_id; uint8_t closed; } ocw_set_closed;
ocw_result ocw_encode_set_closed(ocw_wbuf *w, uint16_t version, const ocw_set_closed *m);
ocw_result ocw_encode_conversation_closed(ocw_wbuf *w, uint16_t version, const ocw_set_closed *m);
ocw_result ocw_decode_set_closed(ocw_rbuf *r, ocw_set_closed *m);   /* either frame */

typedef struct { uint64_t message_id; uint64_t channel_id; uint64_t author_id; uint64_t server_time;
                 uint64_t pinned_by; uint64_t pinned_at; ocw_slice body;
                 /* The first attachment's filename, or empty. An attachment-only
                  * message has no body at all, so without this a pinned file
                  * rendered as a blank row in the pins list. */
                 ocw_slice attach_name;
                 /* 1 when the message is an action (REQ-058): body is then its
                  * action text, the "/me" already gone. */
                 uint8_t action; } ocw_pinned_msg;
typedef struct { uint64_t channel_id; uint32_t count; } ocw_pins;
/* A link unfurl (REQ-222, ARCH-105): fan-out on fetch completion, and the
 * backfill replay entry. `title`/`descr` are what the daemon's fetcher
 * extracted; a client renders them under the message's link. */
typedef struct { uint64_t message_id; uint64_t channel_id;
                 ocw_slice url; ocw_slice title; ocw_slice descr; } ocw_unfurl;
/* The resolved reference a forward carries (REQ-057). src_author/excerpt/
 * n_attach are a SNAPSHOT taken when the forward was sent: editing the
 * original afterwards does not rewrite what was forwarded. The files stay with
 * the source message, so n_attach counts them and src_attach_name is the FIRST
 * one's name — enough for the card to say what it is naming rather than offer a
 * download the recipient may not be allowed to make (ARCH-77/78). */
typedef struct { uint64_t message_id; uint64_t channel_id;
                 uint64_t src_channel; uint64_t src_message; uint64_t src_author;
                 ocw_slice src_excerpt; uint16_t n_attach;
                 ocw_slice src_attach_name;
                 /* 1 when the source was an action (REQ-058): src_excerpt is
                  * then its action text, and a card reads "<author> <text>". */
                 uint8_t src_action; } ocw_forward;
/* A message's action (REQ-058, ARCH-115). actor_name is a webhook's label, or
 * empty for the actor's current name; text_start/text_len are BYTES into the
 * message's body. text_len 0: not an action. */
typedef struct { uint64_t message_id; uint64_t channel_id; uint64_t actor_id;
                 ocw_slice actor_name; uint32_t text_start; uint32_t text_len; } ocw_action;
/* Polls (REQ-225, ARCH-119). The question is the message body; the options
 * are fixed when the poll is made. close_at_ms 0: the poll never closes. */
#define OCW_POLL_MAX_OPTIONS 10
#define OCW_POLL_OPTION_MAX  100      /* bytes of one option's label */
#define OCW_POLL_MULTI     0x01u      /* a voter may pick any number of options */
#define OCW_POLL_ANONYMOUS 0x02u      /* who picked what is never sent */
#define OCW_POLL_HAS_MINE  0x04u      /* POLL only: `mine` is the recipient's own selection */
/* parent_id 0: a message in the channel; otherwise a reply in that thread. */
typedef struct { uint64_t channel_id; uint8_t idem[OCW_IDEM_SIZE]; uint64_t parent_id;
                 ocw_slice question; uint8_t flags; uint64_t close_at_ms;
                 uint8_t n_options; ocw_slice options[OCW_POLL_MAX_OPTIONS]; } ocw_post_poll;
/* The voter's whole selection, option indexes; none withdraws the vote. */
typedef struct { uint64_t channel_id; uint64_t message_id;
                 uint8_t count; uint8_t picks[OCW_POLL_MAX_OPTIONS]; } ocw_vote;
/* `mine` is a bit per option, meaningful only with OCW_POLL_HAS_MINE: a
 * tally pushed to the whole conversation carries no one's selection, and a
 * client keeps the one it had. `voters` counts people, not picks. */
typedef struct { ocw_slice label; uint32_t count; } ocw_poll_option;
typedef struct { uint64_t message_id; uint64_t channel_id; uint8_t flags;
                 uint64_t close_at_ms; uint32_t voters; uint16_t mine;
                 uint8_t n_options; ocw_poll_option options[OCW_POLL_MAX_OPTIONS]; } ocw_poll_msg;
typedef struct { uint64_t channel_id; uint64_t message_id; } ocw_list_poll_voters;
/* EDIT_POLL: the poll's options, settings and deadline as the author now wants
 * them, all of it every time (the question is the body, edited by EDIT).
 * close_at_ms 0: never closes; a time already past closes it. */
typedef struct { uint64_t channel_id; uint64_t message_id; uint8_t flags; uint64_t close_at_ms;
                 uint8_t n_options; ocw_slice options[OCW_POLL_MAX_OPTIONS]; } ocw_edit_poll;
typedef struct { uint8_t option; uint64_t user_id; } ocw_poll_voter;
/* To-do lists. The title and the tasks are a message's, kept by the daemon in
 * their own rows; the body that made them stays as written. A task is named
 * by its place in the list, which never changes: tasks are added at the end
 * and never removed or reordered. */
#define OCW_TODO_TITLE_MAX  250u
#define OCW_TODO_NAME_MAX   250u
#define OCW_TODO_DESC_MAX   1000u
#define OCW_TODO_MAX_TASKS  200u
#define OCW_TODO_CHUNK      40u        /* the most tasks one TODO frame carries */
typedef struct { uint64_t channel_id; uint64_t message_id; ocw_slice name; ocw_slice description; } ocw_todo_add;
/* `done` is the state wanted, not a toggle: two people marking at once agree. */
typedef struct { uint64_t channel_id; uint64_t message_id; uint16_t task; uint8_t done; } ocw_todo_mark;
typedef struct { uint64_t channel_id; uint64_t message_id; ocw_slice title; } ocw_todo_rename;
typedef struct { ocw_slice name; ocw_slice description; uint8_t done; uint64_t done_by; uint64_t done_at_ms; } ocw_todo_task;
/* TODO: tasks [first, first + n) of a list of `total`. A list is told in
 * frames from first 0 up; the one with first 0 replaces what a client held. */
typedef struct { uint64_t message_id; uint64_t channel_id; uint64_t author_id; ocw_slice title;
                 uint16_t total; uint16_t first; uint8_t n; ocw_todo_task tasks[OCW_TODO_CHUNK]; } ocw_todo_msg;
/* SUMMARIZE (REQ-310): which span of a channel or DM to summarize. scope
 * OCW_SUM_UNREAD (from the reader's place to now), OCW_SUM_TODAY (today so far),
 * OCW_SUM_DAILY (since yesterday: yesterday and today so far), OCW_SUM_WEEK (the
 * last seven days, today included), OCW_SUM_RANGE ([start_ms, end_ms)). Days are
 * the reader's, by their time zone. OCW_SUM_THREAD: the thread `thread_root`
 * starts, its root and every reply (protocol 68). OCW_SUM_FILE: a text file's or
 * snippet's text, `attachment_id` the file and `channel_id` its conversation;
 * start_ms and end_ms 0 (protocol 78). req_id is echoed on the answer. */
enum { OCW_SUM_UNREAD = 0, OCW_SUM_WEEK = 1, OCW_SUM_RANGE = 2, OCW_SUM_DAILY = 3, OCW_SUM_TODAY = 4,
       OCW_SUM_THREAD = 5, OCW_SUM_FILE = 6 };
#define OCW_SUM_FILE_MAX (1024u * 1024u)   /* the largest text file summarized */
typedef struct { uint32_t req_id; uint64_t channel_id; uint8_t scope; uint64_t start_ms; uint64_t end_ms;
                 uint64_t thread_root; uint64_t attachment_id; } ocw_summarize;
/* SUMMARY: status OCW_SUM_OK with the span summarized and the summary as JSON
 * (SUMMARIES.md §3) in body; otherwise body is a sentence saying why. */
/* RECAP_SET / RECAP (REQ-310): the channels a person's daily recap covers, at
 * most OCW_RECAP_MAX; the minute of the day it comes (0..1439) on the days whose
 * bits are set (bit 0 Sunday .. bit 6 Saturday), in the person's local time by
 * `tz_offset_min` (minutes east of UTC). RECAP_SET replaces what was stored. */
#define OCW_RECAP_MAX       20
#define OCW_RECAP_DEFAULT_TIME 480     /* 08:00 */
#define OCW_RECAP_DEFAULT_DAYS 0x3Eu   /* Monday to Friday */
typedef struct { uint16_t time_min; uint8_t days; int16_t tz_offset_min; uint8_t count;
                 uint64_t channels[OCW_RECAP_MAX]; } ocw_recap;
/* `type` is OCW_MSG_RECAP_SET or OCW_MSG_RECAP. */
ocw_result ocw_encode_recap(ocw_wbuf *w, uint16_t version, uint16_t type, const ocw_recap *m);
ocw_result ocw_decode_recap(ocw_rbuf *p, ocw_recap *m);
enum { OCW_SUM_OK = 0, OCW_SUM_UNAVAILABLE = 1, OCW_SUM_FORBIDDEN = 2, OCW_SUM_FAILED = 3, OCW_SUM_CANCELLED = 4 };
typedef struct { uint32_t req_id; uint8_t status; uint64_t summary_id; uint64_t channel_id;
                 uint64_t start_ms; uint64_t end_ms; ocw_slice version; ocw_slice body; } ocw_summary;
/* SUMMARY_QUEUED: a SUMMARIZE the daemon is making, and how many requests are
 * ahead of it (0: it is being made now). Sent when it is queued and whenever
 * the queue moves; its SUMMARY ends it. */
typedef struct { uint32_t req_id; uint16_t position; } ocw_summary_queued;
/* SUMMARY_QUEUED's position while summaries are still coming up (the model
 * being fetched or loaded): it waits for them, not behind other requests. */
#define OCW_SUM_POS_STARTING 0xFFFFu
/* SUMMARY_DETACH and SUMMARY_CANCEL: the asker's SUMMARIZE by its req_id. A
 * cancel is answered SUMMARY OCW_SUM_CANCELLED. */
typedef struct { uint32_t req_id; } ocw_summary_req;
/* SUMMARY_READY: a summary made while its asker was not watching -- made
 * (status OCW_SUM_OK) or not (another status) -- over the span asked for. */
typedef struct { uint64_t notice_id; uint64_t channel_id; uint8_t scope; uint8_t status;
                 uint64_t start_ms; uint64_t end_ms; uint64_t made_at_ms; } ocw_summary_ready;
/* SUMMARY_OPEN: the notice's summary, answered as SUMMARY with req_id;
 * SUMMARY_DISMISS: seen, without opening. */
typedef struct { uint32_t req_id; uint64_t notice_id; } ocw_summary_open;
typedef struct { uint64_t notice_id; } ocw_summary_dismiss;

/* A channel's members (REQ-031) and its shared files (REQ-143, ARCH-91). Both
 * follow the LIST_PINS shape — stream the entries, then a terminator — because
 * both carry variable-length text and both are lists a client holds nothing on
 * disk to reconstruct (ARCH-88). */
typedef struct { uint64_t channel_id; } ocw_list_members;
typedef struct { uint64_t channel_id; uint64_t user_id; uint8_t role; uint64_t joined_at; } ocw_member_entry;

/* REQ-287. One frame per SEND, listing every mention that resolved to a real
 * person who is not in this channel. `can_add` is the daemon's answer to "may
 * the sender fix this here" — a DM has nobody to add, an archived channel takes
 * no writes — so the client offers an action only when there is one, rather than
 * discovering that by failing. `is_private` travels because the remedy differs:
 * adding to a private channel discloses its history (cf. REQ-036a), and the
 * client has to say so before doing it. */
enum { OCW_UNRESOLVED_MAX = 8 };
typedef struct {
    uint64_t user_id;
    char     name[OCW_MAX_DISPLAY_NAME + 1];
} ocw_unresolved_mention;
typedef struct {
    uint64_t channel_id;
    uint64_t message_id;
    uint8_t  can_add;      /* the sender may add people to this channel */
    uint8_t  is_private;   /* adding discloses history */
    uint16_t count;
    ocw_unresolved_mention who[OCW_UNRESOLVED_MAX];
} ocw_mention_unresolved;
typedef struct { uint64_t channel_id; uint32_t count; } ocw_members;

/* channel_id 0 means "every channel I can read" — the same query with a wider
 * WHERE, which is what makes a workspace-wide files view free. */
/* `before_ms`/`before_id` are the keyset cursor: the created-at and id of the
 * last entry the caller already has, so the next page is what sorts strictly
 * after it. 0/0 asks for the first page. Not an offset, so a file uploaded
 * mid-paging cannot make a row repeat or vanish. */
/* `name` (protocol 66): only files whose name or type contains it, ignoring
 * case; "" for every file. */
/* `folder_id` (protocol 81), when not 0: the files in that folder of the
 * asker's, `channel_id` then ignored. `uploader_id`: one person's files only (a
 * profile's View files), 0 anyone's. */
typedef struct { uint64_t channel_id; uint64_t before_ms; uint64_t before_id; ocw_slice name; uint64_t folder_id;
                 uint64_t uploader_id; } ocw_list_files;

/* A person's own file folders (REQ-143): at most OCW_MAX_FILE_FOLDERS of at
 * most OCW_MAX_FOLDER_FILES files each, named in at most OCW_FOLDER_NAME_MAX
 * bytes. Personal: nobody else sees them. */
#define OCW_MAX_FILE_FOLDERS  50u
#define OCW_MAX_FOLDER_FILES  500u
#define OCW_FOLDER_NAME_MAX   64u
#define OCW_FOLDER_CREATE 1u   /* name; folder_id ignored; it goes last */
#define OCW_FOLDER_RENAME 2u   /* folder_id, name */
#define OCW_FOLDER_DELETE 3u   /* folder_id; its files stay where they were shared */
#define OCW_FOLDER_MOVE   4u   /* folder_id to place `position` (0 first) */
typedef struct { uint8_t op; uint64_t folder_id; ocw_slice name; uint16_t position; } ocw_set_file_folder;
#define OCW_FOLDER_ITEM_REMOVE 0u
#define OCW_FOLDER_ITEM_ADD    1u
/* These name no folder (folder_id 0): the reserved one each is about, made when
 * it is first wanted. */
#define OCW_FOLDER_ITEM_STAR   2u   /* into Starred */
#define OCW_FOLDER_ITEM_UNSTAR 3u   /* out of Starred */
#define OCW_FOLDER_ITEM_OPENED 4u   /* to the top of Recent, which keeps OCW_RECENT_FILES */
#define OCW_RECENT_FILES       20u
/* What a folder is. The reserved two are listed first, are not renamed, moved
 * or deleted, and are not counted in OCW_MAX_FILE_FOLDERS. */
#define OCW_FOLDER_KIND_OWN     0u
#define OCW_FOLDER_KIND_STARRED 1u
#define OCW_FOLDER_KIND_RECENT  2u
#define OCW_MAX_FOLDER_ROWS    (OCW_MAX_FILE_FOLDERS + 2u)
typedef struct { uint8_t op; uint64_t folder_id; uint64_t attachment_id; } ocw_file_folder_item;
/* One folder: its id, name, place and how many of its files the person can read now. */
typedef struct { uint64_t folder_id; ocw_slice name; uint16_t position; uint16_t count; uint8_t kind; } ocw_file_folder_entry;
/* `starred`: the files in Starred, at most OCW_MAX_FOLDER_FILES. */
typedef struct { uint16_t n; const ocw_file_folder_entry *entries; uint16_t n_starred; const uint64_t *starred; } ocw_file_folders;

/* A channel's RSS and Atom feeds (REQ-403): at most OCW_MAX_CHANNEL_FEEDS,
 * each an http(s) address of at most OCW_FEED_URL_MAX bytes. Its managers,
 * admins and owners add and remove them; every member sees them. */
#define OCW_MAX_CHANNEL_FEEDS 10u
#define OCW_FEED_URL_MAX      2048u
#define OCW_FEED_TITLE_MAX    200u
#define OCW_FEED_REMOVE 0u
#define OCW_FEED_ADD    1u
typedef struct { uint64_t channel_id; } ocw_list_channel_feeds;
/* ADD: channel_id and url; REMOVE: channel_id and feed_id. */
typedef struct { uint8_t op; uint64_t channel_id; uint64_t feed_id; ocw_slice url; } ocw_set_channel_feed;
/* One feed: its title once a fetch has said it (empty before), who added it,
 * whether it is paused after failing, and when it last answered (0 never). */
typedef struct { uint64_t feed_id; ocw_slice url; ocw_slice title; uint64_t added_by; uint8_t paused;
                 uint64_t last_ok_ms; } ocw_channel_feed_entry;
typedef struct { uint64_t channel_id; uint16_t n; const ocw_channel_feed_entry *entries; } ocw_channel_feeds;
/* Who can see a file (REQ-143): the conversation it was posted in -- its id,
 * kind (OCW_CHANNEL_KIND or OCW_CHANNEL_KIND_DM) and name ("" for a DM) -- and
 * how many people are members of it. A forward does not share the file, so
 * only that one conversation is named. */
/* Sections a person's sidebar could have (REQ-234), each with its channels:
 * Unread often, posted in on at least 8 of the last 14 days; Announcements, at
 * least 5 messages in the last 30 days, all by three people or fewer; Quiet, 30
 * days old or more and nothing said in the last 30. A channel is in the first it
 * fits, and a suggestion has two channels at least. */
#define OCW_SUGGEST_OFTEN         0u
#define OCW_SUGGEST_ANNOUNCEMENTS 1u
#define OCW_SUGGEST_QUIET         2u
#define OCW_MAX_SUGGESTIONS       3u
#define OCW_MAX_SUGGEST_CHANNELS  32u   /* as many as a section holds */
typedef struct { uint8_t kind; uint16_t n; uint64_t ids[OCW_MAX_SUGGEST_CHANNELS]; } ocw_suggestion;
typedef struct { uint8_t n; ocw_suggestion items[OCW_MAX_SUGGESTIONS]; } ocw_sidebar_suggestions;
ocw_result ocw_encode_get_sidebar_suggestions(ocw_wbuf *w, uint16_t version);
ocw_result ocw_encode_sidebar_suggestions(ocw_wbuf *w, uint16_t version, const ocw_sidebar_suggestions *m);
ocw_result ocw_decode_sidebar_suggestions(ocw_rbuf *p, ocw_sidebar_suggestions *m);
typedef struct { uint64_t attachment_id; } ocw_file_access;
/* INVITEE_JOINED: the person who joined; their roster row comes as a USER_LIST. */
typedef struct { uint64_t user_id; } ocw_invitee_joined;
typedef struct { uint64_t attachment_id, channel_id; uint8_t kind; ocw_slice name; uint32_t members; } ocw_file_access_info;
typedef struct {
    uint64_t attachment_id, channel_id, message_id, uploader_id;
    uint64_t size, created_at;
    uint8_t  reclaimed;          /* bytes gone (REQ-215/217); row kept, no download */
    ocw_slice filename, mime;
    uint8_t  media_kind;         /* OCW_MEDIA_*; a video message is listed as video (REQ-165) */
    uint32_t duration_ms;
} ocw_file_entry;
/* `more` is 1 when the daemon stopped at the page limit and rows remain. */
typedef struct { uint64_t channel_id; uint32_t count; uint8_t more; } ocw_files;

/* `also_channel` 1 posts the reply to the channel's main scroll too (REQ-062):
 * one message, in both places. In the fixed part, ahead of the attachment tail. */
typedef struct { uint64_t channel_id; uint8_t idem[OCW_IDEM_SIZE]; uint64_t parent_id; uint8_t also_channel;
                 ocw_slice body;
                 uint16_t n_attach; uint64_t attach_ids[OCW_MAX_ATTACH]; } ocw_send_reply;
/* `participant` is per-RECIPIENT, which no other field on a fan-out frame is:
 * it answers "are you in this thread" (REQ-061, ARCH-104) for the peer being
 * written to, so the daemon encodes the frame twice — once each way — and sends
 * whichever matches. It is the evaluator's thread_reply INPUT and not a verdict;
 * the recipient still decides with its own mute, level and schedule. */
/* `broadcast_stored` as on BROADCAST (REQ-221): written after `participant`.
 * `also_channel` 1: the reply is also in the channel's main scroll (REQ-062),
 * written after `broadcast_stored` -- one frame, so a client shows it once. */
typedef struct { uint64_t message_id; uint64_t channel_id; uint64_t parent_id; uint64_t author_id; uint64_t server_time; uint32_t reply_count; uint8_t participant; ocw_slice body;
                 uint16_t n_attach; ocw_attach_entry attach[OCW_MAX_ATTACH];
                 uint8_t broadcast_stored;
                 uint8_t also_channel;
                 /* The AI client the reply was posted through (AUTH.md §8.13),
                  * empty for none: after `also_channel`, ahead of the body
                  * (version 51). */
                 ocw_slice via;
                 /* As of protocol 58: the reply's kind (OCW_MSG_KIND_*) and, for a
                  * call's message, its call -- after also_channel on the wire. */
                 uint8_t kind; uint64_t call_id;
                 /* As of protocol 104: the name and icon an app posted it
                  * under, empty for its own -- after `via`, ahead of the body. */
                 ocw_slice author_name, author_icon; } ocw_thread_reply;
typedef struct { uint64_t channel_id; uint64_t parent_id; } ocw_list_thread;
/* THREAD is the terminator of a LIST_THREAD response: the daemon streams the
 * replies as THREAD_REPLY frames (each self-framed, so a 64KB body is fine),
 * then this frame closes the stream — mirroring BACKFILL_DONE (§6.2). */
typedef struct { uint64_t parent_id; uint32_t count; uint8_t truncated; } ocw_thread;
/* THREAD_META: a parent's thread, in backfill and live after a reply is posted
 * or deleted. `repliers` are the most recent distinct authors of its replies
 * that are not deleted, newest first (REQ-060). */
#define OCW_THREAD_REPLIERS_MAX 3
typedef struct {
    uint64_t message_id; uint32_t reply_count; uint64_t last_reply_at;
    uint8_t  n_repliers; uint64_t repliers[OCW_THREAD_REPLIERS_MAX];
} ocw_thread_meta;
/* `topic` and `description` as of protocol 63: "" for none (OCW_MAX_TOPIC,
 * OCW_MAX_DESCRIPTION). */
typedef struct { ocw_slice name; uint8_t is_public; ocw_slice topic, description; } ocw_create_channel;
/* A search channel (protocol 89): `scope` one of these, fixed at creation. */
#define OCW_SEARCH_SCOPE_PUBLIC   0u   /* public channels only: it may take members */
#define OCW_SEARCH_SCOPE_PERSONAL 1u   /* also its creator's private channels and DMs: its creator alone */
#define OCW_MAX_SEARCH_CHANNELS   20u  /* that one person holds */
#define OCW_SEARCH_QUERY_MAX      512u /* bytes of a query */
typedef struct { ocw_slice name; ocw_slice query; uint8_t scope; } ocw_create_search_channel;
typedef struct { uint64_t channel_id; ocw_slice query; } ocw_set_search_query;
typedef struct { uint64_t channel_id; ocw_slice query; uint8_t scope; uint64_t creator_id; } ocw_search_channel_info;
typedef struct { uint64_t channel_id; uint8_t op; ocw_slice value; } ocw_update_channel;

/* Saved items (REQ-231) — private, so SAVED_UPDATED goes to the actor only.
 * `remind_at_ms` is the item's reminder (REQ-283), 0 for none: on SAVE_ITEM with
 * op ADD it is set (a reminder on an unsaved message saves it), and 0 clears
 * it; REMOVE takes the reminder with the item. */
typedef struct { uint64_t message_id; uint8_t op; uint64_t remind_at_ms; } ocw_save_item;
typedef struct { uint64_t message_id; uint8_t op; uint64_t saved_at; uint64_t remind_at_ms;
                 uint64_t done_at_ms; } ocw_saved_updated;   /* done_at_ms 0: not done */
typedef struct { uint64_t message_id; uint64_t channel_id; uint64_t author_id;
                 uint64_t server_time; uint64_t saved_at; ocw_slice body;
                 ocw_slice attach_name;
                 uint8_t action;   /* as ocw_pinned_msg's (REQ-058) */
                 uint64_t remind_at_ms;
                 uint64_t done_at_ms; } ocw_saved_msg;

/* To-do items (REQ-231): a person's own, not a message. SET_TODO's `id` is 0 to
 * add; `text` (1 to OCW_TODO_TEXT_MAX bytes) for add and edit; `due_ms` and
 * `remind_at_ms` (0: none) for add and edit. Each change is told to all of the
 * person's connections as TODO_ITEM (`deleted` 1 for one gone); at sign-in all
 * open ones and those done in the last 30 days, then TODOS with their number. */
#define OCW_TODO_ADD    1u
#define OCW_TODO_EDIT   2u
#define OCW_TODO_DELETE 3u
#define OCW_TODO_DONE   4u
#define OCW_TODO_UNDONE 5u
#define OCW_TODO_TEXT_MAX  500u
#define OCW_TODO_OPEN_MAX  500u
typedef struct { uint8_t op; uint64_t id; ocw_slice text; uint64_t due_ms; uint64_t remind_at_ms; } ocw_set_todo;
typedef struct { uint64_t id; ocw_slice text; uint64_t due_ms; uint64_t remind_at_ms; uint64_t done_at_ms;
                 uint64_t created_at_ms; uint8_t deleted; } ocw_todo_item;
ocw_result ocw_encode_set_todo(ocw_wbuf *w, uint16_t version, const ocw_set_todo *m);
ocw_result ocw_decode_set_todo(ocw_rbuf *p, ocw_set_todo *m);
ocw_result ocw_encode_todo_item(ocw_wbuf *w, uint16_t version, const ocw_todo_item *m);
ocw_result ocw_decode_todo_item(ocw_rbuf *p, ocw_todo_item *m);
ocw_result ocw_encode_todos(ocw_wbuf *w, uint16_t version, uint32_t count);
ocw_result ocw_decode_todos(ocw_rbuf *p, uint32_t *count);
typedef struct { uint32_t count; } ocw_saved;
/* Collapsed messages: one person's, on every device of theirs. SET_COLLAPSED
 * folds a message away (on 1) or opens it (on 0); COLLAPSED_UPDATED says so to
 * each of that person's connections, and backfill replays their folded ones. */
typedef struct { uint64_t message_id; uint8_t on; } ocw_set_collapsed;

/* Activity (REQ-139). `actor_id` is who did the thing; `text` is the message
 * body for a mention or reply, and the emoji for a reaction. */
typedef struct { uint8_t kind; uint64_t message_id; uint64_t channel_id;
                 uint64_t actor_id; uint64_t at; ocw_slice text;
                 /* 1 when the message is an action (REQ-058): text is its
                  * action text and actor_id its actor. */
                 uint8_t action; } ocw_activity_entry;
typedef struct { uint32_t count; uint64_t seen_at; } ocw_activity;
/* CHANNEL_INFO is the channel-state frame: the ack for create/join/leave/
 * invite/remove, and (ARCH-93) the fan-out when a topic/name/archive changes.
 * `peer_id` used to be an "optional trailing" field written only for DMs; that
 * trick does not survive a SECOND optional field, so as of REQ-034/035/036 the
 * layout is fixed and peer_id is always written (0 when not a DM). */
/* A group DM (REQ-056). The ids are the OTHER participants; the daemon adds the
 * caller. Capped because a group DM with fifty people in it is a channel, and
 * pretending otherwise gives you a conversation nobody can name or leave. */
#define OCW_MAX_GROUP_DM 8u

/* `peers` carries a GROUP DM's participants (REQ-056), so a client can title the
 * conversation on first paint instead of fetching a roster per group. Empty for a
 * channel and for a 1:1 DM, whose single other participant is `peer_id`. */
/* A channel's managers (REQ-036b): members who may rename, archive and
 * unarchive it, beside owners and admins. At most this many. */
#define OCW_MAX_CHANNEL_MANAGERS 64u
typedef struct { uint64_t channel_id; uint8_t kind; ocw_slice name; uint8_t is_public; uint8_t joined; uint64_t created_at;
                 uint64_t peer_id; ocw_slice topic; uint8_t archived;
                 uint16_t n_peers; uint64_t peers[OCW_MAX_GROUP_DM + 1];
                 uint8_t e2e;   /* 1: an end-to-end encrypted DM (PRIVATE-DM.md) */
                 /* As of protocol 42: who made the channel (0 when unknown, and
                  * for a DM), and its managers (REQ-036b). */
                 uint64_t creator_id;
                 uint16_t n_managers; uint64_t managers[OCW_MAX_CHANNEL_MANAGERS];
                 /* As of protocol 71: who may post, OCW_POST_*. */
                 uint8_t post_policy;
                 /* As of protocol 80: who may start a call from it, OCW_CALLS_*. */
                 uint8_t call_policy;
                 /* As of protocol 96: the tabs hidden in it, OCW_TAB_*. */
                 uint8_t hidden_tabs; } ocw_channel_info;
typedef struct { uint64_t channel_id; } ocw_channel_ref;                       /* JOIN / LEAVE */
typedef struct { uint64_t channel_id; uint64_t user_id; } ocw_channel_member_op; /* INVITE / REMOVE */
/* CHANNEL_LIST entry. `last_message_at`/`unread` were added 2026-07-27 so a
 * client that keeps no local cache (ARCH-88) can order and badge the sidebar on
 * first paint rather than only after backfill. This amends the v1 layout in
 * place rather than riding a trailing block, because the entries are packed
 * sequentially and r_done() rejects leftover bytes — and client and daemon ship
 * from this one file (ARCH-61), so they change together. */
typedef struct { uint64_t channel_id; ocw_slice name; uint8_t is_public; uint8_t joined; uint8_t kind;
                 uint64_t last_message_at; uint32_t unread; uint64_t peer_id;
                 ocw_slice topic; uint8_t archived; uint64_t created_at;
                 /* The newest top-level message, for a scannable list: a client
                  * that caches nothing (ARCH-88) has no other way to show one. */
                 ocw_slice preview; uint64_t preview_author;
                 /* 1 when that message is an action (REQ-058): preview is then
                  * its action text, read "<preview_author> <preview>". */
                 uint8_t preview_action;
                 uint16_t n_peers; uint64_t peers[OCW_MAX_GROUP_DM + 1];
                 uint8_t e2e;   /* as CHANNEL_INFO's */
                 /* When I last opened it (CHANNEL_VISITED), or joined it when
                 * never; 0 when not a member. And 0 when I am in only through
                 * a group, so cannot leave it alone (protocol 62). */
                 uint64_t last_visit; uint8_t may_leave;
                 uint8_t post_policy;   /* as CHANNEL_INFO's; 71 */
                 /* As of protocol 73: put out of this person's sidebar (a DM). */
                 uint8_t closed;
                 uint8_t call_policy;   /* as CHANNEL_INFO's; 80 */
                 uint32_t member_count;   /* its members; 92 */
                 uint8_t hidden_tabs; } ocw_channel_list_entry;   /* as CHANNEL_INFO's; 96 */
/* A DM's conversion to a private channel (protocol 74). */
typedef struct { uint64_t channel_id; ocw_slice name; } ocw_propose_dm_conversion;
typedef struct { uint64_t channel_id; uint8_t agree; } ocw_answer_dm_conversion;
typedef struct { uint64_t channel_id; uint64_t proposed_by; ocw_slice name;
                 uint16_t count; uint64_t agreed[OCW_MAX_GROUP_DM + 1]; } ocw_dm_conversion;
ocw_result ocw_encode_propose_dm_conversion(ocw_wbuf *w, uint16_t version, const ocw_propose_dm_conversion *m);
ocw_result ocw_decode_propose_dm_conversion(ocw_rbuf *r, ocw_propose_dm_conversion *m);
ocw_result ocw_encode_answer_dm_conversion(ocw_wbuf *w, uint16_t version, const ocw_answer_dm_conversion *m);
ocw_result ocw_decode_answer_dm_conversion(ocw_rbuf *r, ocw_answer_dm_conversion *m);
ocw_result ocw_encode_withdraw_dm_conversion(ocw_wbuf *w, uint16_t version, uint64_t channel_id);
ocw_result ocw_decode_withdraw_dm_conversion(ocw_rbuf *r, uint64_t *channel_id);
ocw_result ocw_encode_dm_conversion(ocw_wbuf *w, uint16_t version, const ocw_dm_conversion *m);
ocw_result ocw_decode_dm_conversion(ocw_rbuf *r, ocw_dm_conversion *m);
typedef struct { uint64_t user_id; } ocw_open_dm;
/* Incoming-webhook management (REQ-170). CREATE_WEBHOOK asks for a token scoped
 * to a channel; WEBHOOK_INFO returns the id + the raw 32-byte token (shown once,
 * the client hex-encodes it into the POST URL). */
typedef struct { uint64_t channel_id; ocw_slice label; } ocw_create_webhook;
typedef struct { uint64_t webhook_id; uint64_t channel_id; ocw_slice token; } ocw_webhook_info;
typedef struct { uint64_t channel_id; } ocw_list_webhooks;
typedef struct { uint64_t webhook_id; uint64_t channel_id; ocw_slice label; uint8_t disabled; } ocw_webhook_list_entry;
typedef struct { uint16_t count; const ocw_webhook_list_entry *entries; } ocw_webhook_list;  /* tokens never listed */
/* ROTATE replies with a WEBHOOK_INFO carrying the new token — the same
 * shown-once frame CREATE uses, because it is the same situation. */
typedef struct { uint64_t webhook_id; uint8_t disabled; } ocw_set_webhook_state;
typedef struct { uint64_t webhook_id; } ocw_rotate_webhook;
/* / `message_id` 0 in SET_READ_CURSOR means "everything unread". */
/* / `expires_at` 0 means "until I change it"; the DAEMON enforces the
 * expiry, because a client that is not running cannot clear its own status. */
typedef struct { ocw_slice emoji; ocw_slice text; uint64_t expires_at; } ocw_set_status;
/* The whole profile in one frame, because it is edited on one screen (REQ-240)
 * and a field-at-a-time wire would make Cancel mean "some of it stuck". */
typedef struct { ocw_slice full_name; ocw_slice title; ocw_slice pronouns;
                 ocw_slice phone; ocw_slice timezone;
                 /* The voice this person is read aloud in (REQ-292): one of the
                  * ids TTS_INFO listed, or empty to keep the default. */
                 ocw_slice voice_id;
                 /* As of protocol 86: how their name is said, as written for a
                 * reader ("DAH-na LEE"); empty clears it. */
                 ocw_slice pronunciation; } ocw_set_profile;
/* An id, not bytes: the image goes up through the ordinary attachment
 * upload (REQ-140) and this points at the result, so dedup, size caps and the blob
 * store all keep working. 0 clears the avatar. */
typedef struct { uint64_t attachment_id; } ocw_set_avatar;
/* User groups (REQ-307-309). A handle is what `@` names: the mention scanner's
 * characters ([A-Za-z0-9._-]), not beginning with a digit, compared without
 * case. The caps keep the whole group in one frame. */
#define OCW_GROUP_HANDLE_MAX   48u
#define OCW_GROUP_NAME_MAX     80u
#define OCW_GROUP_DESC_MAX     500u
#define OCW_MAX_GROUP_MEMBERS  1024u   /* people in one group */
#define OCW_MAX_GROUP_OP       256u    /* people added or removed by one frame */
#define OCW_MAX_GROUPS         256u    /* groups in a workspace */
#define OCW_MAX_CHANNEL_GROUPS 32u     /* groups one channel can have */
typedef struct { ocw_slice handle; ocw_slice name; ocw_slice description; } ocw_create_group;
typedef struct { uint64_t group_id; ocw_slice handle; ocw_slice name; ocw_slice description; } ocw_update_group;
typedef struct { uint64_t group_id; } ocw_group_ref;               /* DELETE_GROUP, GROUP_DELETED */
typedef struct { uint64_t group_id; uint16_t count; uint64_t user_ids[OCW_MAX_GROUP_OP]; } ocw_group_members_op;
typedef struct { uint64_t group_id; ocw_slice handle; ocw_slice name; ocw_slice description;
                 uint64_t created_by; uint16_t count; const uint64_t *members; } ocw_group_info;
typedef struct { uint16_t count; } ocw_groups_end;
typedef struct { uint64_t channel_id; uint64_t group_id; } ocw_channel_group_op;
typedef struct { uint64_t channel_id; uint16_t count; const uint64_t *group_ids; } ocw_channel_groups;
/* The members a channel has only through a group (REQ-309); capped like a member list. */
typedef struct { uint64_t channel_id; uint16_t count; const uint64_t *user_ids; } ocw_channel_via_group;
typedef struct { uint64_t channel_id; uint64_t message_id; uint16_t total; } ocw_mention_unresolved_more;
/* Critical failures (REQ-263). An entry is one failure, by what failed (`key`,
 * stable: "tls.obtain"), in the latest words (`message`); `count` times between
 * `first_ms` and `last_ms`; `current` while it still holds; `acked` once an
 * owner or admin has acknowledged it. */
#define OCW_MAX_ALERTS         100
#define OCW_MAX_ALERT_KEY       64
#define OCW_MAX_ALERT_MESSAGE  400
typedef struct { uint32_t unacked; uint32_t current; } ocw_alerts_summary;
typedef struct { uint64_t channel_id; uint64_t message_id; } ocw_restore;
/* An edited message's earlier versions (REQ-051): what each edit replaced,
 * newest first, each with when it was replaced; at most OCW_MAX_MESSAGE_VERSIONS.
 * A message never edited has none. */
#define OCW_MAX_MESSAGE_VERSIONS 20u
typedef struct { uint64_t channel_id; uint64_t message_id; } ocw_get_message_versions;
typedef struct { uint64_t replaced_at; ocw_slice body; } ocw_message_version;
typedef struct { uint64_t channel_id; uint64_t message_id; uint16_t count;
                 const ocw_message_version *versions; } ocw_message_versions;

/* Reminders (REQ-283): for oneself, another person (`target_user_id`) or a
 * channel (`target_channel_id`), at `at_ms`, once or repeating; optionally
 * about a message. SET_REMINDER's `op`: set (id 0 adds), delete, or list
 * (nothing changes). Each is answered by REMINDERS, the creator's own. */
#define OCW_REMINDER_SET      0u
#define OCW_REMINDER_DELETE   1u
#define OCW_REMINDER_LIST     2u
#define OCW_REPEAT_NONE       0u
#define OCW_REPEAT_DAILY      1u
#define OCW_REPEAT_WEEKDAYS   2u
#define OCW_REPEAT_WEEKLY     3u
#define OCW_REPEAT_MONTHLY    4u
#define OCW_MAX_REMINDERS     100u
#define OCW_REMINDER_TEXT_MAX 500u
typedef struct { uint64_t reminder_id; uint8_t op; uint64_t target_user_id; uint64_t target_channel_id;
                 uint64_t message_id; uint64_t at_ms; uint8_t repeat; ocw_slice text; } ocw_set_reminder;
typedef struct { uint64_t reminder_id; uint64_t target_user_id; uint64_t target_channel_id;
                 uint64_t message_id; uint64_t next_at_ms; uint8_t repeat; ocw_slice text; } ocw_reminder_entry;
typedef struct { uint16_t count; const ocw_reminder_entry *entries; } ocw_reminders;

/* Recently deleted files (REQ-052): at most OCW_MAX_DELETED_FILES, newest
 * deletion first. RESTORE_FILE posts one as a new message in its channel. */
#define OCW_MAX_DELETED_FILES 200u
typedef struct { uint64_t attachment_id; uint64_t channel_id; ocw_slice filename; uint64_t size;
                 uint64_t deleted_at; uint64_t deleted_by; uint64_t uploader_id; } ocw_deleted_file;
typedef struct { uint16_t count; const ocw_deleted_file *files; } ocw_deleted_files;
typedef struct { uint64_t attachment_id; } ocw_restore_file;

/* Workspace linkifiers (MARKDOWN.md §4): a pattern (oct/re.h, at most 200
 * bytes) and an https address with {1}..{9} for its groups (at most 300).
 * SET_LINKIFIER's `op`: 0 set (id 0 adds; `position` 0 keeps it, or puts a
 * new one last), 1 delete. At most OCW_MAX_LINKIFIERS. */
#define OCW_MAX_LINKIFIERS 50u
typedef struct { uint64_t linkifier_id; uint8_t op; uint16_t position; ocw_slice pattern; ocw_slice address; } ocw_set_linkifier;
typedef struct { uint64_t linkifier_id; uint16_t position; ocw_slice pattern; ocw_slice address; } ocw_linkifier_entry;
typedef struct { uint16_t count; const ocw_linkifier_entry *entries; } ocw_linkifiers;
typedef struct { uint64_t id; uint64_t first_ms; uint64_t last_ms; uint32_t count;
                 uint8_t current; uint8_t acked; ocw_slice key; ocw_slice message; } ocw_alert;
typedef struct { uint16_t count; const ocw_alert *alerts; } ocw_alerts;
typedef struct { uint64_t alert_id; } ocw_alert_ack;
typedef struct { uint16_t count; uint64_t user_ids[OCW_MAX_GROUP_DM]; } ocw_open_group_dm;
/* People added to a DM, in place (PROTOCOL.md §5.16g): the conversation keeps its
 * id and history. `history` says what the new people may read: everything, or
 * only what comes after they were added. */
enum { OCW_DM_HISTORY_FULL = 0, OCW_DM_HISTORY_FROM_NOW = 1 };
typedef struct { uint64_t channel_id; uint8_t history; uint16_t count; uint64_t user_ids[OCW_MAX_GROUP_DM]; } ocw_add_to_dm;
/* Custom emoji (REQ-072). The image is an attachment id for the same reason an
 * avatar is: the store already handles upload, caps, dedup and reclamation. The
 * NAME is the identity — `:shipit:` must mean one image workspace-wide, or every
 * message containing it is ambiguous. */
#define OCW_EMOJI_NAME_MAX 48u
#define OCW_MAX_CUSTOM_EMOJI 512u
typedef struct { ocw_slice name; uint64_t attachment_id; } ocw_add_emoji;
typedef struct { ocw_slice name; } ocw_delete_emoji;
/* A rename keeps the old name as an alias of the same image (REQ-072): at most
 * OCW_MAX_EMOJI_ALIASES per emoji and OCW_MAX_EMOJI_ALIASES_TOTAL in a workspace,
 * which keeps the whole catalogue inside one EMOJI_LIST frame. */
#define OCW_MAX_EMOJI_ALIASES        8u
#define OCW_MAX_EMOJI_ALIASES_TOTAL  256u
typedef struct { ocw_slice name; uint64_t attachment_id; uint64_t created_by;
                 /* As of protocol 43: when it was added, and its old names. */
                 uint64_t created_at;
                 uint8_t n_aliases; ocw_slice aliases[OCW_MAX_EMOJI_ALIASES]; } ocw_emoji_entry;
typedef struct { ocw_slice name; ocw_slice new_name; } ocw_rename_emoji;
typedef struct { uint16_t count; const ocw_emoji_entry *entries; } ocw_emoji_list;
/* Everything a card shows about one person. `phone` is here and NOT on
 * USER_LIST: this frame goes to the one person who asked for the card, where a
 * roster fan-out would hand every member's number to everybody. */
/* A workspace's own profile fields (department, location, manager): defined by
 * an owner or admin, each plain text or a link, in `position` order. A person's
 * values ride PROFILE_INFO; one for a field the workspace no longer has is not
 * sent. A link value starts https://. */
#define OCW_MAX_PROFILE_FIELDS      20u
#define OCW_PROFILE_FIELD_LABEL_MAX 64u
#define OCW_PROFILE_FIELD_VALUE_MAX 200u
#define OCW_PROFILE_FIELD_TEXT      0u
#define OCW_PROFILE_FIELD_LINK      1u
#define OCW_PROFILE_FIELD_DATE      2u   /* YYYY-MM-DD, a real calendar day */
#define OCW_PROFILE_FIELD_PERSON    3u   /* a person's user id, in decimal */
#define OCW_PROFILE_FIELD_SECTION_MAX 32u   /* a field's section name; "" for none */
#define OCW_PROFILE_FIELD_SET       0u   /* field_id 0 adds one; otherwise renames it */
#define OCW_PROFILE_FIELD_DELETE    1u   /* and every value anyone gave it */
/* `position` 0 on an add puts the field last, on a rename keeps where it is. */
typedef struct { uint64_t field_id; uint8_t op; uint8_t kind; uint16_t position; ocw_slice label;
                 ocw_slice section; } ocw_set_profile_field;   /* section: as of protocol 61 */
typedef struct { uint64_t field_id; uint8_t kind; uint16_t position; ocw_slice label;
                 ocw_slice section; } ocw_profile_field;       /* section: as of protocol 61 */
typedef struct { uint8_t count; const ocw_profile_field *fields; } ocw_profile_fields;
/* SET_PROFILE_FIELD_VALUE, and each value PROFILE_INFO carries. */
typedef struct { uint64_t field_id; ocw_slice value; } ocw_profile_field_value;
typedef struct { uint64_t user_id; ocw_slice display_name; ocw_slice email;
                 ocw_slice status_emoji; ocw_slice status_text; uint64_t status_expires;
                 ocw_slice title; ocw_slice timezone; uint64_t avatar_id;
                 uint8_t role; ocw_slice full_name; ocw_slice pronouns;
                 ocw_slice phone; ocw_slice voice_id;
                 /* As of protocol 40: the person's values for the workspace's
                  * profile fields, those they filled. */
                 uint8_t n_fields; ocw_profile_field_value fields[OCW_MAX_PROFILE_FIELDS];
                 /* As of protocol 41: out of office, as on USER_LIST. */
                 uint64_t ooo_start, ooo_end; ocw_slice ooo_message;
                 /* As of protocol 86: how their name is said. */
                 ocw_slice pronunciation; } ocw_profile_info;
/* Out of office (REQ-122): apart from the custom status, which shows beside
 * it. `end_ms` 0, or a time already past, clears it; a message is at most
 * OCW_OOO_MESSAGE_MAX bytes. */
#define OCW_OOO_MESSAGE_MAX 280u
typedef struct { uint64_t start_ms, end_ms; ocw_slice message; } ocw_set_out_of_office;
/* Counts, not rows: the column shows "#design 12", so the wire carries
 * exactly that and nothing more. */
/* REQ-182. `current` marks the connection asking — you should be able to tell which
 * row is the machine in front of you before revoking one. No token, ever: only its
 * hash is stored. */
typedef struct { uint64_t session_id; uint64_t created_at; uint64_t last_seen;
                 uint64_t expires_at; uint8_t current; ocw_slice device_label; } ocw_session_entry;
typedef struct { uint16_t count; const ocw_session_entry *entries; } ocw_session_list;
typedef struct { uint64_t channel_id; uint32_t count; } ocw_file_channel_entry;
typedef struct { uint16_t count; const ocw_file_channel_entry *entries; } ocw_file_channels;
/* `minutes` (REQ-137): with `muted` 1, how long from now, cut to a week as
 * SET_SNOOZE's are; 0 mutes until unmuted. Since protocol 52. */
typedef struct { uint64_t channel_id; uint8_t muted; uint32_t minutes; } ocw_set_mute;
typedef struct { uint64_t channel_id; uint64_t message_id; } ocw_set_read_cursor;
typedef struct { uint64_t webhook_id; } ocw_delete_webhook;
typedef struct { uint64_t webhook_id; } ocw_webhook_deleted;
typedef struct { uint8_t status; } ocw_set_presence;
/* `dnd` is the pause/schedule FACT for other people (REQ-122/278) — one bit,
 * never the end time. Appended after `status`, and decoded tolerantly, so a peer
 * built before it existed still reads the frame it always read. */
typedef struct { uint64_t user_id; uint8_t status; uint8_t dnd; } ocw_presence_update;
/* `thread_root` (REQ-121): the thread the typer is composing in, 0 for the
 * channel's main scroll. Appended to both: protocol 36. */
typedef struct { uint64_t channel_id; uint64_t thread_root; } ocw_typing;
typedef struct { uint64_t channel_id; uint64_t user_id; uint64_t thread_root; } ocw_typing_update;
/* Notification preferences (REQ-130/131). */
typedef struct { uint64_t channel_id; uint8_t level; } ocw_set_notify_pref;
/* The notification schedule (REQ-136, ARCH-103). `mode`: 0 off, 1 every day,
 * 2 weekdays, 3 custom. `start_min`/`end_min` are the ALLOWED window for modes 1
 * and 2; mode 3 reads the per-weekday rows instead, weekday 0 = Sunday.
 *
 * `tz_offset_min` rides along because the window is meaningless without it: the
 * day boundaries are the user's local ones, and only the client knows the zone
 * (the same reason SET_SNOOZE carries minutes rather than an instant). */
#define OCW_SCHEDULE_DAYS 7u
enum { OCW_DND_OFF = 0, OCW_DND_EVERY_DAY = 1, OCW_DND_WEEKDAYS = 2, OCW_DND_CUSTOM = 3 };
/* Or'd into `mode` on SCHEDULE: the member set none of their own, so this is
 * the workspace's default (OPENCHIME_DEFAULT_QUIET_HOURS), resolved. Alone on
 * SET_SCHEDULE: drop my own and follow the default again. */
#define OCW_DND_FROM_DEFAULT 0x80u
#define OCW_DND_MODE(m) ((uint8_t)((m) & 0x7Fu))
typedef struct { uint8_t weekday; uint8_t enabled; uint16_t start_min; uint16_t end_min; } ocw_schedule_day;
typedef struct { uint8_t mode; int16_t tz_offset_min;
                 uint16_t start_min, end_min;
                 uint8_t count; const ocw_schedule_day *days; } ocw_schedule;
/* Keyword alerts and priority people (REQ-135). Both are REPLACE-the-whole-list
 * ops: the lists are short, and a client that edits one has the whole thing in
 * front of it — an add/remove pair would need ids for terms that are their own
 * identity. */
#define OCW_MAX_KEYWORDS 64u
#define OCW_MAX_PRIORITY 64u
#define OCW_KEYWORD_MAX  64u
typedef struct { uint8_t count; const ocw_slice *terms; } ocw_set_keywords;
typedef struct { uint8_t count; const uint64_t *people; } ocw_set_priority;
typedef struct { uint8_t n_terms; const ocw_slice *terms;
                 uint8_t n_people; const uint64_t *people; } ocw_alert_prefs;
/* Muted people: the people one person has chosen to stop hearing from. Their
 * messages, replies, reactions and mentions notify that person nowhere and count
 * as unread for nobody who muted them, and a client shows them folded away until
 * revealed. Kept by the daemon so every device and push agree; the muted person
 * is told nothing and sees no change. */
#define OCW_MAX_MUTED_USERS 256u
typedef struct { uint64_t muted_id; uint8_t on; } ocw_set_user_mute;
typedef struct { uint16_t count; const uint64_t *ids; } ocw_muted_users;
/* Blocks and DM privacy. A block is its blocker's alone and is never shown to
 * the person blocked: they cannot start a direct conversation with the blocker,
 * and what they send into one they already share is kept for its other members
 * but withheld from the blocker, live and in backfill, for good. DM privacy
 * says who may start a new direct conversation with a person: anyone, or
 * nobody. A refusal of either kind is the same OCW_ERR_DM_REFUSED. */
#define OCW_MAX_BLOCKS        256u
#define OCW_BLOCK_LIST_MAX    500u
#define OCW_DM_PRIVACY_ANYONE 0u
#define OCW_DM_PRIVACY_NOBODY 1u
typedef struct { uint64_t blocked_id; uint8_t on; } ocw_set_block;
typedef struct { uint8_t dm_privacy; uint16_t count; const uint64_t *ids; } ocw_blocks;
typedef struct { uint64_t blocker_id, blocked_id, since_ms; } ocw_block_entry;
typedef struct { uint16_t count; const ocw_block_entry *entries; } ocw_block_list;

/* One thread in the aggregated view (REQ-062). `unread` counts replies by other
 * people past my per-thread cursor — a channel cursor cannot answer this, since
 * reading a channel says nothing about whether I read its threads.
 *
 * `following` is whether I would be notified: participation is derived (I wrote
 * the root or a reply), so the flag reports the resolved answer rather than the
 * presence of a row (ARCH-104). */
#define OCW_MAX_THREADS 100u
enum { OCW_THREADF_ALL = 0, OCW_THREADF_UNREAD = 1 };
typedef struct {
    uint64_t root_id, channel_id, root_author;
    uint64_t root_at, last_reply_at;
    uint32_t reply_count, unread;
    uint8_t  following;
    ocw_slice preview;
    uint8_t  action;   /* the root is an action; preview is its text (REQ-058) */
} ocw_thread_summary;
typedef struct { uint8_t filter; } ocw_list_threads;
typedef struct { uint32_t count; } ocw_threads;
typedef struct { uint64_t root_id, channel_id; uint8_t on; } ocw_set_thread_follow;
/* `up_to` 0 means "everything in it", which is what opening a thread means. */
typedef struct { uint64_t root_id, up_to; } ocw_mark_thread_read;

/* Minutes east of UTC at the moment of sending (ARCH-103). Signed: west of
 * Greenwich is negative, and the range spans -720..+840 including the offsets
 * that are not whole hours. */
typedef struct { int16_t tz_offset_min; } ocw_set_tz_offset;

/* REQ-278. Minutes FROM NOW, as Slack's API takes them: the presets are all
 * durations, and only the client knows the timezone that turns "until tomorrow"
 * into an instant. 0 ends the pause — there is no second op. */
typedef struct { uint32_t minutes; } ocw_set_snooze;
/* The absolute instant it ends, 0 for "not paused". Self-only: other people
 * learn THAT you are not to be disturbed, never when you are back (REQ-122). */
typedef struct { uint64_t until_ms; } ocw_snooze;

/* Push device-token registration (REQ-132). platform: OCW_PUSH_APNS / OCW_PUSH_FCM. */
#define OCW_PUSH_APNS        0u
#define OCW_PUSH_FCM         1u
#define OCW_DEVICE_TOKEN_MAX 512u
typedef struct { uint8_t platform; ocw_slice token; } ocw_register_device_token;
/* A token as APNs (hex) and FCM (letters, digits, `_`, `-`, `:`, `.`) issue them,
 * 1 to OCW_DEVICE_TOKEN_MAX-1 bytes: anything else is no real device's, and a
 * quote or a backslash would break the JSON it is sent in. */
int ocw_device_token_ok(const uint8_t *tok, size_t len);
typedef struct { uint8_t ok; uint16_t code; } ocw_device_token_ack;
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
                 uint64_t muted_until_ms; } ocw_notify_pref_entry;
/* SET_CHANNEL_THREAD_FOLLOW: follow every thread in a conversation, or stop. */
typedef struct { uint64_t channel_id; uint8_t on; } ocw_set_channel_thread_follow;
typedef struct { uint8_t level; } ocw_set_notify_default;
/* An email address of a channel's, or, with `channel_id` 0, of one's own (REQ-177,
 * REQ-409). `policy` is who may write to it, `allow` the addresses and "@domain"s
 * when it is a list. `sources` is nonzero when this server receives email. */
#define OCW_MAIL_SHOW  0u
#define OCW_MAIL_ON    1u   /* on, or its senders changed */
#define OCW_MAIL_RENEW 2u   /* another address; the one before is good for a day */
#define OCW_MAIL_OFF   3u
#define OCW_MAIL_ANYONE  0u
#define OCW_MAIL_MEMBERS 1u
#define OCW_MAIL_LIST    2u
#define OCW_MAIL_ME      3u
#define OCW_MAIL_ALLOW_MAX 2000u
typedef struct { uint8_t op; uint64_t channel_id; uint8_t policy; ocw_slice allow; } ocw_mail_address;
typedef struct { uint64_t channel_id; uint8_t sources, on, policy; ocw_slice address, allow; } ocw_mail_address_info;
ocw_result ocw_encode_mail_address(ocw_wbuf *w, uint16_t version, const ocw_mail_address *m);
ocw_result ocw_decode_mail_address(ocw_rbuf *p, ocw_mail_address *m);
ocw_result ocw_encode_mail_address_info(ocw_wbuf *w, uint16_t version, const ocw_mail_address_info *m);
ocw_result ocw_decode_mail_address_info(ocw_rbuf *p, ocw_mail_address_info *m);
/* Write to somebody outside by email (REQ-414): the conversation with them, a
 * private channel, made if there is none. */
ocw_result ocw_encode_open_email_conversation(ocw_wbuf *w, uint16_t version, ocw_slice address);
ocw_result ocw_decode_open_email_conversation(ocw_rbuf *p, ocw_slice *address);
/* A person's email (REQ-365 to REQ-367, EMAIL.md): a mail about an unread mention
 * or DM `delay_min` after it (10, 30, 60 or 240); a digest on `digest_days`
 * (bit 0 Sunday) at `digest_min` of their day; and one when their account signs
 * in on a new device. `levels` is the server's to say: what it and the
 * workspace allow. */
#define OCW_EMAIL_PROVIDER    1u   /* this server sends email */
#define OCW_EMAIL_WS_MENTIONS 2u   /* the workspace sends mention email */
#define OCW_EMAIL_WS_DIGEST   4u   /* ...and digests */
typedef struct { uint8_t levels, mentions; uint16_t delay_min; uint8_t digest, digest_days; uint16_t digest_min; uint8_t new_signin; } ocw_email_prefs;
ocw_result ocw_encode_set_email_prefs(ocw_wbuf *w, uint16_t version, const ocw_email_prefs *m);
ocw_result ocw_encode_email_prefs(ocw_wbuf *w, uint16_t version, const ocw_email_prefs *m);
ocw_result ocw_decode_email_prefs(ocw_rbuf *p, ocw_email_prefs *m);   /* both: the same fields */
/* `notify_default` (REQ-134) rides here so a client learns the fallback with the rest
 * of its notification state, rather than needing a second round trip. Appended at the
 * END of the fixed fields, before the repeated list, which is a layout change — and
 * the reason it lands in the same release as protocol 3. */
/* The DND window's three fields left with REQ-136: the schedule is its own frame
 * now, and three stale fields describing the opposite sense would have read
 * correctly while being wrong. */
typedef struct { uint8_t notify_default;
                 uint16_t count; const ocw_notify_pref_entry *entries; } ocw_notify_prefs;
/* Synced client settings bucket (the daemon-side layer of the client config). */
/* `recipients` is a comma-separated user-id list, used only when channel_id is 0
 * — a draft written before it was addressed (REQ-229, ARCH-101 as amended). */
/* `name` makes it a NAMED draft (REQ-223), one of up to OCW_MAX_NAMED_DRAFTS a
 * conversation keeps beside its composer's; `draft_id` names one to replace,
 * or with an empty body to delete, 0 for a new one. The composer's own draft
 * has no name. */
#define OCW_MAX_NAMED_DRAFTS 10
#define OCW_DRAFT_NAME_MAX   80
typedef struct { uint64_t channel_id; uint64_t thread_root;
                 ocw_slice recipients; ocw_slice body;
                 uint64_t draft_id; ocw_slice name; } ocw_set_draft;
/* `id` distinguishes UNADDRESSED drafts from each other: they all have
 * channel_id 0, so the conversation key cannot tell them apart. */
typedef struct { uint64_t id; uint64_t channel_id; uint64_t thread_root;
                 uint64_t updated_ms; ocw_slice recipients; ocw_slice body;
                 ocw_slice name; } ocw_draft;   /* name: a named draft's, "" the composer's */

enum { OCW_SCHED_PENDING = 0, OCW_SCHED_SENT = 1, OCW_SCHED_FAILED = 2, OCW_SCHED_GONE = 3 };
typedef struct { uint64_t channel_id; uint64_t thread_root;
                 uint64_t send_at_ms; ocw_slice body; } ocw_schedule_message;
typedef struct { uint64_t id; } ocw_cancel_scheduled;
typedef struct { uint64_t id; uint64_t send_at_ms; ocw_slice body; } ocw_update_scheduled;
typedef struct { uint64_t id; uint64_t channel_id; uint64_t thread_root;
                 uint64_t send_at_ms; uint64_t created_ms; uint8_t state;
                 ocw_slice fail_reason; ocw_slice body; } ocw_scheduled;
typedef struct { uint16_t count; } ocw_scheduled_list;
typedef struct { uint16_t count; } ocw_drafts;
typedef struct { ocw_slice client_type; ocw_slice key; ocw_slice value; } ocw_set_client_setting;
typedef struct { ocw_slice client_type; } ocw_list_client_settings;
typedef struct { ocw_slice key; ocw_slice value; } ocw_client_setting_entry;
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
} ocw_storage_status;

/* Usage (REQ-043, the console's usage figures): how much the workspace is used, and where, over the last
 * `days` UTC days (1..OCW_USAGE_MAX_DAYS), today included. Sent only to an
 * owner/admin. A day is days since the epoch in UTC; a week is an ISO week,
 * written yyyyww (202645). Active members are those who signed in or used a
 * session that day (or week); messages are those people posted: the
 * workspace's own messages and call events are not counted. A private channel's name is sent only to someone who can read it. */
#define OCW_USAGE_MAX_DAYS      90
#define OCW_USAGE_MAX_WEEKS     15   /* 90 days span at most 14 ISO weeks; one spare */
#define OCW_USAGE_TOP_CHANNELS  10
typedef struct { uint16_t days; } ocw_usage_req;
typedef struct { uint32_t day; uint32_t active; uint32_t messages; } ocw_usage_day;
typedef struct { uint32_t week; uint32_t active; } ocw_usage_week;
typedef struct { uint64_t channel_id; uint32_t messages; uint8_t is_private; ocw_slice name; } ocw_usage_channel;
/* The heavy work's streams, in the order USAGE counts what waits: voice input,
 * read-aloud, exports, call recordings, summaries. */
#define OCW_HEAVY_STREAMS 5
typedef struct {
    uint16_t days;
    uint16_t n_days;      const ocw_usage_day     *day;      /* oldest first */
    uint16_t n_weeks;     const ocw_usage_week    *week;     /* oldest first */
    uint16_t n_channels;  const ocw_usage_channel *channel;  /* busiest first */
    /* The daemon's memory budget for heavy work, what it holds now (MiB), and
     * how many jobs wait for it, per stream. */
    uint32_t heavy_budget_mb, heavy_held_mb;
    uint16_t heavy_waiting[OCW_HEAVY_STREAMS];
} ocw_usage;

/* HEAVY_QUEUED: a job someone asked for waits for the daemon's memory. `kind`
 * 1 a read-aloud render (`id` the message), 2 an export (`id` the attachment). */
#define OCW_HEAVY_KIND_TTS    1u
#define OCW_HEAVY_KIND_EXPORT 2u
typedef struct { uint8_t kind; uint64_t id; } ocw_heavy_queued;
ocw_result ocw_encode_heavy_queued(ocw_wbuf *w, uint16_t version, const ocw_heavy_queued *m);
ocw_result ocw_decode_heavy_queued(ocw_rbuf *p, ocw_heavy_queued *m);

/* Audit log paging (REQ-251). `before_ms` pages backwards from a timestamp
 * rather than by offset, so a boundary stays stable as new entries arrive;
 * 0 asks for the newest page. */
#define OCW_AUDIT_PAGE_MAX 200u
/* family 0, actor_id 0 and an empty action match any: each set filter narrows the
 * page in the daemon, so a page holds only matching rows, paged by before_ms. */
typedef struct { uint64_t before_ms; uint16_t limit;
                 uint8_t family; uint64_t actor_id; ocw_slice action; } ocw_audit_query;

typedef struct {
    uint64_t at_ms;
    uint64_t actor_id;
    uint64_t target_id;
    ocw_slice actor_name;
    ocw_slice action;
    ocw_slice target;
    ocw_slice detail;      /* never the secret involved (ARCH-79) */
    uint8_t  family;      /* 1 admin, 2 account, 3 security, 4 moderation */
    uint8_t  outcome;     /* 1 ok, 0 denied/failed */
    uint64_t channel_id;  /* the channel it happened in, 0 for none (protocol 46) */
} ocw_audit_entry;

typedef struct {
    uint16_t count;
    const ocw_audit_entry *entries;
} ocw_audit_page;

typedef struct { ocw_slice client_type; uint16_t count;
                 const ocw_client_setting_entry *entries; } ocw_client_settings;
/* Audio call signaling (REQ-150, REQ-301-305, ARCH-73). A participant is a user
 * on one device: the slot the daemon gave it for the call's length (the low byte
 * of its SFrame KIDs) and the device's public key, which the others seal their
 * media keys to (ARCH-113, CALLS.md §5). */
typedef struct { uint64_t user_id; uint8_t slot; uint8_t device_key[OCW_CALL_DEVICE_KEY_LEN];
                 uint8_t codecs; uint8_t flags; } ocw_call_part;
/* ocw_call_part.flags: its connection went and its seat is held for a rejoin
 * (PROTOCOL.md §5.17) -- in the roster, receiving nothing, until it is back. */
#define OCW_CALL_PART_AWAY 0x01u
/* ...and its camera is on (CALL_CAMERA): the others show its picture, and the
 * relay forwards its camera stream (REQ-160). */
#define OCW_CALL_PART_CAMERA 0x02u
/* ...and it is the Recorder (CALLS.md §8): the daemon's, recording the call. It
 * sends no audio or video, is not counted toward the cap, and is shown as
 * "Recorder"; every device seals its key to it as to anyone in the call. */
#define OCW_CALL_PART_RECORDER 0x04u
/* The Recorder's user id on a roster and in a sealed key's info: no account's. */
#define OCW_CALL_RECORDER_ID UINT64_C(0xFFFFFFFFFFFFFF00)
/* The stream a call packet belongs to, in the clear in front of its ciphertext
 * and authenticated as the SFrame metadata (CALLS.md §5.4): the relay reads it
 * to decide who gets a camera's packets, and cannot change it unnoticed.
 * Audio carries the state and control packets too. */
#define OCW_MAX_CALL_SHARERS   4u   /* screens shared at once in a call (REQ-161) */
#define OCW_CALL_STREAM_AUDIO  0u
#define OCW_CALL_STREAM_SHARE  1u
#define OCW_CALL_STREAM_CAMERA 2u
#define OCW_CALL_STREAMS       3u
/* The video codecs a participant can decode, as bits (ARCH-87). VP9 is the one
 * every client has; a later codec is a new bit, chosen only when everyone has it. */
#define OCW_CALL_CODEC_VP9 0x01u
/* Start a call (CALLS.md §1): its subject, the people asked, and -- when it is
 * started from a conversation -- that conversation, which gets one message
 * about it and nothing else; 0 from Calls home. The starter joins it at once,
 * with its device key and the codecs it can decode, as CALL_JOIN would. */
typedef struct { uint64_t from_channel; ocw_slice subject; uint8_t device_key[OCW_CALL_DEVICE_KEY_LEN];
                 uint8_t codecs; uint16_t n_invite; const uint64_t *invite;
                 /* As of protocol 58: a thread's root in from_channel (0 for none),
                  * where the call's message goes, as a reply. On the wire it
                  * follows from_channel. */
                 uint64_t from_thread; } ocw_call_start;
/* Join a call this user is invited to, or rejoin it. */
typedef struct { uint64_t call_id; uint8_t device_key[OCW_CALL_DEVICE_KEY_LEN]; uint8_t codecs; } ocw_call_join;
typedef struct { uint64_t call_id; } ocw_call_leave;
typedef struct { uint64_t call_id; uint16_t udp_port; ocw_slice token;
                 uint8_t slot; uint32_t epoch; uint64_t starter; uint64_t started_at;
                 uint16_t count; const ocw_call_part *parts; } ocw_call_joined;
typedef struct { uint64_t call_id; uint32_t epoch;
                 uint16_t count; const ocw_call_part *parts; } ocw_call_roster;
typedef struct { uint64_t call_id; uint16_t count; const uint64_t *users; } ocw_call_invite;
typedef struct { uint64_t call_id; } ocw_call_decline;
typedef struct { uint64_t call_id; } ocw_call_end;
/* Rename the call: anyone in it may (CALLS.md §1). */
typedef struct { uint64_t call_id; ocw_slice subject; } ocw_call_subject;
/* A call as Calls home lists it, sent to its participants and invitees on
 * every change and at sign-in. `from_channel` is the conversation it was
 * started from, 0 for none; `chat_channel` is the call's own chat. `invited` is who is asked and has not yet joined
 * or declined. `ended` says the call is over: the last one about it. `sharer`
 * is who is sharing a screen, 0 for nobody (REQ-161). */
typedef struct { uint64_t call_id; ocw_slice subject; uint64_t starter; uint64_t started_at;
                 uint64_t from_channel; uint64_t chat_channel; uint8_t flags;
                 uint8_t ended; uint16_t n_parts; const uint64_t *parts;
                 uint16_t n_invited; const uint64_t *invited; uint64_t sharer;
                 uint64_t rec_by;     /* who started the recording going on, 0 none */
                 /* As of protocol 83: everyone sharing a screen, in the order they
                  * began, `sharer` the last of them (REQ-161). */
                 uint8_t n_sharers; uint64_t sharers[OCW_MAX_CALL_SHARERS]; } ocw_call_state;
/* ocw_call_state.flags: the call is being recorded (CALLS.md §8). */
#define OCW_CALL_STATE_RECORDING 0x01u
/* Start (on = 1) or stop recording the call; anyone in it may (CALLS.md §8). */
typedef struct { uint64_t call_id; uint8_t on; } ocw_call_record;
/* Start (on = 1) or stop sharing a screen. Up to OCW_MAX_CALL_SHARERS share at
 * once; another start is refused with SHARE_LIMIT (REQ-161). */
typedef struct { uint64_t call_id; uint8_t on; } ocw_call_share;
/* Whose shared screen the relay sends this participant: `sharer`, or every
 * one with 0, which is where a participant starts (REQ-161). */
typedef struct { uint64_t call_id; uint64_t sharer; } ocw_call_share_sub;
/* Turn this participant's camera on (1) or off (0); the roster carries it as
 * OCW_CALL_PART_CAMERA (REQ-160). */
typedef struct { uint64_t call_id; uint8_t on; } ocw_call_camera;
/* Whose cameras the relay sends this participant: every one (`all` = 1, and
 * `users` empty), or the `count` named. A join starts at every one. */
typedef struct { uint64_t call_id; uint8_t all; uint16_t count; const uint64_t *users; } ocw_call_video_sub;
/* A call's transcript (REQ-306, CALLS.md §8.5): `action` one of these. A start
 * consents for its sender; anyone in the call may stop it; allowing and
 * refusing are each participant's own. */
#define OCW_TRANSCRIBE_STOP   0u
#define OCW_TRANSCRIBE_START  1u
#define OCW_TRANSCRIBE_ALLOW  2u
#define OCW_TRANSCRIBE_REFUSE 3u
typedef struct { uint64_t call_id; uint8_t action; } ocw_call_transcribe;
/* Whether it runs, who started it (0 when it does not), and the participants
 * whose speech is transcribed. */
typedef struct { uint64_t call_id; uint8_t on; uint64_t by; uint16_t count; const uint64_t *consent; } ocw_call_transcription;
/* A line of the transcript, live (REQ-306): who said it, when it began in ms from
 * the call's start, and the words. */
typedef struct { uint64_t call_id; uint64_t speaker; uint32_t at_ms; ocw_slice text; } ocw_call_caption;
/* CALL_MEDIA (PROTOCOL.md §5.17): the relay's UDP datagram, carried over the
 * connection instead. Client to server it is {seq, stream, ct} -- no token: the
 * connection is authenticated and in one call -- and server to client
 * {sender, seq, stream, ct}, the fields the relay puts in front of a UDP one.
 * An empty `ct` is a keepalive, answered to its sender alone. */
typedef struct { uint64_t sender; uint16_t seq; ocw_slice ct; uint8_t stream; } ocw_call_media_pkt;
/* A media key sealed to each recipient (HPKE enc ‖ ciphertext, opaque to the
 * daemon). */
typedef struct { uint64_t recipient; ocw_slice sealed; } ocw_call_key_entry;
typedef struct { uint64_t call_id; uint32_t epoch;
                 uint16_t count; const ocw_call_key_entry *entries; } ocw_call_key;
typedef struct { uint64_t call_id; uint32_t epoch; uint64_t sender;
                 ocw_slice sealed; } ocw_call_key_for;
/* How a call ended (CALLS.md §1), on the wire: 0 while it runs. */
#define OCW_CALL_RUNNING        0u
#define OCW_CALL_ENDED_LEFT     1u   /* the last person left */
#define OCW_CALL_ENDED_ALL      2u   /* ended for everyone */
#define OCW_CALL_ENDED_STOPPED  3u   /* the daemon stopped with it open */
/* A call's timeline (SCHEMA.md call_events), on the wire. */
enum { OCW_CALL_EV_CAMERA_ON = 1, OCW_CALL_EV_CAMERA_OFF = 2, OCW_CALL_EV_SHARE_ON = 3,
       OCW_CALL_EV_SHARE_OFF = 4, OCW_CALL_EV_RECORD_ON = 5, OCW_CALL_EV_RECORD_OFF = 6,
       OCW_CALL_EV_SUBJECT = 7 };
/* A recording's state (SCHEMA.md call_recordings). */
#define OCW_CALL_REC_RECORDING  1u
#define OCW_CALL_REC_PROCESSING 2u
#define OCW_CALL_REC_READY      3u
#define OCW_CALL_REC_FAILED     4u
/* CALL_HISTORY: a page of the calls this user was asked to, newest first,
 * those started before `before_ms` (0: from the newest), at most `limit`
 * (1..OCW_CALL_HISTORY_PAGE). */
#define OCW_CALL_HISTORY_PAGE 50u
typedef struct { uint64_t before_ms; uint16_t limit; } ocw_call_history;
/* A call as the history lists it, as this user saw it: `flags` OCW_CALL_HIST_*. */
#define OCW_CALL_HIST_JOINED     0x01u   /* this user took part */
#define OCW_CALL_HIST_MISSED     0x02u   /* asked, never joined nor declined, and it is over */
#define OCW_CALL_HIST_DECLINED   0x04u
#define OCW_CALL_HIST_PENDING    0x08u   /* running, and this user is asked and has not answered */
#define OCW_CALL_HIST_RECORDING  0x10u   /* it has a recording ready */
#define OCW_CALL_HIST_TRANSCRIPT 0x20u   /* it has a transcript */
/* `faces`: up to OCW_CALL_HIST_FACES of who took part, in the order they first
 * joined, for a row's faces. */
#define OCW_CALL_HIST_FACES 3u
typedef struct { uint64_t call_id; ocw_slice subject; uint64_t starter; uint64_t started_at; uint64_t ended_at;
                 uint8_t end_reason; uint64_t from_channel; uint64_t chat_channel; uint16_t n_people;
                 uint8_t flags; uint8_t n_faces; uint64_t faces[OCW_CALL_HIST_FACES]; } ocw_call_hist_entry;
typedef struct { uint16_t count; const ocw_call_hist_entry *entries; uint8_t more; } ocw_call_history_page;
/* CALL_DETAIL: one call's page, its transcript's lines from `line_from`. */
typedef struct { uint64_t call_id; uint32_t line_from; } ocw_call_detail;
#define OCW_CALL_PAGE_STAYS      128u
#define OCW_CALL_PAGE_INVITEES   128u
#define OCW_CALL_PAGE_EVENTS     128u
#define OCW_CALL_PAGE_RECORDINGS 16u
#define OCW_CALL_PAGE_LINES      200u
#define OCW_CALL_PAGE_TEXT       24576u   /* bytes of transcript text in one page, at most */
typedef struct { uint64_t user_id; uint64_t joined_at; uint64_t left_at; } ocw_call_stay;
typedef struct { uint64_t user_id; uint64_t invited_by; uint64_t invited_at; uint64_t declined_at; } ocw_call_invitee;
typedef struct { uint64_t at; uint64_t user_id; uint8_t kind; ocw_slice detail; } ocw_call_event;
/* A recording: who started it and when, its state, and once ready its length,
 * its size and the attachment it is played from (0 before). */
typedef struct { uint64_t id; uint8_t state; uint64_t started_by; uint64_t started_at; uint64_t stopped_at;
                 uint32_t duration_ms; uint64_t bytes; uint64_t attachment_id; } ocw_call_recording;
/* A line of a transcript: who said it, from and to (ms from the call's start). */
typedef struct { uint64_t id; uint64_t speaker; uint32_t start_ms; uint32_t end_ms; ocw_slice text; } ocw_call_tline;
typedef struct {
    uint64_t call_id; ocw_slice subject; uint64_t starter; uint64_t started_at; uint64_t ended_at;
    uint8_t end_reason; uint64_t from_channel; uint64_t chat_channel;
    uint16_t n_stays; const ocw_call_stay *stays;
    uint16_t n_invitees; const ocw_call_invitee *invitees;
    uint16_t n_events; const ocw_call_event *events;
    uint16_t n_recordings; const ocw_call_recording *recordings;
    uint8_t has_transcript; ocw_slice transcript_lang; uint32_t n_lines_total; uint32_t line_from;
    uint16_t n_lines; const ocw_call_tline *lines;
} ocw_call_page;
/* CALL_DELETE / CALL_DELETED: `what` OCW_CALL_DEL_*; `id` the recording's. */
#define OCW_CALL_DEL_TRANSCRIPT 1u
#define OCW_CALL_DEL_RECORDING  2u
typedef struct { uint64_t call_id; uint8_t what; uint64_t id; } ocw_call_delete;
/* Private DMs (PRIVATE-DM.md). The handshake and the ciphertext are opaque to the
 * daemon; it only routes them between the two devices bound to a private DM. */
#define OCW_PDM_MAX_HS     256u     /* one Noise XX message with a short payload */
#define OCW_PDM_HEADER_LEN 40u      /* the ratchet's header (libs/occrypt/src/ocx/ratchet.h) */
#define OCW_PDM_MAX_CT     16400u   /* 16 KB of text and the AEAD tag */
/* Why a private DM ended. */
enum {
    OCW_PDM_END_CLOSED   = 1,   /* the other side closed it */
    OCW_PDM_END_TAKEN    = 2,   /* accepted on another of this person's devices */
    OCW_PDM_END_GONE     = 3,   /* the other device signed out, or stayed away 24 hours */
    OCW_PDM_END_LOST     = 4,   /* a device no longer holds the session (it restarted) */
    OCW_PDM_END_REFUSED  = 5,   /* the daemon would not open or carry it */
    OCW_PDM_END_DECLINED = 6,   /* the invited person declined */
};
typedef struct { uint64_t peer; ocw_slice hs; } ocw_pdm_open;
typedef struct { uint64_t pdm_id; uint64_t peer; } ocw_pdm_opened;
typedef struct { uint64_t pdm_id; uint64_t from; ocw_slice hs; } ocw_pdm_invite;
typedef struct { uint64_t pdm_id; ocw_slice hs; } ocw_pdm_hs;               /* PDM_HS and PDM_HS_FOR */
typedef struct { uint64_t pdm_id; ocw_slice header; ocw_slice ct; } ocw_pdm_msg; /* PDM_SEND and PDM_MSG */
typedef struct { uint64_t pdm_id; uint8_t reason; } ocw_pdm_end;

/* Attachment transfer (REQ-140/141, ARCH-69). `data` chunks are zero-copy views.
 * sha256 is a 32-byte digest carried as `bytes`. */
/* `media_kind` (as of 44): OCW_MEDIA_SNIPPET declares a snippet's text, which the
 * daemon refuses here past OCW_SNIPPET_MAX_SIZE; 0 for any other upload. */
typedef struct { uint64_t channel_id; uint8_t idem[OCW_IDEM_SIZE]; ocw_slice filename; ocw_slice mime; uint64_t total_size;
                 uint8_t media_kind;
                 /* As of protocol 60: an image's description, at most OCW_ALT_TEXT_MAX. */
                 ocw_slice alt; } ocw_upload_begin;
typedef struct { uint64_t attachment_id; ocw_slice alt; } ocw_set_alt_text;
typedef struct { uint64_t channel_id, message_id, attachment_id; ocw_slice alt; } ocw_alt_text;
ocw_result ocw_encode_set_alt_text(ocw_wbuf *w, uint16_t version, const ocw_set_alt_text *m);
ocw_result ocw_decode_set_alt_text(ocw_rbuf *r, ocw_set_alt_text *m);
ocw_result ocw_encode_alt_text(ocw_wbuf *w, uint16_t version, const ocw_alt_text *m);
ocw_result ocw_decode_alt_text(ocw_rbuf *r, ocw_alt_text *m);
/* Whether a mime type is an image's, the attachments that carry a description. */
int ocw_mime_is_image(ocw_slice mime);
typedef struct { uint64_t attachment_id; uint32_t chunk_size; uint32_t window_bytes; } ocw_upload_ready;
typedef struct { uint64_t attachment_id; uint32_t seq; ocw_slice data; } ocw_upload_chunk;
typedef struct { uint64_t attachment_id; uint32_t acked_through; } ocw_upload_ack;
typedef struct { uint64_t attachment_id; } ocw_upload_end;
typedef struct { uint64_t attachment_id; uint64_t size; ocw_slice sha256; } ocw_upload_ok;
typedef struct { uint64_t attachment_id; } ocw_download_begin;
typedef struct { uint64_t attachment_id; ocw_slice filename; ocw_slice mime; uint64_t total_size; ocw_slice sha256; } ocw_download_info;
typedef struct { uint64_t attachment_id; uint32_t seq; ocw_slice data; } ocw_download_chunk;
typedef struct { uint64_t attachment_id; } ocw_download_end;
typedef struct { uint64_t attachment_id; } ocw_transfer_cancel;

/* Read-aloud (REQ-291-295, ARCH-111). A voice is named by a stable id and shown
 * by its label; `preview` is the sentence a client plays to audition it. */
#define OCW_TTS_VOICE_MAX 16
/* `lang` is the BCP 47 tag the voice speaks ("en-US"). It rides on the voice
 * rather than on the frame because a voice belongs to a language -- an English
 * model cannot read German -- so a client can offer the right ones without a
 * second lookup, and a daemon that grows a second language needs no new frame. */
typedef struct { ocw_slice id; ocw_slice label; ocw_slice lang; } ocw_tts_voice;
typedef struct { ocw_slice model_version; uint8_t count;
                 ocw_tts_voice voices[OCW_TTS_VOICE_MAX]; ocw_slice preview; } ocw_tts_info;
/* The features this daemon offers, by name (REQ-295): a name present means the
 * feature is available on this connection, absent means a client shows nothing
 * of it. Names rather than bit positions, so there is no ceiling to run into and
 * nothing to misnumber; a client ignores a name it does not know. */
#define OCW_CAP_MAX 16
#define OCW_CAP_TTS "tts"   /* read a conversation aloud (REQ-291) */
#define OCW_CAP_STT "stt"   /* speak a message and have it land as text */
#define OCW_CAP_CALLS "calls" /* talk in a call (REQ-150, REQ-301) */
#define OCW_CAP_CALLS_TCP "calls-tcp" /* call media over the connection (CALL_MEDIA) */
#define OCW_CAP_SUMMARIZE "summarize" /* summaries of a channel or DM (REQ-310) */
#define OCW_CAP_PDM "pdm" /* private DMs, end to end between two devices (PRIVATE-DM.md) */
#define OCW_CAP_POLLS "polls" /* post a poll and vote in one (REQ-225) */
#define OCW_CAP_H264_EXPORT "h264-export" /* an H.264 + MP3 copy of a video message (ARCH-135) */
#define OCW_CAP_CALL_RECORDING "call-recording" /* record a call (CALLS.md §8) */
typedef struct { uint8_t count; ocw_slice names[OCW_CAP_MAX]; } ocw_capabilities;
/* The workspace's settings as clients are told them, read-only: each a key and
 * its effective value. They are the daemon's configuration (CONFIG.md, the
 * client-visible rows), set by the control plane or the operator; no frame
 * changes one. Sent at sign-in after WORKSPACE_INFO. */
#define OCW_WS_SETTINGS_MAX 64
typedef struct { uint8_t count; ocw_slice keys[OCW_WS_SETTINGS_MAX]; ocw_slice values[OCW_WS_SETTINGS_MAX]; } ocw_workspace_settings;
/* READ_RECEIPTS: whether this person shares their read position with the
 * other members (seen-by, REQ-090). C->S `share` 0 or 1 sets it, OCW_RECEIPTS_ASK
 * asks; S->C tells it, to every device of theirs when it changes. Theirs
 * alone: not sharing still shows them everyone else's. */
#define OCW_RECEIPTS_ASK 2u
typedef struct { uint8_t share; } ocw_read_receipts;
typedef struct { uint64_t message_id; } ocw_audio_get;
/* Hear voice `voice_id` (an id TTS_INFO listed) say TTS_INFO's preview sentence,
 * or, with `user_id` (as of protocol 86), that person's name as they say it is
 * pronounced. Answered by AUDIO_INFO/AUDIO_CHUNK/AUDIO_END for message_id 0. */
typedef struct { ocw_slice voice_id; uint64_t user_id; } ocw_voice_preview_get;
typedef struct { uint64_t message_id; uint32_t duration_ms; uint64_t total_size; } ocw_audio_info;
typedef struct { uint64_t message_id; uint32_t seq; ocw_slice data; } ocw_audio_chunk;
typedef struct { uint64_t message_id; } ocw_audio_end;

/* The export of a video message (ARCH-135). EXPORT_GET asks for the H.264 + MP3
 * copy of attachment `attachment_id`, which must be a video message the caller
 * may read; it is answered as a download is, by EXPORT_INFO, EXPORT_CHUNKs and
 * EXPORT_END, or by an ERROR naming the attachment. */
typedef struct { uint64_t attachment_id; } ocw_export_get;
typedef struct { uint64_t attachment_id; uint32_t duration_ms; uint64_t total_size; } ocw_export_info;
typedef struct { uint64_t attachment_id; uint32_t seq; ocw_slice data; } ocw_export_chunk;
typedef struct { uint64_t attachment_id; } ocw_export_end;

/* Image previews (ARCH-137). PREVIEW_BEGIN asks for rung `rung` of attachment
 * `attachment_id` (OC_PREVIEW_RUNG_*), under the download's own gate; it is
 * answered by PREVIEW_INFO, PREVIEW_CHUNKs and PREVIEW_END, or by an ERROR
 * naming the attachment -- PREVIEW_MISSING when there is no such preview, and
 * the client then downloads the original. `mime` is the preview's, always its
 * original's format. */
#define OCW_PREVIEW_RUNG_INLINE_WIRE   1u
#define OCW_PREVIEW_RUNG_EXPANDED_WIRE 2u
/* One page of a PDF (REQ-416): PREVIEW_PAGE asks for page `page` (0 the first),
 * under the same gate; it is answered by PREVIEW_PAGE_INFO, then PREVIEW_CHUNKs
 * and PREVIEW_END at this rung, or by an ERROR -- PREVIEW_MISSING when there is
 * no such page, or it is not a PDF that can be drawn. Never asked for by
 * PREVIEW_BEGIN. */
#define OCW_PREVIEW_RUNG_PAGE_WIRE     3u
typedef struct { uint64_t attachment_id; uint32_t page; } ocw_preview_page;
typedef struct { uint64_t attachment_id; uint32_t page, pages, width, height; ocw_slice mime; uint64_t total_size; } ocw_preview_page_info;
typedef struct { uint64_t attachment_id; uint8_t rung; } ocw_preview_begin;
typedef struct { uint64_t attachment_id; uint8_t rung; uint32_t width; uint32_t height; ocw_slice mime;
                 uint64_t total_size; } ocw_preview_info;
typedef struct { uint64_t attachment_id; uint8_t rung; uint32_t seq; ocw_slice data; } ocw_preview_chunk;
typedef struct { uint64_t attachment_id; uint8_t rung; } ocw_preview_end;

/* Agents and their tokens. `scopes` is scope names from the catalog
 * (libs/ocwire/src/ocw/scopes.h) separated by single spaces; `token` is
 * OCW_PRINCIPAL_TOKEN_PREFIX and 32 bytes in base64url. */
#define OCW_AGENT_TOKEN_LIST_MAX 16

/* Outgoing webhooks. `events` is event names separated by single spaces;
 * `channels` the conversations whose events it receives (none: only
 * `user_change`). */
#define OCW_OUTWH_MAX_CHANNELS 32
#define OCW_OUTWH_LIST_MAX     32
typedef struct { ocw_slice url; ocw_slice events; uint16_t n_channels; uint64_t channels[OCW_OUTWH_MAX_CHANNELS]; }
    ocw_create_outgoing_webhook;
typedef struct { uint64_t webhook_id; ocw_slice secret; } ocw_outgoing_webhook_secret;
/* RELEASE_NOTES_GET: a build id (CLIENT.md). RELEASE_NOTES: that build id,
 * central's HTTP status (200 notes, 404 not a release) and its body, at most
 * OCW_RELEASE_NOTES_MAX bytes. */
#define OCW_RELEASE_NOTES_MAX   60000u
#define OCW_BUILD_ID_MAX        64u
/* An image anyone may upload is decoded under these bounds, by the daemon for
 * its previews and by a client for what it shows (ARCH-137): at most this
 * many bytes of input, and a header claiming more pixels is refused before
 * any pixel buffer is allocated. */
#define OCW_PREVIEW_MAX_BYTES   (32u << 20)   /* 32 MiB of input */
#define OCW_PREVIEW_MAX_PIXELS  50000000u     /* 50 megapixels   */
typedef struct { ocw_slice build_id; } ocw_release_notes_get;
/* SYNC and SYNC_DONE: the token the barrier is named by, echoed back. */
typedef struct { uint64_t token; } ocw_sync;
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* CLOCK_ADVANCE: the token, echoed on CLOCK_ADVANCE_DONE, and how far to move
 * the daemon's clocks. The harness and test builds only. */
typedef struct { uint64_t token; uint64_t ms; } ocw_clock_advance_harness;
#endif
typedef struct { ocw_slice build_id; uint16_t status; ocw_slice body; } ocw_release_notes;
typedef struct { uint64_t webhook_id; ocw_slice url; ocw_slice events; uint8_t enabled; ocw_slice disabled_reason;
                 uint64_t created_by; uint64_t created_at_ms; uint16_t n_channels;
                 uint64_t channels[OCW_OUTWH_MAX_CHANNELS]; } ocw_outgoing_webhook_entry;
typedef struct { uint16_t count; const ocw_outgoing_webhook_entry *entries; } ocw_outgoing_webhook_list;
typedef struct { uint64_t webhook_id; uint8_t enabled; } ocw_set_outgoing_webhook;
typedef struct { uint64_t webhook_id; } ocw_delete_outgoing_webhook;
typedef struct { ocw_slice name; ocw_slice token_name; ocw_slice scopes; } ocw_create_agent;
typedef struct { uint64_t agent_id; uint64_t token_id; ocw_slice token; ocw_slice scopes; } ocw_agent_token;
typedef struct { uint64_t agent_id; } ocw_remove_agent;
typedef struct { uint64_t agent_id; ocw_slice name; ocw_slice scopes; } ocw_mint_agent_token;
typedef struct { uint64_t agent_id; } ocw_list_agent_tokens;
typedef struct { uint64_t token_id; ocw_slice name; ocw_slice scopes; uint64_t created_by; uint64_t created_at_ms;
                 uint64_t last_used_at_ms; ocw_slice last_used_from; } ocw_agent_token_entry;
typedef struct { uint64_t agent_id; uint16_t count; const ocw_agent_token_entry *entries; } ocw_agent_token_list;
typedef struct { uint64_t agent_id; uint64_t token_id; } ocw_revoke_agent_token;

/* Apps (docs/details/APPS.md §9). A package crosses in pieces of at most
 * OCW_APP_PIECE bytes, `offset` from 0 to `total`; a manifest travels as its
 * JSON, at most OCW_MANIFEST_MAX_BYTES (ocw/manifest.h), for the client to
 * tell in words. */
#define OCW_APP_PACKAGE_MAX   (16u << 20)   /* a package as uploaded, compressed */
#define OCW_APP_PIECE         60000u
#define OCW_APP_DELEGATES_MAX 64
typedef struct { uint32_t total; uint32_t offset; ocw_slice data; } ocw_app_upload;
/* `secrets_set`: the secrets an in-workspace app declares that have a value,
 * space-separated, never the values; `hook_set`: it has an inbound webhook address. */
typedef struct { uint64_t id; uint8_t pending, update, runtime_on; ocw_slice app_key, name, version, installed_version,
                 manifest, signer; uint64_t bot_user_id, by, at_ms, quarantined_at_ms; ocw_slice secrets_set;
                 uint8_t hook_set; } ocw_app_info;
typedef struct { uint16_t count; } ocw_apps_end;
typedef struct { uint64_t pending_id; uint8_t approve; } ocw_decide_app;
typedef struct { uint64_t install_id; } ocw_uninstall_app;
/* `client_secret`: an external app's OAuth client secret (APPS.md §9.2), sent
 * at its first upload (`install_id` then the upload's id) and when it is made
 * anew; "" otherwise. */
typedef struct { uint64_t install_id; ocw_slice bot_token, app_level_token, signing_secret, client_secret; } ocw_app_secrets;
typedef struct { uint64_t install_id; } ocw_rotate_app_client_secret;
/* An external select's options (docs/details/APPS.md §7.4): the element, as
 * an action names it, and what was typed (`query`); `request` the client's
 * own number, given back with the answer. The answer: the app's options as
 * it gave them, JSON (`{"options":[...]}` or `{"option_groups":[...]}`, at
 * most OCT_BK_OPTIONS_MAX), or "" with why in `error`. */
typedef struct { uint32_t request; uint8_t surface; uint64_t channel_id, message_id, view_id; uint16_t block; int16_t el; ocw_slice query; } ocw_app_options_get;
typedef struct { uint32_t request; ocw_slice options, error; } ocw_app_options;
typedef struct { uint64_t install_id; uint8_t on; } ocw_set_app_runtime;
enum { OCW_APP_DELEGATE_LIST = 0, OCW_APP_DELEGATE_ADD = 1, OCW_APP_DELEGATE_REMOVE = 2 };
typedef struct { uint8_t op; ocw_slice text; } ocw_app_delegate;
typedef struct { ocw_slice fingerprint; uint64_t added_ms; uint8_t trusted; } ocw_app_delegate_entry;
typedef struct { uint16_t count; const ocw_app_delegate_entry *entries; } ocw_app_delegates;
typedef struct { ocw_slice reason; } ocw_app_refused;
enum { OCW_APP_CODE_FIND = 0, OCW_APP_CODE_APPROVE = 1, OCW_APP_CODE_DECLINE = 2 };
typedef struct { uint8_t op; ocw_slice code; } ocw_app_code;
/* A message only its recipient sees (chat.postEphemeral, an app's reply to a
 * command): in `channel_id`, by `author_id`, at `server_time`; `ephemeral_id`
 * names it on this connection alone; `thread_root` 0 or the thread it is in;
 * `blocks` its Block Kit JSON, "" for none; the two together at most
 * OCW_MAX_BODY_SIZE. Never stored, gone on reload. `author_name` and
 * `author_icon` the name and icon an app posted it under, empty for its own
 * (version 104), after `thread_root`. */
typedef struct { uint64_t ephemeral_id, channel_id, author_id, server_time, thread_root; ocw_slice body, blocks;
                 ocw_slice author_name, author_icon; } ocw_ephemeral;
/* A message's blocks (docs/details/APPS.md §7): its Block Kit JSON, sent right
 * behind the message (BROADCAST, THREAD_REPLY, a replay or an edit) to whoever
 * got it; "" when an edit took them away. At most OCT_BK_JSON_MAX bytes. */
#define OCW_BLOCKS_MAX 65536u
typedef struct { uint64_t channel_id, message_id; ocw_slice blocks; } ocw_message_blocks;
/* An interaction with an app's blocks (docs/details/APPS.md §7.2): on a
 * message (`surface` OCW_APP_SURFACE_MESSAGE, `channel_id` and `message_id`)
 * or a view (`view_id`, a modal's or the Home tab's), block `block`'s element
 * `el` (-1 its accessory); `value` what was chosen or set -- an option's
 * value, several one a line, a date, a time, Unix seconds, text; "" for a
 * button. */
enum { OCW_APP_SURFACE_MESSAGE = 0, OCW_APP_SURFACE_VIEW = 1 };
typedef struct { uint8_t surface; uint64_t channel_id, message_id, view_id; uint16_t block; int16_t el; ocw_slice value; } ocw_app_action;
/* A view to show or change (`op` OCW_APP_VIEW_*): `view_id`, of app
 * `install_id` (its bot `bot_user_id`, its name `app_name`); `view` the view's
 * JSON (OPEN, PUSH, UPDATE, HOME: "" for a Home tab never published);
 * `errors` (ERRORS) a JSON object of block_id to what is wrong, "" the key for
 * the view as a whole. CLOSE takes `view_id` away, CLEAR every modal. */
enum { OCW_APP_VIEW_OPEN = 1, OCW_APP_VIEW_PUSH, OCW_APP_VIEW_UPDATE, OCW_APP_VIEW_CLOSE, OCW_APP_VIEW_CLEAR,
       OCW_APP_VIEW_ERRORS, OCW_APP_VIEW_HOME };
typedef struct { uint8_t op; uint64_t view_id, install_id, bot_user_id; ocw_slice app_name, view, errors; } ocw_app_view;
/* A modal submitted (`closed` 0) with its inputs' `values`, each
 * "<block>\x1f<el>\x1f<value>" and the items joined by "\x1e"; or closed
 * (`closed` 1) without submitting. */
typedef struct { uint64_t view_id; uint8_t closed; ocw_slice values; } ocw_app_view_submit;
/* The Home tab of app `bot_user_id`'s, opened. */
typedef struct { uint64_t bot_user_id; } ocw_app_home_get;
#define OCW_APP_SECRET_NAME_MAX  64u
#define OCW_APP_SECRET_VALUE_MAX 4096u
#define OCW_APP_LINKS_MAX        200
typedef struct { uint64_t install_id; ocw_slice name, value; } ocw_set_app_secret;
typedef struct { uint64_t install_id; } ocw_rotate_app_hook;
typedef struct { uint64_t install_id; ocw_slice url; } ocw_app_hook;
typedef struct { uint8_t all; } ocw_app_links_get;
typedef struct { uint64_t install_id, user_id, at_ms; ocw_slice provider, app_name, user_name; } ocw_app_link_entry;
typedef struct { uint8_t all; uint16_t count; const ocw_app_link_entry *entries; } ocw_app_links;
typedef struct { uint64_t install_id, user_id; ocw_slice provider; } ocw_app_link_revoke;
/* An app acting as the person who asked (a user token, APPS.md §4): its
 * install, its name, the scopes the person approved (space-separated), when
 * they approved them and when it last used them (0: never). APP_GRANTS_GET is
 * empty; APP_GRANT_REVOKE names the install. */
#define OCW_APP_GRANTS_MAX 100
typedef struct { uint64_t install_id, granted_ms, used_ms; ocw_slice app_name, scopes; } ocw_app_grant_entry;
typedef struct { uint16_t count; const ocw_app_grant_entry *entries; } ocw_app_grants;
typedef struct { uint64_t install_id; } ocw_app_grant_revoke;
/* Apps' slash commands and shortcuts (docs/details/APPS.md §6): what a person
 * may use in conversation `channel_id`. `kind` OCW_APP_RUN_*; `alias` 1 when
 * a command's unqualified form, "/name", is this one there; `name` the
 * command without its slash, or the shortcut's label; `callback_id` the
 * shortcut's. */
#define OCW_APP_COMMANDS_MAX 64
enum { OCW_APP_RUN_COMMAND = 0, OCW_APP_RUN_GLOBAL = 1, OCW_APP_RUN_MESSAGE = 2 };
typedef struct { uint64_t channel_id; } ocw_app_commands_get;
typedef struct { uint64_t install_id, bot_user_id; uint8_t kind, alias, channel_scoped;
                 ocw_slice app_key, app_name, name, callback_id, description, usage_hint; } ocw_app_command_entry;
typedef struct { uint64_t channel_id; uint16_t count; const ocw_app_command_entry *entries; } ocw_app_commands;
/* A run: a command's whole line, "/standup/today notes" or "/today notes",
 * in `text`; or a shortcut, by its app (`install_id`) and `callback_id` in
 * `text`, with the message it was run on for a message's. */
typedef struct { uint64_t channel_id, thread_root, message_id, install_id; uint8_t kind; ocw_slice text; } ocw_app_run;
/* `user_scope`: what an installed app asks of the person approving, when it
 * asks only that (APPS.md §4); "" for an install. */
typedef struct { ocw_slice code, redirect; ocw_app_info app; ocw_slice user_scope; } ocw_app_code_info;

/* A person's AI clients (AUTH.md §8.13). `code` is the eight letters as typed
 * (either case, a dash anywhere); `lifetime_days` 0 (never), 30, 90 or 365;
 * `all` 1 asks for, or revokes from, everyone's (an owner or admin). */
#define OCW_CONNECTION_LIST_MAX 500
typedef struct { ocw_slice code; } ocw_connection_code;
typedef struct { ocw_slice code; ocw_slice client_name; ocw_slice redirect_uri; } ocw_connection_request;
typedef struct { ocw_slice code; uint8_t approve; uint32_t lifetime_days; } ocw_connection_decide;
typedef struct { uint8_t approved; ocw_slice client_name; } ocw_connection_decided;
typedef struct { uint8_t all; } ocw_list_connections;
typedef struct { uint64_t connection_id; uint64_t user_id; ocw_slice user_name; ocw_slice client_name;
                 uint64_t created_at_ms; uint64_t last_used_at_ms; uint64_t expires_at_ms; uint32_t lifetime_days; } ocw_connection_entry;
typedef struct { uint8_t all; uint16_t count; const ocw_connection_entry *entries; } ocw_connection_list;
typedef struct { uint64_t connection_id; uint8_t all; } ocw_revoke_connection;

/* Voice input (REQ-296-300, ARCH-112). A segment is 16 kHz mono signed 16-bit
 * little-endian PCM, at most max_segment_ms long. */
#define OCW_STT_RATE        16000u
#define OCW_STT_MODE_PTT    0u   /* push to talk: the words come back */
#define OCW_STT_MODE_FREE   1u   /* free talk: the daemon posts them */
#define OCW_STT_MODE_TRANSCRIPT 2u /* a video message's transcript: the words come back, nothing is posted */
/* A video message's transcript: lines of "<start ms>\t<text>", at most this. */
#define OCW_TRANSCRIPT_MAX  65535u
#define OCW_STT_MODE_CALL   3u   /* a call's transcript: `channel_id` names the call (protocol 84) */
typedef struct { ocw_slice model_version; ocw_slice lang; uint32_t max_segment_ms; } ocw_stt_info;
typedef struct { uint32_t segment_id; uint8_t mode; uint64_t channel_id; uint64_t thread_root;
                 uint8_t idem[OCW_IDEM_SIZE]; uint32_t sample_count; } ocw_stt_begin;
typedef struct { uint32_t segment_id; uint32_t seq; ocw_slice data; } ocw_stt_chunk;
typedef struct { uint32_t segment_id; } ocw_stt_end;
/* message_id is the message free talk posted; 0 in push to talk or when nothing
 * was said. */
typedef struct { uint32_t segment_id; uint64_t message_id; ocw_slice text; } ocw_stt_text;
typedef struct { uint16_t count; const ocw_channel_list_entry *entries; } ocw_channel_list;
/* `title`, `timezone` and the custom status ride here as of protocol 7 (REQ-289).
 * They were on PROFILE_INFO alone, which the daemon sends ONLY to the user who
 * edited them — so no client ever learned anyone else's, and the profile card had
 * to say the fields were not built although REQ-240 shipped them. A directory
 * cannot exist without them, and neither could the card. */
typedef struct { uint64_t user_id; uint8_t role; uint8_t disabled; ocw_slice email;
                 ocw_slice display_name; uint64_t avatar_id;
                 ocw_slice title; ocw_slice timezone;
                 ocw_slice status_emoji; ocw_slice status_text;
                 /* Both are drawn BESIDE a name, so the directory (REQ-289) and
                  * every roster need them from here — PROFILE_INFO reaches only
                  * the person who edited it. `phone` is deliberately absent. */
                 ocw_slice full_name; ocw_slice pronouns;
                 /* Everyone hears the same voice for the same author (REQ-292),
                  * so it travels with the roster, not only with the card. */
                 ocw_slice voice_id;
                 /* OCW_USER_SYSTEM: the workspace's own sender, which posts
                  * what the workspace says (its welcome); not a person. */
                 uint8_t flags;
                 /* As of protocol 41: out of office, as stored. In force while
                  * start <= now < end; the reader decides. */
                 uint64_t ooo_start, ooo_end; ocw_slice ooo_message;
                 /* As of protocol 69: the newest of their sessions' last use,
                  * to an owner or an admin; 0 to anyone else. */
                 uint64_t last_seen;
                 /* As of protocol 86: how their name is said, read beside it. */
                 ocw_slice pronunciation; } ocw_user_list_entry;
#define OCW_USER_SYSTEM 0x01u
/* An agent (docs/details/MCP.md §3.1, §7): not a person, but an account a
 * token acts as; every surface that names it says so. A bit beside
 * OCW_USER_SYSTEM in the same byte, so the entry's layout is unchanged. */
#define OCW_USER_AGENT  0x02u
/* An app's bot (docs/details/APPS.md §4): posts as the app, marked as one, and
 * takes no seat; as of protocol 102. */
#define OCW_USER_BOT    0x04u
/* An agent's token as it is shown once and presented: this prefix, then its
 * 32 random bytes in base64url, so a secret scanner can recognise a leaked
 * one (docs/details/MCP.md §10.1). */
#define OCW_PRINCIPAL_TOKEN_PREFIX "ocpt_"
typedef struct { uint16_t count; const ocw_user_list_entry *entries; } ocw_user_list;
typedef struct { uint64_t user_id; uint8_t role; } ocw_set_role;
/* `email` binds the invite to an address, consumed at that address's first
 * verified sign-in (AUTH.md §8.4); empty mints a bearer token for a local account. */
/* `uses`: how many may redeem it (REQ-026): 1 for one person, N, or 0 for no
 * limit until it expires. More than one makes a member-role link to share. */
typedef struct { uint8_t role; ocw_slice email; uint16_t uses; } ocw_invite_user;
/* Whether `s` has the shape of an address an invite can be bound to: one "@",
 * a local part of 1-64 bytes with no spaces, controls or list separators, and a
 * domain of dot-separated labels (at least two, none empty). 254 bytes at most.
 * The daemon refuses INVITE_USER with any other email; a client asks first, so
 * the person hears it before anything is sent. */
int ocw_email_plausible(const char *s);
/* Several addresses typed or pasted at once (Invite people): split on commas,
 * semicolons, white space and new lines, `Name <addr>` read as `addr`, empty
 * pieces and repeats (case-insensitively) dropped, into `out`. Returns how many,
 * at most `max`; `max + 1` when there are more; or -1 with the first piece that
 * is no plausible address copied into `bad` (`bad_cap` bytes). */
int ocw_invite_addresses(const char *text, char (*out)[256], int max, char *bad, size_t bad_cap);
typedef struct { uint64_t user_id; } ocw_remove_user;
/* An administrator's reset of a local account (AUTH.md §2): `clear_factors` 1
 * also turns its second step off when the link is used. The answer carries the
 * link's token, hex, which the page `/account/reset?t=` takes. */
typedef struct { uint64_t user_id; uint8_t clear_factors; } ocw_reset_credential;
typedef struct { uint64_t user_id; ocw_slice token; } ocw_credential_reset;
/* A removed member brought back (REQ-033): answered with USER_UPDATED
 * (disabled 0), and for a local account a CREDENTIAL_RESET too -- removal took
 * its password, so the link is how it gets one. */
typedef struct { uint64_t user_id; } ocw_enable_user;
/* Ask for a member's whole profile, `user_id` 0 meaning mine; answered with
 * PROFILE_INFO, the phone number, which no roster carries, among it. A client
 * that changes one field fetches first, since SET_PROFILE replaces them all. */
typedef struct { uint64_t user_id; } ocw_get_profile;
/* Sign one of your own sessions out (REQ-182): its row goes and its connection
 * closes. Answered with a fresh SESSION_LIST. */
typedef struct { uint64_t session_id; } ocw_revoke_session;
/* A local account's own address: recorded unverified, so it admits nobody
 * anywhere; answered with PROFILE_INFO. */
typedef struct { ocw_slice email; } ocw_set_email;
#define OCW_MAX_EMAIL 254u
typedef struct { uint64_t user_id; uint8_t role; uint8_t disabled; } ocw_user_updated;
typedef struct { ocw_slice token; uint8_t role; uint64_t expires_at; uint16_t uses; } ocw_invite_created;
/* An outstanding invite, identified by a server-side id rather than its
 * token: the token is not recoverable (only its hash is stored) and putting one on
 * the wire again would hand it to anyone who could read a list. */
typedef struct { uint64_t invite_id; uint8_t role; uint64_t created_at; uint64_t expires_at;
                 uint64_t created_by; uint16_t uses, used; } ocw_invite_entry;
typedef struct { uint16_t count; const ocw_invite_entry *entries; } ocw_invite_list;
typedef struct { uint64_t invite_id; } ocw_revoke_invite;
/* Self-service profile (REQ-020). */
typedef struct { ocw_slice name; } ocw_set_display_name;
typedef struct { uint64_t user_id; ocw_slice display_name; } ocw_profile_updated;
/* SEARCH carries the parsed FILTERS as fields and the leftover text as the FTS
 * query (REQ-081): `from:`/`in:`/`has:`/dates are predicates on columns, and
 * MATCHing them as literal text would find messages that merely mention them.
 * Parsing lives in libs/octext/src/oct/searchq.c so both frontends mean the same thing.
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
enum { OCW_SEARCH_NEWEST = 0, OCW_SEARCH_OLDEST = 1, OCW_SEARCH_RELEVANCE = 2 };
typedef struct {
    ocw_slice query;          /* free text for FTS; may be empty when filters carry it */
    uint16_t limit;
    uint64_t before_id;      /* */
    ocw_slice from_name;      /* author, as typed; "" = any */
    ocw_slice in_channel;     /* channel name, as typed; "" = any */
    uint8_t  has_mask;       /* OCT_SQ_HAS_* */
    uint64_t after_ms, before_ms;   /* 0 = unbounded; resolved by the CLIENT, which
                                     * knows the user's timezone */
    uint8_t  sort;           /* OCW_SEARCH_*; 0 = newest first */
    int64_t  cursor_rank;    /* relevance paging: the last row's rank */
    uint64_t channel_id;     /* one conversation, by id; 0 = no conversation scope.
                              * Since protocol 53 (REQ-080) */
} ocw_search;
/* `action` 1: the message is an action and the snippet is cut from its action
 * text (REQ-058). */
/* `rank` the row's relevance (bm25 × 1,000,000; 0 unless sorted by relevance),
 * which the next page's cursor carries. */
/* A hit in a call's transcript (CALLS.md §1) has `call_id` and `line_id` set,
 * `message_id` 0, `channel_id` the call's chat, `author_id` the speaker and
 * `server_time` the moment it was said; a message's has both 0. */
typedef struct { uint64_t message_id; uint64_t channel_id; uint64_t author_id; uint64_t server_time; ocw_slice snippet;
                 uint8_t action; int64_t rank; uint64_t call_id; uint64_t line_id; } ocw_search_result_entry;
typedef struct { uint16_t count; const ocw_search_result_entry *entries; uint8_t truncated; } ocw_search_results;
typedef struct { uint64_t channel_id; uint64_t after_message_id; } ocw_cursor;
typedef struct { uint16_t count; const ocw_cursor *cursors; } ocw_backfill_request;
/* The most cursors one BACKFILL_REQUEST carries: the daemon reads no more, so
 * a client with more channels sends several. */
#define OCW_BACKFILL_CURSORS_MAX 256
/* Page backwards: the newest `limit` messages STRICTLY OLDER than
 * `before_message_id`. BACKFILL_REQUEST's cursor only points forward, so
 * scrolling into older history needed its own request rather than a new field
 * on an existing frame. `before_message_id` of 0 means "from the newest". */
typedef struct { uint64_t channel_id; uint64_t before_message_id; uint16_t limit; } ocw_history_request;
/* Fetch-around (REQ-232, ARCH-96): `limit` total, split either side of the id.
 * Replies as a BACKFILL replay — same rows, same encoding, only the WHERE
 * differs, so nothing downstream needs a second code path. */
typedef struct { uint64_t channel_id; uint64_t message_id; uint16_t limit; } ocw_history_around;
/* Jump to a date: FIND_AT_TIME asks for the message at `at_ms` in a conversation
 * (`parent_id` 0) or a thread. FOUND_AT_TIME answers with the first message at
 * or after it, `exact` 1; with the last before it, `exact` 0, when none is
 * later; `message_id` 0 when the conversation has none. The client then opens
 * it as a permalink does (HISTORY_AROUND). */
typedef struct { uint64_t channel_id, parent_id, at_ms; } ocw_find_at_time;
typedef struct { uint64_t channel_id, parent_id, message_id, server_time; uint8_t exact; } ocw_found_at_time;
typedef struct { uint64_t high_water; uint8_t more; } ocw_backfill_done;
typedef struct { uint16_t code; uint8_t fatal; ocw_slice context; ocw_slice message; } ocw_error;

/* --- Frame encoders ----------------------------------------------------- */
/*
 * Each writes a complete frame (header + payload) into `w`. Frozen handshake
 * frames force version 1; the rest take the negotiated `version`. Returns
 * OCW_OK, OCW_E_OVERFLOW (buffer too small), OCW_E_TOO_LARGE (frame over the
 * limit), or OCW_E_BODY_TOO_LARGE (body over OCW_MAX_BODY_SIZE).
 */
ocw_result ocw_encode_hello(ocw_wbuf *w, const ocw_hello *m);
ocw_result ocw_encode_welcome(ocw_wbuf *w, const ocw_welcome *m);
ocw_result ocw_encode_reject(ocw_wbuf *w, const ocw_reject *m);
ocw_result ocw_encode_auth_challenge(ocw_wbuf *w, uint16_t version, const ocw_auth_challenge *m);
ocw_result ocw_encode_auth_begin(ocw_wbuf *w, uint16_t version, const ocw_auth_begin *m);
ocw_result ocw_encode_auth_redirect(ocw_wbuf *w, uint16_t version, const ocw_auth_redirect *m);
ocw_result ocw_encode_auth_device_begin(ocw_wbuf *w, uint16_t version, const ocw_auth_device_begin *m);
ocw_result ocw_encode_auth_device(ocw_wbuf *w, uint16_t version, const ocw_auth_device *m);
ocw_result ocw_encode_auth_device_poll(ocw_wbuf *w, uint16_t version, const ocw_auth_device_poll *m);
ocw_result ocw_encode_auth_device_token(ocw_wbuf *w, uint16_t version, const ocw_auth_device_token *m);
ocw_result ocw_encode_auth_continue(ocw_wbuf *w, uint16_t version, const ocw_auth_continue *m);
ocw_result ocw_encode_auth(ocw_wbuf *w, uint16_t version, const ocw_auth *m);
ocw_result ocw_encode_auth_ok(ocw_wbuf *w, uint16_t version, const ocw_auth_ok *m);
ocw_result ocw_encode_workspace_info(ocw_wbuf *w, uint16_t version, const ocw_workspace_info *m);
ocw_result ocw_encode_workspace_address(ocw_wbuf *w, uint16_t version, const ocw_workspace_address *m);
ocw_result ocw_encode_server_build(ocw_wbuf *w, uint16_t version, const ocw_server_build *m);
ocw_result ocw_encode_logout(ocw_wbuf *w, uint16_t version, const ocw_logout *m);
ocw_result ocw_encode_send(ocw_wbuf *w, uint16_t version, const ocw_send *m);
ocw_result ocw_encode_send_ack(ocw_wbuf *w, uint16_t version, const ocw_send_ack *m);
ocw_result ocw_encode_broadcast(ocw_wbuf *w, uint16_t version, const ocw_broadcast *m);
ocw_result ocw_encode_client_ack(ocw_wbuf *w, uint16_t version, const ocw_client_ack *m);
ocw_result ocw_encode_read_cursor(ocw_wbuf *w, uint16_t version, const ocw_read_cursor *m);
ocw_result ocw_encode_edit(ocw_wbuf *w, uint16_t version, const ocw_edit *m);
ocw_result ocw_encode_delete(ocw_wbuf *w, uint16_t version, const ocw_delete *m);
ocw_result ocw_encode_msg_edited(ocw_wbuf *w, uint16_t version, const ocw_msg_edited *m);
ocw_result ocw_encode_msg_deleted(ocw_wbuf *w, uint16_t version, const ocw_msg_deleted *m);
ocw_result ocw_encode_react(ocw_wbuf *w, uint16_t version, const ocw_react *m);
ocw_result ocw_encode_reaction_updated(ocw_wbuf *w, uint16_t version, const ocw_reaction_updated *m);
ocw_result ocw_encode_list_reactions(ocw_wbuf *w, uint16_t version, const ocw_list_reactions *m);
ocw_result ocw_encode_pin(ocw_wbuf *w, uint16_t version, const ocw_pin *m);
ocw_result ocw_encode_pin_updated(ocw_wbuf *w, uint16_t version, const ocw_pin_updated *m);
ocw_result ocw_encode_unfurl(ocw_wbuf *w, uint16_t version, const ocw_unfurl *m);
ocw_result ocw_encode_forward(ocw_wbuf *w, uint16_t version, const ocw_forward *m);
ocw_result ocw_encode_action(ocw_wbuf *w, uint16_t version, const ocw_action *m);
ocw_result ocw_encode_post_poll(ocw_wbuf *w, uint16_t version, const ocw_post_poll *m);
ocw_result ocw_encode_vote(ocw_wbuf *w, uint16_t version, const ocw_vote *m);
ocw_result ocw_encode_poll(ocw_wbuf *w, uint16_t version, const ocw_poll_msg *m);
ocw_result ocw_encode_list_poll_voters(ocw_wbuf *w, uint16_t version, const ocw_list_poll_voters *m);
ocw_result ocw_encode_edit_poll(ocw_wbuf *w, uint16_t version, const ocw_edit_poll *m);
ocw_result ocw_encode_todo_add(ocw_wbuf *w, uint16_t version, const ocw_todo_add *m);
ocw_result ocw_encode_todo_mark(ocw_wbuf *w, uint16_t version, const ocw_todo_mark *m);
ocw_result ocw_encode_todo_rename(ocw_wbuf *w, uint16_t version, const ocw_todo_rename *m);
ocw_result ocw_encode_todo(ocw_wbuf *w, uint16_t version, const ocw_todo_msg *m);
ocw_result ocw_encode_poll_voters(ocw_wbuf *w, uint16_t version, uint64_t message_id,
                                const ocw_poll_voter *voters, uint16_t count);
ocw_result ocw_encode_summarize(ocw_wbuf *w, uint16_t version, const ocw_summarize *m);
ocw_result ocw_encode_summary(ocw_wbuf *w, uint16_t version, const ocw_summary *m);
ocw_result ocw_encode_summary_queued(ocw_wbuf *w, uint16_t version, const ocw_summary_queued *m);
ocw_result ocw_encode_summary_req(ocw_wbuf *w, uint16_t version, uint16_t type, const ocw_summary_req *m);
ocw_result ocw_encode_summary_ready(ocw_wbuf *w, uint16_t version, const ocw_summary_ready *m);
ocw_result ocw_encode_summary_open(ocw_wbuf *w, uint16_t version, const ocw_summary_open *m);
ocw_result ocw_encode_summary_dismiss(ocw_wbuf *w, uint16_t version, const ocw_summary_dismiss *m);
ocw_result ocw_encode_attach_media_set(ocw_wbuf *w, uint16_t version, const ocw_attach_media_set *m);
ocw_result ocw_encode_attach_media_ok(ocw_wbuf *w, uint16_t version, const ocw_attach_media_ok *m);
ocw_result ocw_encode_list_pins(ocw_wbuf *w, uint16_t version, const ocw_list_pins *m);
ocw_result ocw_encode_pinned_msg(ocw_wbuf *w, uint16_t version, const ocw_pinned_msg *m);
ocw_result ocw_encode_pins(ocw_wbuf *w, uint16_t version, const ocw_pins *m);
ocw_result ocw_encode_list_members(ocw_wbuf *w, uint16_t version, const ocw_list_members *m);
ocw_result ocw_encode_member_entry(ocw_wbuf *w, uint16_t version, const ocw_member_entry *m);
ocw_result ocw_encode_members(ocw_wbuf *w, uint16_t version, const ocw_members *m);
ocw_result ocw_encode_list_files(ocw_wbuf *w, uint16_t version, const ocw_list_files *m);
ocw_result ocw_encode_list_file_folders(ocw_wbuf *w, uint16_t version);
ocw_result ocw_encode_set_file_folder(ocw_wbuf *w, uint16_t version, const ocw_set_file_folder *m);
ocw_result ocw_encode_file_folder_item(ocw_wbuf *w, uint16_t version, const ocw_file_folder_item *m);
ocw_result ocw_encode_file_folders(ocw_wbuf *w, uint16_t version, const ocw_file_folders *m);
ocw_result ocw_encode_list_channel_feeds(ocw_wbuf *w, uint16_t version, const ocw_list_channel_feeds *m);
ocw_result ocw_encode_set_channel_feed(ocw_wbuf *w, uint16_t version, const ocw_set_channel_feed *m);
ocw_result ocw_encode_channel_feeds(ocw_wbuf *w, uint16_t version, const ocw_channel_feeds *m);
ocw_result ocw_encode_file_access(ocw_wbuf *w, uint16_t version, const ocw_file_access *m);
ocw_result ocw_encode_invitee_joined(ocw_wbuf *w, uint16_t version, const ocw_invitee_joined *m);
ocw_result ocw_encode_file_access_info(ocw_wbuf *w, uint16_t version, const ocw_file_access_info *m);
ocw_result ocw_encode_file_entry(ocw_wbuf *w, uint16_t version, const ocw_file_entry *m);
ocw_result ocw_encode_files(ocw_wbuf *w, uint16_t version, const ocw_files *m);
ocw_result ocw_encode_reactions(ocw_wbuf *w, uint16_t version, const ocw_reactions *m);
ocw_result ocw_encode_send_reply(ocw_wbuf *w, uint16_t version, const ocw_send_reply *m);
ocw_result ocw_encode_thread_reply(ocw_wbuf *w, uint16_t version, const ocw_thread_reply *m);
ocw_result ocw_encode_list_thread(ocw_wbuf *w, uint16_t version, const ocw_list_thread *m);
ocw_result ocw_encode_thread(ocw_wbuf *w, uint16_t version, const ocw_thread *m);
ocw_result ocw_encode_thread_meta(ocw_wbuf *w, uint16_t version, const ocw_thread_meta *m);
ocw_result ocw_encode_create_channel(ocw_wbuf *w, uint16_t version, const ocw_create_channel *m);
ocw_result ocw_encode_create_search_channel(ocw_wbuf *w, uint16_t version, const ocw_create_search_channel *m);
ocw_result ocw_encode_set_search_query(ocw_wbuf *w, uint16_t version, const ocw_set_search_query *m);
ocw_result ocw_encode_search_channel_info(ocw_wbuf *w, uint16_t version, const ocw_search_channel_info *m);
ocw_result ocw_encode_update_channel(ocw_wbuf *w, uint16_t version, const ocw_update_channel *m);
ocw_result ocw_encode_save_item(ocw_wbuf *w, uint16_t version, const ocw_save_item *m);
ocw_result ocw_encode_saved_updated(ocw_wbuf *w, uint16_t version, const ocw_saved_updated *m);
ocw_result ocw_encode_list_saved(ocw_wbuf *w, uint16_t version);
ocw_result ocw_encode_saved_msg(ocw_wbuf *w, uint16_t version, const ocw_saved_msg *m);
ocw_result ocw_encode_saved(ocw_wbuf *w, uint16_t version, const ocw_saved *m);
ocw_result ocw_encode_set_collapsed(ocw_wbuf *w, uint16_t version, const ocw_set_collapsed *m);
ocw_result ocw_encode_set_profile_field(ocw_wbuf *w, uint16_t version, const ocw_set_profile_field *m);
ocw_result ocw_decode_set_profile_field(ocw_rbuf *p, ocw_set_profile_field *m);
ocw_result ocw_encode_profile_fields(ocw_wbuf *w, uint16_t version, const ocw_profile_fields *m);
/* Into `out`, which holds OCW_MAX_PROFILE_FIELDS; more is refused. */
ocw_result ocw_decode_profile_fields(ocw_rbuf *p, ocw_profile_field *out, uint8_t *out_n);
ocw_result ocw_encode_set_profile_field_value(ocw_wbuf *w, uint16_t version, const ocw_profile_field_value *m);
ocw_result ocw_decode_set_profile_field_value(ocw_rbuf *p, ocw_profile_field_value *m);
ocw_result ocw_encode_set_out_of_office(ocw_wbuf *w, uint16_t version, const ocw_set_out_of_office *m);
ocw_result ocw_decode_set_out_of_office(ocw_rbuf *p, ocw_set_out_of_office *m);
ocw_result ocw_encode_collapsed_updated(ocw_wbuf *w, uint16_t version, const ocw_set_collapsed *m);
ocw_result ocw_encode_list_activity(ocw_wbuf *w, uint16_t version, uint8_t filter);
ocw_result ocw_decode_list_activity(ocw_rbuf *p, uint8_t *filter);
ocw_result ocw_encode_activity_entry(ocw_wbuf *w, uint16_t version, const ocw_activity_entry *m);
ocw_result ocw_encode_activity(ocw_wbuf *w, uint16_t version, const ocw_activity *m);
ocw_result ocw_encode_channel_info(ocw_wbuf *w, uint16_t version, const ocw_channel_info *m);
ocw_result ocw_encode_channel_add_manager(ocw_wbuf *w, uint16_t version, const ocw_channel_member_op *m);
ocw_result ocw_encode_channel_remove_manager(ocw_wbuf *w, uint16_t version, const ocw_channel_member_op *m);
ocw_result ocw_decode_channel_manager_op(ocw_rbuf *p, ocw_channel_member_op *m);   /* both frames */
ocw_result ocw_encode_mention_unresolved(ocw_wbuf *w, uint16_t version, const ocw_mention_unresolved *m);
ocw_result ocw_encode_list_channels(ocw_wbuf *w, uint16_t version);
/* Bodyless request for the storage report (REQ-214); owner/admin only. */
ocw_result ocw_encode_storage_status_req(ocw_wbuf *w, uint16_t version);
ocw_result ocw_encode_deactivate_self(ocw_wbuf *w, uint16_t version);
ocw_result ocw_encode_channel_list(ocw_wbuf *w, uint16_t version, const ocw_channel_list *m);
ocw_result ocw_encode_join_channel(ocw_wbuf *w, uint16_t version, const ocw_channel_ref *m);
ocw_result ocw_encode_leave_channel(ocw_wbuf *w, uint16_t version, const ocw_channel_ref *m);
ocw_result ocw_encode_channel_visited(ocw_wbuf *w, uint16_t version, const ocw_channel_ref *m);
ocw_result ocw_encode_get_message_versions(ocw_wbuf *w, uint16_t version, const ocw_get_message_versions *m);
ocw_result ocw_encode_message_versions(ocw_wbuf *w, uint16_t version, const ocw_message_versions *m);
ocw_result ocw_encode_set_reminder(ocw_wbuf *w, uint16_t version, const ocw_set_reminder *m);
ocw_result ocw_encode_reminders(ocw_wbuf *w, uint16_t version, const ocw_reminders *m);
ocw_result ocw_encode_list_deleted_files(ocw_wbuf *w, uint16_t version);
ocw_result ocw_encode_deleted_files(ocw_wbuf *w, uint16_t version, const ocw_deleted_files *m);
ocw_result ocw_encode_restore_file(ocw_wbuf *w, uint16_t version, const ocw_restore_file *m);
ocw_result ocw_encode_set_linkifier(ocw_wbuf *w, uint16_t version, const ocw_set_linkifier *m);
ocw_result ocw_encode_linkifiers(ocw_wbuf *w, uint16_t version, const ocw_linkifiers *m);
ocw_result ocw_encode_invite_to_channel(ocw_wbuf *w, uint16_t version, const ocw_channel_member_op *m);
ocw_result ocw_encode_remove_from_channel(ocw_wbuf *w, uint16_t version, const ocw_channel_member_op *m);
ocw_result ocw_encode_open_dm(ocw_wbuf *w, uint16_t version, const ocw_open_dm *m);
ocw_result ocw_encode_create_webhook(ocw_wbuf *w, uint16_t version, const ocw_create_webhook *m);
ocw_result ocw_encode_webhook_info(ocw_wbuf *w, uint16_t version, const ocw_webhook_info *m);
ocw_result ocw_encode_list_webhooks(ocw_wbuf *w, uint16_t version, const ocw_list_webhooks *m);
ocw_result ocw_encode_webhook_list(ocw_wbuf *w, uint16_t version, const ocw_webhook_list *m);
ocw_result ocw_encode_delete_webhook(ocw_wbuf *w, uint16_t version, const ocw_delete_webhook *m);
ocw_result ocw_encode_set_webhook_state(ocw_wbuf *w, uint16_t version, const ocw_set_webhook_state *m);
ocw_result ocw_encode_rotate_webhook(ocw_wbuf *w, uint16_t version, const ocw_rotate_webhook *m);
ocw_result ocw_encode_set_notify_default(ocw_wbuf *w, uint16_t version, const ocw_set_notify_default *m);
ocw_result ocw_encode_set_avatar(ocw_wbuf *w, uint16_t version, const ocw_set_avatar *m);
ocw_result ocw_encode_open_group_dm(ocw_wbuf *w, uint16_t version, const ocw_open_group_dm *m);
ocw_result ocw_encode_list_groups(ocw_wbuf *w, uint16_t version);
ocw_result ocw_encode_create_group(ocw_wbuf *w, uint16_t version, const ocw_create_group *m);
ocw_result ocw_encode_update_group(ocw_wbuf *w, uint16_t version, const ocw_update_group *m);
ocw_result ocw_encode_delete_group(ocw_wbuf *w, uint16_t version, const ocw_group_ref *m);
/* `type` is OCW_MSG_GROUP_ADD_MEMBERS or OCW_MSG_GROUP_REMOVE_MEMBERS. */
ocw_result ocw_encode_group_members_op(ocw_wbuf *w, uint16_t version, uint16_t type, const ocw_group_members_op *m);
ocw_result ocw_encode_group_info(ocw_wbuf *w, uint16_t version, const ocw_group_info *m);
ocw_result ocw_encode_group_deleted(ocw_wbuf *w, uint16_t version, const ocw_group_ref *m);
ocw_result ocw_encode_groups_end(ocw_wbuf *w, uint16_t version, const ocw_groups_end *m);
/* `type` is OCW_MSG_CHANNEL_ADD_GROUP or OCW_MSG_CHANNEL_REMOVE_GROUP. */
ocw_result ocw_encode_channel_group_op(ocw_wbuf *w, uint16_t version, uint16_t type, const ocw_channel_group_op *m);
ocw_result ocw_encode_channel_groups(ocw_wbuf *w, uint16_t version, const ocw_channel_groups *m);
ocw_result ocw_encode_channel_via_group(ocw_wbuf *w, uint16_t version, const ocw_channel_via_group *m);
ocw_result ocw_encode_mention_unresolved_more(ocw_wbuf *w, uint16_t version, const ocw_mention_unresolved_more *m);
ocw_result ocw_encode_alerts_summary(ocw_wbuf *w, uint16_t version, const ocw_alerts_summary *m);
ocw_result ocw_encode_restore(ocw_wbuf *w, uint16_t version, const ocw_restore *m);
/* MSG_RESTORED: a BROADCAST under its own type; read with ocw_decode_broadcast. */
ocw_result ocw_encode_msg_restored(ocw_wbuf *w, uint16_t version, const ocw_broadcast *m);
ocw_result ocw_encode_alerts_list(ocw_wbuf *w, uint16_t version);
ocw_result ocw_encode_alerts(ocw_wbuf *w, uint16_t version, const ocw_alerts *m);
ocw_result ocw_encode_alert_ack(ocw_wbuf *w, uint16_t version, const ocw_alert_ack *m);
ocw_result ocw_encode_add_emoji(ocw_wbuf *w, uint16_t version, const ocw_add_emoji *m);
ocw_result ocw_encode_delete_emoji(ocw_wbuf *w, uint16_t version, const ocw_delete_emoji *m);
ocw_result ocw_encode_rename_emoji(ocw_wbuf *w, uint16_t version, const ocw_rename_emoji *m);
ocw_result ocw_decode_rename_emoji(ocw_rbuf *p, ocw_rename_emoji *m);
ocw_result ocw_encode_list_emoji(ocw_wbuf *w, uint16_t version);
ocw_result ocw_encode_emoji_list(ocw_wbuf *w, uint16_t version, const ocw_emoji_list *m);
ocw_result ocw_decode_set_notify_default(ocw_rbuf *p, ocw_set_notify_default *m);
ocw_result ocw_decode_set_avatar(ocw_rbuf *p, ocw_set_avatar *m);
ocw_result ocw_decode_open_group_dm(ocw_rbuf *p, ocw_open_group_dm *m);
ocw_result ocw_encode_add_to_dm(ocw_wbuf *w, uint16_t version, const ocw_add_to_dm *m);
ocw_result ocw_decode_add_to_dm(ocw_rbuf *p, ocw_add_to_dm *m);
ocw_result ocw_decode_list_groups(ocw_rbuf *p);
ocw_result ocw_decode_create_group(ocw_rbuf *p, ocw_create_group *m);
ocw_result ocw_decode_update_group(ocw_rbuf *p, ocw_update_group *m);
ocw_result ocw_decode_group_ref(ocw_rbuf *p, ocw_group_ref *m);
ocw_result ocw_decode_group_members_op(ocw_rbuf *p, ocw_group_members_op *m);
/* `members` receives up to `cap` ids; more than `cap` is malformed. */
ocw_result ocw_decode_group_info(ocw_rbuf *p, ocw_group_info *m, uint64_t *members, uint16_t cap);
ocw_result ocw_decode_groups_end(ocw_rbuf *p, ocw_groups_end *m);
ocw_result ocw_decode_channel_group_op(ocw_rbuf *p, ocw_channel_group_op *m);
ocw_result ocw_decode_channel_groups(ocw_rbuf *p, ocw_channel_groups *m, uint64_t *group_ids, uint16_t cap);
/* `user_ids` receives up to `cap`; more is malformed. */
ocw_result ocw_decode_channel_via_group(ocw_rbuf *p, ocw_channel_via_group *m, uint64_t *user_ids, uint16_t cap);
ocw_result ocw_decode_mention_unresolved_more(ocw_rbuf *p, ocw_mention_unresolved_more *m);
ocw_result ocw_decode_alerts_summary(ocw_rbuf *p, ocw_alerts_summary *m);
ocw_result ocw_decode_restore(ocw_rbuf *p, ocw_restore *m);
/* Into `out` (room for `cap`); the slices point into the frame. */
ocw_result ocw_decode_alerts(ocw_rbuf *p, ocw_alerts *m, ocw_alert *out, uint16_t cap);
ocw_result ocw_decode_alert_ack(ocw_rbuf *p, ocw_alert_ack *m);
ocw_result ocw_decode_add_emoji(ocw_rbuf *p, ocw_add_emoji *m);
ocw_result ocw_decode_delete_emoji(ocw_rbuf *p, ocw_delete_emoji *m);
ocw_result ocw_decode_list_emoji(ocw_rbuf *p);
ocw_result ocw_decode_emoji_list(ocw_rbuf *p, ocw_emoji_entry *entries, uint16_t cap, uint16_t *out_count);
ocw_result ocw_encode_list_sessions(ocw_wbuf *w, uint16_t version);

/* MARK_ALL_READ carries no body, so there is nothing to decode: the frame's
 * presence is the whole message and the header already said who sent it. */
ocw_result ocw_encode_mark_all_read(ocw_wbuf *w, uint16_t version);

/* A channel's description (REQ-034). `description` is empty when there is none;
 * the daemon never sends more than OCW_MAX_DESCRIPTION bytes of it. */
typedef struct { uint64_t channel_id; } ocw_get_channel_description;
typedef struct { uint64_t channel_id; ocw_slice description; } ocw_channel_description;
ocw_result ocw_encode_get_channel_description(ocw_wbuf *w, uint16_t version,
                                            const ocw_get_channel_description *m);
ocw_result ocw_decode_get_channel_description(ocw_rbuf *r, ocw_get_channel_description *m);
/* GET_CHANNEL_INFO: answered with one CHANNEL_INFO, to this connection. */
typedef struct { uint64_t channel_id; } ocw_get_channel_info;
ocw_result ocw_encode_get_channel_info(ocw_wbuf *w, uint16_t version, const ocw_get_channel_info *m);
ocw_result ocw_decode_get_channel_info(ocw_rbuf *r, ocw_get_channel_info *m);
ocw_result ocw_encode_channel_description(ocw_wbuf *w, uint16_t version,
                                        const ocw_channel_description *m);
ocw_result ocw_decode_channel_description(ocw_rbuf *r, ocw_channel_description *m);
ocw_result ocw_encode_session_list(ocw_wbuf *w, uint16_t version, const ocw_session_list *m);
ocw_result ocw_decode_session_list(ocw_rbuf *p, ocw_session_entry *entries, uint16_t cap,
                                 uint16_t *out_count);
ocw_result ocw_encode_list_file_channels(ocw_wbuf *w, uint16_t version);
ocw_result ocw_encode_file_channels(ocw_wbuf *w, uint16_t version, const ocw_file_channels *m);
ocw_result ocw_decode_file_channels(ocw_rbuf *p, ocw_file_channel_entry *entries, uint16_t cap,
                                  uint16_t *out_count);
ocw_result ocw_encode_set_status(ocw_wbuf *w, uint16_t version, const ocw_set_status *m);
ocw_result ocw_encode_set_profile(ocw_wbuf *w, uint16_t version, const ocw_set_profile *m);
ocw_result ocw_encode_profile_info(ocw_wbuf *w, uint16_t version, const ocw_profile_info *m);
ocw_result ocw_encode_set_mute(ocw_wbuf *w, uint16_t version, const ocw_set_mute *m);
ocw_result ocw_encode_set_read_cursor(ocw_wbuf *w, uint16_t version, const ocw_set_read_cursor *m);
ocw_result ocw_encode_list_invites(ocw_wbuf *w, uint16_t version);
ocw_result ocw_encode_invite_list(ocw_wbuf *w, uint16_t version, const ocw_invite_list *m);
ocw_result ocw_encode_revoke_invite(ocw_wbuf *w, uint16_t version, const ocw_revoke_invite *m);
ocw_result ocw_encode_invite_revoked(ocw_wbuf *w, uint16_t version, const ocw_revoke_invite *m);
ocw_result ocw_encode_webhook_deleted(ocw_wbuf *w, uint16_t version, const ocw_webhook_deleted *m);
ocw_result ocw_encode_set_presence(ocw_wbuf *w, uint16_t version, const ocw_set_presence *m);
ocw_result ocw_encode_presence_update(ocw_wbuf *w, uint16_t version, const ocw_presence_update *m);
ocw_result ocw_encode_typing(ocw_wbuf *w, uint16_t version, const ocw_typing *m);
ocw_result ocw_encode_typing_update(ocw_wbuf *w, uint16_t version, const ocw_typing_update *m);
ocw_result ocw_encode_set_notify_pref(ocw_wbuf *w, uint16_t version, const ocw_set_notify_pref *m);
ocw_result ocw_encode_set_tz_offset(ocw_wbuf *w, uint16_t version, const ocw_set_tz_offset *m);
ocw_result ocw_encode_set_snooze(ocw_wbuf *w, uint16_t version, const ocw_set_snooze *m);
ocw_result ocw_encode_snooze(ocw_wbuf *w, uint16_t version, const ocw_snooze *m);
ocw_result ocw_encode_set_schedule(ocw_wbuf *w, uint16_t version, const ocw_schedule *m);
ocw_result ocw_encode_schedule(ocw_wbuf *w, uint16_t version, const ocw_schedule *m);
ocw_result ocw_encode_set_keywords(ocw_wbuf *w, uint16_t version, const ocw_set_keywords *m);
ocw_result ocw_encode_set_priority(ocw_wbuf *w, uint16_t version, const ocw_set_priority *m);
ocw_result ocw_encode_set_user_mute(ocw_wbuf *w, uint16_t version, const ocw_set_user_mute *m);
ocw_result ocw_decode_set_user_mute(ocw_rbuf *r, ocw_set_user_mute *m);
ocw_result ocw_encode_muted_users(ocw_wbuf *w, uint16_t version, const ocw_muted_users *m);
/* Into `ids`, which holds OCW_MAX_MUTED_USERS; a frame with more is refused. */
ocw_result ocw_decode_muted_users(ocw_rbuf *r, uint64_t *ids, uint16_t *out_n);
/* Search exclusions (REQ-081): SET_SEARCH_EXCLUDE, and the whole list. */
#define OCW_MAX_SEARCH_EXCLUDED 256u
typedef struct { uint64_t channel_id; uint8_t on; } ocw_set_search_exclude;
typedef struct { uint16_t count; const uint64_t *ids; } ocw_search_excluded;
ocw_result ocw_encode_set_search_exclude(ocw_wbuf *w, uint16_t version, const ocw_set_search_exclude *m);
ocw_result ocw_decode_set_search_exclude(ocw_rbuf *r, ocw_set_search_exclude *m);
ocw_result ocw_encode_search_excluded(ocw_wbuf *w, uint16_t version, const ocw_search_excluded *m);
/* Into `ids`, which holds OCW_MAX_SEARCH_EXCLUDED; a frame with more is refused. */
ocw_result ocw_decode_search_excluded(ocw_rbuf *r, uint64_t *ids, uint16_t *out_n);
ocw_result ocw_encode_set_block(ocw_wbuf *w, uint16_t version, const ocw_set_block *m);
ocw_result ocw_decode_set_block(ocw_rbuf *r, ocw_set_block *m);
ocw_result ocw_encode_blocks(ocw_wbuf *w, uint16_t version, const ocw_blocks *m);
/* Into `ids`, which holds OCW_MAX_BLOCKS; more is refused. */
ocw_result ocw_decode_blocks(ocw_rbuf *r, uint8_t *dm_privacy, uint64_t *ids, uint16_t *out_n);
ocw_result ocw_encode_list_blocks(ocw_wbuf *w, uint16_t version);
ocw_result ocw_encode_block_list(ocw_wbuf *w, uint16_t version, const ocw_block_list *m);
/* Into `out`, which holds OCW_BLOCK_LIST_MAX; more is refused. */
ocw_result ocw_decode_block_list(ocw_rbuf *r, ocw_block_entry *out, uint16_t *out_n);
ocw_result ocw_encode_set_dm_privacy(ocw_wbuf *w, uint16_t version, uint8_t value);
ocw_result ocw_decode_set_dm_privacy(ocw_rbuf *r, uint8_t *value);
ocw_result ocw_encode_alert_prefs(ocw_wbuf *w, uint16_t version, const ocw_alert_prefs *m);
ocw_result ocw_encode_list_threads(ocw_wbuf *w, uint16_t version, const ocw_list_threads *m);
ocw_result ocw_encode_thread_summary(ocw_wbuf *w, uint16_t version, const ocw_thread_summary *m);
ocw_result ocw_encode_threads(ocw_wbuf *w, uint16_t version, const ocw_threads *m);
ocw_result ocw_encode_set_thread_follow(ocw_wbuf *w, uint16_t version, const ocw_set_thread_follow *m);
ocw_result ocw_encode_set_channel_thread_follow(ocw_wbuf *w, uint16_t version, const ocw_set_channel_thread_follow *m);
ocw_result ocw_encode_mark_thread_read(ocw_wbuf *w, uint16_t version, const ocw_mark_thread_read *m);
ocw_result ocw_encode_register_device_token(ocw_wbuf *w, uint16_t version, const ocw_register_device_token *m);
ocw_result ocw_encode_unregister_device_token(ocw_wbuf *w, uint16_t version, ocw_slice token);
ocw_result ocw_encode_device_token_ack(ocw_wbuf *w, uint16_t version, const ocw_device_token_ack *m);
ocw_result ocw_encode_list_notify_prefs(ocw_wbuf *w, uint16_t version);
ocw_result ocw_encode_notify_prefs(ocw_wbuf *w, uint16_t version, const ocw_notify_prefs *m);
ocw_result ocw_encode_schedule_message(ocw_wbuf *w, uint16_t version, const ocw_schedule_message *m);
ocw_result ocw_encode_list_scheduled(ocw_wbuf *w, uint16_t version);
ocw_result ocw_encode_cancel_scheduled(ocw_wbuf *w, uint16_t version, const ocw_cancel_scheduled *m);
ocw_result ocw_encode_update_scheduled(ocw_wbuf *w, uint16_t version, const ocw_update_scheduled *m);
ocw_result ocw_encode_scheduled(ocw_wbuf *w, uint16_t version, const ocw_scheduled *m);
ocw_result ocw_encode_scheduled_list(ocw_wbuf *w, uint16_t version, const ocw_scheduled_list *m);
ocw_result ocw_encode_set_draft(ocw_wbuf *w, uint16_t version, const ocw_set_draft *m);
ocw_result ocw_encode_list_drafts(ocw_wbuf *w, uint16_t version);
ocw_result ocw_encode_draft(ocw_wbuf *w, uint16_t version, const ocw_draft *m);
ocw_result ocw_encode_drafts(ocw_wbuf *w, uint16_t version, const ocw_drafts *m);
ocw_result ocw_encode_set_client_setting(ocw_wbuf *w, uint16_t version, const ocw_set_client_setting *m);
ocw_result ocw_encode_list_client_settings(ocw_wbuf *w, uint16_t version, const ocw_list_client_settings *m);
ocw_result ocw_encode_audit_query(ocw_wbuf *w, uint16_t ver, const ocw_audit_query *m);
ocw_result ocw_decode_audit_query(ocw_rbuf *r, ocw_audit_query *m);
ocw_result ocw_encode_audit_page(ocw_wbuf *w, uint16_t ver, const ocw_audit_page *m);
/* Decodes into `out` (caller-provided, `cap` entries); slices point into `r`. */
ocw_result ocw_decode_audit_page(ocw_rbuf *r, ocw_audit_entry *out, uint16_t cap, uint16_t *n);

ocw_result ocw_encode_storage_status(ocw_wbuf *w, uint16_t ver, const ocw_storage_status *m);
ocw_result ocw_decode_storage_status(ocw_rbuf *r, ocw_storage_status *m);
ocw_result ocw_encode_usage_req(ocw_wbuf *w, uint16_t ver, const ocw_usage_req *m);
ocw_result ocw_decode_usage_req(ocw_rbuf *r, ocw_usage_req *m);
ocw_result ocw_encode_usage(ocw_wbuf *w, uint16_t ver, const ocw_usage *m);
/* Into the caller's arrays, which hold OCW_USAGE_MAX_DAYS, OCW_USAGE_MAX_WEEKS and
 * OCW_USAGE_TOP_CHANNELS entries; a frame claiming more is refused. */
ocw_result ocw_decode_usage(ocw_rbuf *r, ocw_usage *m, ocw_usage_day *days, ocw_usage_week *weeks,
                          ocw_usage_channel *channels);

ocw_result ocw_encode_client_settings(ocw_wbuf *w, uint16_t version, const ocw_client_settings *m);
ocw_result ocw_encode_call_start(ocw_wbuf *w, uint16_t version, const ocw_call_start *m);
ocw_result ocw_encode_call_join(ocw_wbuf *w, uint16_t version, const ocw_call_join *m);
ocw_result ocw_encode_call_subject(ocw_wbuf *w, uint16_t version, const ocw_call_subject *m);
ocw_result ocw_encode_call_history(ocw_wbuf *w, uint16_t version, const ocw_call_history *m);
ocw_result ocw_encode_call_record(ocw_wbuf *w, uint16_t version, const ocw_call_record *m);
ocw_result ocw_encode_call_history_page(ocw_wbuf *w, uint16_t version, const ocw_call_history_page *m);
ocw_result ocw_encode_call_detail(ocw_wbuf *w, uint16_t version, const ocw_call_detail *m);
ocw_result ocw_encode_call_page(ocw_wbuf *w, uint16_t version, const ocw_call_page *m);
ocw_result ocw_encode_call_delete(ocw_wbuf *w, uint16_t version, uint16_t type, const ocw_call_delete *m);
ocw_result ocw_encode_call_leave(ocw_wbuf *w, uint16_t version, const ocw_call_leave *m);
ocw_result ocw_encode_call_joined(ocw_wbuf *w, uint16_t version, const ocw_call_joined *m);
ocw_result ocw_encode_call_roster(ocw_wbuf *w, uint16_t version, const ocw_call_roster *m);
ocw_result ocw_encode_call_invite(ocw_wbuf *w, uint16_t version, const ocw_call_invite *m);
ocw_result ocw_encode_call_decline(ocw_wbuf *w, uint16_t version, const ocw_call_decline *m);
ocw_result ocw_encode_call_end(ocw_wbuf *w, uint16_t version, const ocw_call_end *m);
ocw_result ocw_encode_call_state(ocw_wbuf *w, uint16_t version, const ocw_call_state *m);
ocw_result ocw_encode_call_key(ocw_wbuf *w, uint16_t version, const ocw_call_key *m);
ocw_result ocw_encode_call_key_for(ocw_wbuf *w, uint16_t version, const ocw_call_key_for *m);
ocw_result ocw_encode_pdm_open(ocw_wbuf *w, uint16_t version, const ocw_pdm_open *m);
ocw_result ocw_encode_pdm_opened(ocw_wbuf *w, uint16_t version, const ocw_pdm_opened *m);
ocw_result ocw_encode_pdm_invite(ocw_wbuf *w, uint16_t version, const ocw_pdm_invite *m);
/* `type` is OCW_MSG_PDM_HS or OCW_MSG_PDM_HS_FOR: one layout, two directions. */
ocw_result ocw_encode_pdm_hs(ocw_wbuf *w, uint16_t version, uint16_t type, const ocw_pdm_hs *m);
/* `type` is OCW_MSG_PDM_SEND or OCW_MSG_PDM_MSG. */
ocw_result ocw_encode_pdm_msg(ocw_wbuf *w, uint16_t version, uint16_t type, const ocw_pdm_msg *m);
ocw_result ocw_encode_pdm_end(ocw_wbuf *w, uint16_t version, const ocw_pdm_end *m);
ocw_result ocw_encode_call_share(ocw_wbuf *w, uint16_t version, const ocw_call_share *m);
ocw_result ocw_encode_call_media_up(ocw_wbuf *w, uint16_t version, const ocw_call_media_pkt *m);
ocw_result ocw_encode_call_media_down(ocw_wbuf *w, uint16_t version, const ocw_call_media_pkt *m);
ocw_result ocw_encode_call_camera(ocw_wbuf *w, uint16_t version, const ocw_call_camera *m);
ocw_result ocw_encode_call_video_sub(ocw_wbuf *w, uint16_t version, const ocw_call_video_sub *m);
ocw_result ocw_encode_call_share_sub(ocw_wbuf *w, uint16_t version, const ocw_call_share_sub *m);
ocw_result ocw_encode_call_transcribe(ocw_wbuf *w, uint16_t version, const ocw_call_transcribe *m);
ocw_result ocw_encode_call_transcription(ocw_wbuf *w, uint16_t version, const ocw_call_transcription *m);
ocw_result ocw_encode_call_caption(ocw_wbuf *w, uint16_t version, const ocw_call_caption *m);
ocw_result ocw_decode_call_caption(ocw_rbuf *p, ocw_call_caption *m);
ocw_result ocw_encode_upload_begin(ocw_wbuf *w, uint16_t version, const ocw_upload_begin *m);
ocw_result ocw_encode_upload_ready(ocw_wbuf *w, uint16_t version, const ocw_upload_ready *m);
ocw_result ocw_encode_upload_chunk(ocw_wbuf *w, uint16_t version, const ocw_upload_chunk *m);
ocw_result ocw_encode_upload_ack(ocw_wbuf *w, uint16_t version, const ocw_upload_ack *m);
ocw_result ocw_encode_upload_end(ocw_wbuf *w, uint16_t version, const ocw_upload_end *m);
ocw_result ocw_encode_upload_ok(ocw_wbuf *w, uint16_t version, const ocw_upload_ok *m);
ocw_result ocw_encode_tts_info(ocw_wbuf *w, uint16_t version, const ocw_tts_info *m);
ocw_result ocw_encode_audio_get(ocw_wbuf *w, uint16_t version, const ocw_audio_get *m);
ocw_result ocw_encode_audio_info(ocw_wbuf *w, uint16_t version, const ocw_audio_info *m);
ocw_result ocw_encode_audio_chunk(ocw_wbuf *w, uint16_t version, const ocw_audio_chunk *m);
ocw_result ocw_encode_audio_end(ocw_wbuf *w, uint16_t version, const ocw_audio_end *m);
ocw_result ocw_encode_export_get(ocw_wbuf *w, uint16_t version, const ocw_export_get *m);
ocw_result ocw_encode_preview_begin(ocw_wbuf *w, uint16_t version, const ocw_preview_begin *m);
ocw_result ocw_encode_preview_info(ocw_wbuf *w, uint16_t version, const ocw_preview_info *m);
ocw_result ocw_encode_preview_page(ocw_wbuf *w, uint16_t version, const ocw_preview_page *m);
ocw_result ocw_encode_preview_page_info(ocw_wbuf *w, uint16_t version, const ocw_preview_page_info *m);
ocw_result ocw_encode_preview_chunk(ocw_wbuf *w, uint16_t version, const ocw_preview_chunk *m);
ocw_result ocw_encode_preview_end(ocw_wbuf *w, uint16_t version, const ocw_preview_end *m);
ocw_result ocw_encode_create_agent(ocw_wbuf *w, uint16_t version, const ocw_create_agent *m);
ocw_result ocw_encode_agent_token(ocw_wbuf *w, uint16_t version, const ocw_agent_token *m);
ocw_result ocw_encode_remove_agent(ocw_wbuf *w, uint16_t version, const ocw_remove_agent *m);
ocw_result ocw_encode_mint_agent_token(ocw_wbuf *w, uint16_t version, const ocw_mint_agent_token *m);
ocw_result ocw_encode_list_agent_tokens(ocw_wbuf *w, uint16_t version, const ocw_list_agent_tokens *m);
ocw_result ocw_encode_agent_token_list(ocw_wbuf *w, uint16_t version, const ocw_agent_token_list *m);
ocw_result ocw_encode_revoke_agent_token(ocw_wbuf *w, uint16_t version, const ocw_revoke_agent_token *m);
ocw_result ocw_encode_connection_code(ocw_wbuf *w, uint16_t version, const ocw_connection_code *m);
ocw_result ocw_encode_connection_request(ocw_wbuf *w, uint16_t version, const ocw_connection_request *m);
ocw_result ocw_encode_connection_decide(ocw_wbuf *w, uint16_t version, const ocw_connection_decide *m);
ocw_result ocw_encode_connection_decided(ocw_wbuf *w, uint16_t version, const ocw_connection_decided *m);
ocw_result ocw_encode_list_connections(ocw_wbuf *w, uint16_t version, const ocw_list_connections *m);
ocw_result ocw_encode_connection_list(ocw_wbuf *w, uint16_t version, const ocw_connection_list *m);
ocw_result ocw_encode_revoke_connection(ocw_wbuf *w, uint16_t version, const ocw_revoke_connection *m);
ocw_result ocw_encode_create_outgoing_webhook(ocw_wbuf *w, uint16_t version, const ocw_create_outgoing_webhook *m);
ocw_result ocw_encode_app_upload(ocw_wbuf *w, uint16_t version, const ocw_app_upload *m);
ocw_result ocw_encode_list_apps(ocw_wbuf *w, uint16_t version);
ocw_result ocw_encode_app_info(ocw_wbuf *w, uint16_t version, const ocw_app_info *m);
ocw_result ocw_encode_apps_end(ocw_wbuf *w, uint16_t version, const ocw_apps_end *m);
ocw_result ocw_encode_decide_app(ocw_wbuf *w, uint16_t version, const ocw_decide_app *m);
ocw_result ocw_encode_uninstall_app(ocw_wbuf *w, uint16_t version, const ocw_uninstall_app *m);
ocw_result ocw_encode_app_secrets(ocw_wbuf *w, uint16_t version, const ocw_app_secrets *m);
ocw_result ocw_encode_set_app_runtime(ocw_wbuf *w, uint16_t version, const ocw_set_app_runtime *m);
ocw_result ocw_encode_app_delegate(ocw_wbuf *w, uint16_t version, const ocw_app_delegate *m);
ocw_result ocw_encode_app_delegates(ocw_wbuf *w, uint16_t version, const ocw_app_delegates *m);
ocw_result ocw_encode_app_refused(ocw_wbuf *w, uint16_t version, const ocw_app_refused *m);
ocw_result ocw_encode_app_code(ocw_wbuf *w, uint16_t version, const ocw_app_code *m);
ocw_result ocw_encode_app_code_info(ocw_wbuf *w, uint16_t version, const ocw_app_code_info *m);
ocw_result ocw_encode_ephemeral(ocw_wbuf *w, uint16_t version, const ocw_ephemeral *m);
ocw_result ocw_encode_app_commands_get(ocw_wbuf *w, uint16_t version, const ocw_app_commands_get *m);
ocw_result ocw_encode_app_commands(ocw_wbuf *w, uint16_t version, const ocw_app_commands *m);
ocw_result ocw_encode_app_run(ocw_wbuf *w, uint16_t version, const ocw_app_run *m);
ocw_result ocw_encode_message_blocks(ocw_wbuf *w, uint16_t version, const ocw_message_blocks *m);
ocw_result ocw_encode_app_action(ocw_wbuf *w, uint16_t version, const ocw_app_action *m);
ocw_result ocw_encode_app_view(ocw_wbuf *w, uint16_t version, const ocw_app_view *m);
ocw_result ocw_encode_app_view_submit(ocw_wbuf *w, uint16_t version, const ocw_app_view_submit *m);
ocw_result ocw_encode_app_home_get(ocw_wbuf *w, uint16_t version, const ocw_app_home_get *m);
ocw_result ocw_encode_set_app_secret(ocw_wbuf *w, uint16_t version, const ocw_set_app_secret *m);
ocw_result ocw_encode_rotate_app_hook(ocw_wbuf *w, uint16_t version, const ocw_rotate_app_hook *m);
ocw_result ocw_encode_rotate_app_client_secret(ocw_wbuf *w, uint16_t version, const ocw_rotate_app_client_secret *m);
ocw_result ocw_encode_app_options_get(ocw_wbuf *w, uint16_t version, const ocw_app_options_get *m);
ocw_result ocw_encode_app_options(ocw_wbuf *w, uint16_t version, const ocw_app_options *m);
ocw_result ocw_encode_app_hook(ocw_wbuf *w, uint16_t version, const ocw_app_hook *m);
ocw_result ocw_encode_app_links_get(ocw_wbuf *w, uint16_t version, const ocw_app_links_get *m);
ocw_result ocw_encode_app_links(ocw_wbuf *w, uint16_t version, const ocw_app_links *m);
ocw_result ocw_encode_app_link_revoke(ocw_wbuf *w, uint16_t version, const ocw_app_link_revoke *m);
ocw_result ocw_encode_app_grants_get(ocw_wbuf *w, uint16_t version);
ocw_result ocw_encode_app_grants(ocw_wbuf *w, uint16_t version, const ocw_app_grants *m);
ocw_result ocw_encode_app_grant_revoke(ocw_wbuf *w, uint16_t version, const ocw_app_grant_revoke *m);
ocw_result ocw_encode_outgoing_webhook_secret(ocw_wbuf *w, uint16_t version, const ocw_outgoing_webhook_secret *m);
ocw_result ocw_encode_release_notes_get(ocw_wbuf *w, uint16_t version, const ocw_release_notes_get *m);
ocw_result ocw_encode_sync(ocw_wbuf *w, uint16_t version, const ocw_sync *m);
ocw_result ocw_encode_sync_done(ocw_wbuf *w, uint16_t version, const ocw_sync *m);
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
ocw_result ocw_encode_clock_advance_harness(ocw_wbuf *w, uint16_t version, const ocw_clock_advance_harness *m);
ocw_result ocw_encode_clock_advance_done_harness(ocw_wbuf *w, uint16_t version, const ocw_sync *m);
#endif
ocw_result ocw_encode_release_notes(ocw_wbuf *w, uint16_t version, const ocw_release_notes *m);
ocw_result ocw_encode_list_outgoing_webhooks(ocw_wbuf *w, uint16_t version);
ocw_result ocw_encode_outgoing_webhook_list(ocw_wbuf *w, uint16_t version, const ocw_outgoing_webhook_list *m);
ocw_result ocw_encode_set_outgoing_webhook(ocw_wbuf *w, uint16_t version, const ocw_set_outgoing_webhook *m);
ocw_result ocw_encode_delete_outgoing_webhook(ocw_wbuf *w, uint16_t version, const ocw_delete_outgoing_webhook *m);
ocw_result ocw_encode_export_info(ocw_wbuf *w, uint16_t version, const ocw_export_info *m);
ocw_result ocw_encode_export_chunk(ocw_wbuf *w, uint16_t version, const ocw_export_chunk *m);
ocw_result ocw_encode_export_end(ocw_wbuf *w, uint16_t version, const ocw_export_end *m);
ocw_result ocw_encode_capabilities(ocw_wbuf *w, uint16_t version, const ocw_capabilities *m);
ocw_result ocw_encode_workspace_settings(ocw_wbuf *w, uint16_t version, const ocw_workspace_settings *m);
ocw_result ocw_encode_read_receipts(ocw_wbuf *w, uint16_t version, const ocw_read_receipts *m);
ocw_result ocw_encode_voice_preview_get(ocw_wbuf *w, uint16_t version, const ocw_voice_preview_get *m);
ocw_result ocw_encode_stt_info(ocw_wbuf *w, uint16_t version, const ocw_stt_info *m);
ocw_result ocw_encode_stt_begin(ocw_wbuf *w, uint16_t version, const ocw_stt_begin *m);
ocw_result ocw_encode_stt_chunk(ocw_wbuf *w, uint16_t version, const ocw_stt_chunk *m);
ocw_result ocw_encode_stt_end(ocw_wbuf *w, uint16_t version, const ocw_stt_end *m);
ocw_result ocw_encode_stt_text(ocw_wbuf *w, uint16_t version, const ocw_stt_text *m);
ocw_result ocw_encode_download_begin(ocw_wbuf *w, uint16_t version, const ocw_download_begin *m);
ocw_result ocw_encode_download_info(ocw_wbuf *w, uint16_t version, const ocw_download_info *m);
ocw_result ocw_encode_download_chunk(ocw_wbuf *w, uint16_t version, const ocw_download_chunk *m);
ocw_result ocw_encode_download_end(ocw_wbuf *w, uint16_t version, const ocw_download_end *m);
ocw_result ocw_encode_transfer_cancel(ocw_wbuf *w, uint16_t version, const ocw_transfer_cancel *m);
ocw_result ocw_encode_list_users(ocw_wbuf *w, uint16_t version);
ocw_result ocw_encode_user_list(ocw_wbuf *w, uint16_t version, const ocw_user_list *m);
ocw_result ocw_encode_set_role(ocw_wbuf *w, uint16_t version, const ocw_set_role *m);
ocw_result ocw_encode_invite_user(ocw_wbuf *w, uint16_t version, const ocw_invite_user *m);
ocw_result ocw_encode_remove_user(ocw_wbuf *w, uint16_t version, const ocw_remove_user *m);
ocw_result ocw_encode_reset_credential(ocw_wbuf *w, uint16_t version, const ocw_reset_credential *m);
ocw_result ocw_encode_credential_reset(ocw_wbuf *w, uint16_t version, const ocw_credential_reset *m);
ocw_result ocw_encode_enable_user(ocw_wbuf *w, uint16_t version, const ocw_enable_user *m);
ocw_result ocw_encode_get_profile(ocw_wbuf *w, uint16_t version, const ocw_get_profile *m);
ocw_result ocw_encode_revoke_session(ocw_wbuf *w, uint16_t version, const ocw_revoke_session *m);
ocw_result ocw_encode_set_email(ocw_wbuf *w, uint16_t version, const ocw_set_email *m);
ocw_result ocw_encode_user_updated(ocw_wbuf *w, uint16_t version, const ocw_user_updated *m);
ocw_result ocw_encode_invite_created(ocw_wbuf *w, uint16_t version, const ocw_invite_created *m);
ocw_result ocw_encode_set_display_name(ocw_wbuf *w, uint16_t version, const ocw_set_display_name *m);
ocw_result ocw_encode_profile_updated(ocw_wbuf *w, uint16_t version, const ocw_profile_updated *m);
ocw_result ocw_encode_search(ocw_wbuf *w, uint16_t version, const ocw_search *m);
ocw_result ocw_encode_search_results(ocw_wbuf *w, uint16_t version, const ocw_search_results *m);
ocw_result ocw_encode_backfill_request(ocw_wbuf *w, uint16_t version, const ocw_backfill_request *m);
ocw_result ocw_encode_history_request(ocw_wbuf *w, uint16_t version, const ocw_history_request *m);
ocw_result ocw_encode_history_around(ocw_wbuf *w, uint16_t version, const ocw_history_around *m);
ocw_result ocw_encode_find_at_time(ocw_wbuf *w, uint16_t version, const ocw_find_at_time *m);
ocw_result ocw_encode_found_at_time(ocw_wbuf *w, uint16_t version, const ocw_found_at_time *m);
ocw_result ocw_encode_backfill_done(ocw_wbuf *w, uint16_t version, const ocw_backfill_done *m);
ocw_result ocw_encode_error(ocw_wbuf *w, uint16_t version, const ocw_error *m);

/* --- Frame decoders ----------------------------------------------------- */
/*
 * Each reads a payload (positioned by ocw_parse_frame) into the out struct.
 * Returns OCW_OK or OCW_E_MALFORMED (payload underflow / trailing-length
 * mismatch). Backfill-request decode copies up to `cap` cursors into `cursors`
 * and reports the wire count in `*out_count` (which may exceed `cap`, meaning
 * the caller's array was too small).
 */
ocw_result ocw_decode_hello(ocw_rbuf *p, ocw_hello *m);
ocw_result ocw_decode_welcome(ocw_rbuf *p, ocw_welcome *m);
ocw_result ocw_decode_reject(ocw_rbuf *p, ocw_reject *m);
ocw_result ocw_decode_auth_challenge(ocw_rbuf *p, ocw_auth_challenge *m);
ocw_result ocw_decode_auth_begin(ocw_rbuf *p, ocw_auth_begin *m);
ocw_result ocw_decode_auth_redirect(ocw_rbuf *p, ocw_auth_redirect *m);
ocw_result ocw_decode_auth_device_begin(ocw_rbuf *p, ocw_auth_device_begin *m);
ocw_result ocw_decode_auth_device(ocw_rbuf *p, ocw_auth_device *m);
ocw_result ocw_decode_auth_device_poll(ocw_rbuf *p, ocw_auth_device_poll *m);
ocw_result ocw_decode_auth_device_token(ocw_rbuf *p, ocw_auth_device_token *m);
ocw_result ocw_decode_auth_continue(ocw_rbuf *p, ocw_auth_continue *m);
ocw_result ocw_decode_auth(ocw_rbuf *p, ocw_auth *m);
ocw_result ocw_decode_auth_ok(ocw_rbuf *p, ocw_auth_ok *m);
ocw_result ocw_decode_workspace_info(ocw_rbuf *p, ocw_workspace_info *m);
ocw_result ocw_decode_workspace_address(ocw_rbuf *p, ocw_workspace_address *m);
ocw_result ocw_decode_server_build(ocw_rbuf *p, ocw_server_build *m);
ocw_result ocw_decode_logout(ocw_rbuf *p, ocw_logout *m);
ocw_result ocw_decode_send(ocw_rbuf *p, ocw_send *m);
ocw_result ocw_decode_send_ack(ocw_rbuf *p, ocw_send_ack *m);
ocw_result ocw_decode_broadcast(ocw_rbuf *p, ocw_broadcast *m);
ocw_result ocw_decode_client_ack(ocw_rbuf *p, ocw_client_ack *m);
ocw_result ocw_decode_read_cursor(ocw_rbuf *p, ocw_read_cursor *m);
ocw_result ocw_decode_edit(ocw_rbuf *p, ocw_edit *m);
ocw_result ocw_decode_delete(ocw_rbuf *p, ocw_delete *m);
ocw_result ocw_decode_msg_edited(ocw_rbuf *p, ocw_msg_edited *m);
ocw_result ocw_decode_msg_deleted(ocw_rbuf *p, ocw_msg_deleted *m);
ocw_result ocw_decode_react(ocw_rbuf *p, ocw_react *m);
ocw_result ocw_decode_reaction_updated(ocw_rbuf *p, ocw_reaction_updated *m);
ocw_result ocw_decode_list_reactions(ocw_rbuf *p, ocw_list_reactions *m);
ocw_result ocw_decode_pin(ocw_rbuf *p, ocw_pin *m);
ocw_result ocw_encode_move_message(ocw_wbuf *w, uint16_t version, const ocw_move_message *m);
ocw_result ocw_decode_move_message(ocw_rbuf *p, ocw_move_message *m);
ocw_result ocw_encode_message_moved(ocw_wbuf *w, uint16_t version, const ocw_message_moved *m);
ocw_result ocw_decode_message_moved(ocw_rbuf *p, ocw_message_moved *m);
ocw_result ocw_decode_pin_updated(ocw_rbuf *p, ocw_pin_updated *m);
ocw_result ocw_decode_unfurl(ocw_rbuf *p, ocw_unfurl *m);
ocw_result ocw_decode_forward(ocw_rbuf *p, ocw_forward *m);
ocw_result ocw_decode_action(ocw_rbuf *p, ocw_action *m);
ocw_result ocw_decode_post_poll(ocw_rbuf *p, ocw_post_poll *m);
ocw_result ocw_decode_vote(ocw_rbuf *p, ocw_vote *m);
ocw_result ocw_decode_poll(ocw_rbuf *p, ocw_poll_msg *m);
ocw_result ocw_decode_list_poll_voters(ocw_rbuf *p, ocw_list_poll_voters *m);
ocw_result ocw_decode_edit_poll(ocw_rbuf *p, ocw_edit_poll *m);
ocw_result ocw_decode_todo_add(ocw_rbuf *p, ocw_todo_add *m);
ocw_result ocw_decode_todo_mark(ocw_rbuf *p, ocw_todo_mark *m);
ocw_result ocw_decode_todo_rename(ocw_rbuf *p, ocw_todo_rename *m);
ocw_result ocw_decode_todo(ocw_rbuf *p, ocw_todo_msg *m);
/* Fills up to `cap` entries; *out_count is how many the frame said. */
ocw_result ocw_decode_poll_voters(ocw_rbuf *p, ocw_poll_voter *voters, uint16_t cap,
                                uint16_t *out_count, uint64_t *out_message_id);
ocw_result ocw_decode_summarize(ocw_rbuf *p, ocw_summarize *m);
ocw_result ocw_decode_summary(ocw_rbuf *p, ocw_summary *m);
ocw_result ocw_decode_summary_queued(ocw_rbuf *p, ocw_summary_queued *m);
ocw_result ocw_decode_summary_req(ocw_rbuf *p, ocw_summary_req *m);
ocw_result ocw_decode_summary_ready(ocw_rbuf *p, ocw_summary_ready *m);
ocw_result ocw_decode_summary_open(ocw_rbuf *p, ocw_summary_open *m);
ocw_result ocw_decode_summary_dismiss(ocw_rbuf *p, ocw_summary_dismiss *m);
ocw_result ocw_decode_attach_media_set(ocw_rbuf *p, ocw_attach_media_set *m);
ocw_result ocw_decode_attach_media_ok(ocw_rbuf *p, ocw_attach_media_ok *m);
ocw_result ocw_decode_list_pins(ocw_rbuf *p, ocw_list_pins *m);
ocw_result ocw_decode_pinned_msg(ocw_rbuf *p, ocw_pinned_msg *m);
ocw_result ocw_decode_pins(ocw_rbuf *p, ocw_pins *m);
ocw_result ocw_decode_list_members(ocw_rbuf *p, ocw_list_members *m);
ocw_result ocw_decode_member_entry(ocw_rbuf *p, ocw_member_entry *m);
ocw_result ocw_decode_members(ocw_rbuf *p, ocw_members *m);
ocw_result ocw_decode_list_files(ocw_rbuf *p, ocw_list_files *m);
ocw_result ocw_decode_set_file_folder(ocw_rbuf *p, ocw_set_file_folder *m);
ocw_result ocw_decode_file_folder_item(ocw_rbuf *p, ocw_file_folder_item *m);
/* At most `cap` entries into `out`, their count in `*n`; a frame with more is malformed. */
ocw_result ocw_decode_file_folders(ocw_rbuf *p, ocw_file_folder_entry *out, uint16_t cap, uint16_t *n);
/* The same, with the files in Starred: `starred` holds `scap`. */
ocw_result ocw_decode_file_folders_starred(ocw_rbuf *p, ocw_file_folder_entry *out, uint16_t cap, uint16_t *n,
                                           uint64_t *starred, uint16_t scap, uint16_t *n_starred);
ocw_result ocw_decode_list_channel_feeds(ocw_rbuf *p, ocw_list_channel_feeds *m);
ocw_result ocw_decode_set_channel_feed(ocw_rbuf *p, ocw_set_channel_feed *m);
/* At most `cap` entries into `out` (their slices point into the frame); a
 * frame with more than OCW_MAX_CHANNEL_FEEDS, or than `cap`, is malformed. */
ocw_result ocw_decode_channel_feeds(ocw_rbuf *p, uint64_t *channel_id, ocw_channel_feed_entry *out, uint16_t cap, uint16_t *n);
ocw_result ocw_decode_file_access(ocw_rbuf *p, ocw_file_access *m);
ocw_result ocw_decode_invitee_joined(ocw_rbuf *p, ocw_invitee_joined *m);
ocw_result ocw_decode_file_access_info(ocw_rbuf *p, ocw_file_access_info *m);
ocw_result ocw_decode_file_entry(ocw_rbuf *p, ocw_file_entry *m);
ocw_result ocw_decode_files(ocw_rbuf *p, ocw_files *m);
ocw_result ocw_decode_reactions(ocw_rbuf *p, ocw_reaction_entry *entries, uint16_t cap, uint16_t *out_count, uint64_t *out_message_id);
ocw_result ocw_decode_send_reply(ocw_rbuf *p, ocw_send_reply *m);
ocw_result ocw_decode_thread_reply(ocw_rbuf *p, ocw_thread_reply *m);
ocw_result ocw_decode_list_thread(ocw_rbuf *p, ocw_list_thread *m);
ocw_result ocw_decode_thread(ocw_rbuf *p, ocw_thread *m);
ocw_result ocw_decode_thread_meta(ocw_rbuf *p, ocw_thread_meta *m);
ocw_result ocw_decode_create_search_channel(ocw_rbuf *p, ocw_create_search_channel *m);
ocw_result ocw_decode_set_search_query(ocw_rbuf *p, ocw_set_search_query *m);
ocw_result ocw_decode_search_channel_info(ocw_rbuf *p, ocw_search_channel_info *m);
ocw_result ocw_decode_create_channel(ocw_rbuf *p, ocw_create_channel *m);
ocw_result ocw_decode_update_channel(ocw_rbuf *p, ocw_update_channel *m);
ocw_result ocw_decode_save_item(ocw_rbuf *p, ocw_save_item *m);
ocw_result ocw_decode_saved_updated(ocw_rbuf *p, ocw_saved_updated *m);
ocw_result ocw_decode_saved_msg(ocw_rbuf *p, ocw_saved_msg *m);
ocw_result ocw_decode_saved(ocw_rbuf *p, ocw_saved *m);
ocw_result ocw_decode_set_collapsed(ocw_rbuf *p, ocw_set_collapsed *m);   /* both frames */
ocw_result ocw_decode_activity_entry(ocw_rbuf *p, ocw_activity_entry *m);
ocw_result ocw_decode_activity(ocw_rbuf *p, ocw_activity *m);
ocw_result ocw_decode_channel_info(ocw_rbuf *p, ocw_channel_info *m);
ocw_result ocw_decode_mention_unresolved(ocw_rbuf *p, ocw_mention_unresolved *m);
ocw_result ocw_decode_list_channels(ocw_rbuf *p);
ocw_result ocw_decode_channel_list(ocw_rbuf *p, ocw_channel_list_entry *entries, uint16_t cap, uint16_t *out_count);
ocw_result ocw_decode_join_channel(ocw_rbuf *p, ocw_channel_ref *m);
ocw_result ocw_decode_leave_channel(ocw_rbuf *p, ocw_channel_ref *m);
ocw_result ocw_decode_channel_visited(ocw_rbuf *p, ocw_channel_ref *m);
ocw_result ocw_decode_get_message_versions(ocw_rbuf *p, ocw_get_message_versions *m);
/* Up to `cap` versions into `out` (their bodies point into the frame); more is malformed. */
ocw_result ocw_decode_message_versions(ocw_rbuf *p, ocw_message_versions *m, ocw_message_version *out, uint16_t cap);
ocw_result ocw_decode_set_reminder(ocw_rbuf *p, ocw_set_reminder *m);
/* Up to `cap` entries into `out` (text pointing into the frame); more is malformed. */
ocw_result ocw_decode_reminders(ocw_rbuf *p, ocw_reminder_entry *out, uint16_t cap, uint16_t *count);
ocw_result ocw_decode_list_deleted_files(ocw_rbuf *p);
ocw_result ocw_decode_deleted_files(ocw_rbuf *p, ocw_deleted_file *out, uint16_t cap, uint16_t *count);
ocw_result ocw_decode_restore_file(ocw_rbuf *p, ocw_restore_file *m);
ocw_result ocw_decode_set_linkifier(ocw_rbuf *p, ocw_set_linkifier *m);
ocw_result ocw_decode_linkifiers(ocw_rbuf *p, ocw_linkifier_entry *out, uint16_t cap, uint16_t *count);
ocw_result ocw_decode_invite_to_channel(ocw_rbuf *p, ocw_channel_member_op *m);
ocw_result ocw_decode_remove_from_channel(ocw_rbuf *p, ocw_channel_member_op *m);
ocw_result ocw_decode_open_dm(ocw_rbuf *p, ocw_open_dm *m);
ocw_result ocw_decode_create_webhook(ocw_rbuf *p, ocw_create_webhook *m);
ocw_result ocw_decode_webhook_info(ocw_rbuf *p, ocw_webhook_info *m);
ocw_result ocw_decode_set_webhook_state(ocw_rbuf *p, ocw_set_webhook_state *m);
ocw_result ocw_decode_rotate_webhook(ocw_rbuf *p, ocw_rotate_webhook *m);
ocw_result ocw_decode_set_status(ocw_rbuf *p, ocw_set_status *m);
ocw_result ocw_decode_set_profile(ocw_rbuf *p, ocw_set_profile *m);
ocw_result ocw_decode_profile_info(ocw_rbuf *p, ocw_profile_info *m);
ocw_result ocw_decode_set_mute(ocw_rbuf *p, ocw_set_mute *m);
ocw_result ocw_decode_set_read_cursor(ocw_rbuf *p, ocw_set_read_cursor *m);
ocw_result ocw_decode_invite_list(ocw_rbuf *p, ocw_invite_entry *entries, uint16_t cap, uint16_t *out_count);
ocw_result ocw_decode_revoke_invite(ocw_rbuf *p, ocw_revoke_invite *m);
ocw_result ocw_decode_invite_revoked(ocw_rbuf *p, ocw_revoke_invite *m);
ocw_result ocw_decode_list_webhooks(ocw_rbuf *p, ocw_list_webhooks *m);
ocw_result ocw_decode_webhook_list(ocw_rbuf *p, ocw_webhook_list_entry *entries, uint16_t cap, uint16_t *out_count);
ocw_result ocw_decode_delete_webhook(ocw_rbuf *p, ocw_delete_webhook *m);
ocw_result ocw_decode_webhook_deleted(ocw_rbuf *p, ocw_webhook_deleted *m);
ocw_result ocw_decode_set_presence(ocw_rbuf *p, ocw_set_presence *m);
ocw_result ocw_decode_presence_update(ocw_rbuf *p, ocw_presence_update *m);
ocw_result ocw_decode_typing(ocw_rbuf *p, ocw_typing *m);
ocw_result ocw_decode_typing_update(ocw_rbuf *p, ocw_typing_update *m);
ocw_result ocw_decode_set_notify_pref(ocw_rbuf *p, ocw_set_notify_pref *m);
ocw_result ocw_decode_set_tz_offset(ocw_rbuf *p, ocw_set_tz_offset *m);
ocw_result ocw_decode_set_snooze(ocw_rbuf *p, ocw_set_snooze *m);
ocw_result ocw_decode_snooze(ocw_rbuf *p, ocw_snooze *m);
/* `days` must have room for OCW_SCHEDULE_DAYS entries; `m->days` points at it. */
ocw_result ocw_decode_schedule(ocw_rbuf *p, ocw_schedule *m, ocw_schedule_day *days);
ocw_result ocw_decode_set_keywords(ocw_rbuf *p, ocw_slice *terms, uint8_t cap, uint8_t *out_n);
ocw_result ocw_decode_set_priority(ocw_rbuf *p, uint64_t *people, uint8_t cap, uint8_t *out_n);
ocw_result ocw_decode_alert_prefs(ocw_rbuf *p, ocw_slice *terms, uint8_t tcap, uint8_t *out_nt,
                                uint64_t *people, uint8_t pcap, uint8_t *out_np);
ocw_result ocw_decode_list_threads(ocw_rbuf *p, ocw_list_threads *m);
ocw_result ocw_decode_thread_summary(ocw_rbuf *p, ocw_thread_summary *m);
ocw_result ocw_decode_threads(ocw_rbuf *p, ocw_threads *m);
ocw_result ocw_decode_set_thread_follow(ocw_rbuf *p, ocw_set_thread_follow *m);
ocw_result ocw_decode_set_channel_thread_follow(ocw_rbuf *p, ocw_set_channel_thread_follow *m);
ocw_result ocw_decode_mark_thread_read(ocw_rbuf *p, ocw_mark_thread_read *m);
ocw_result ocw_decode_register_device_token(ocw_rbuf *p, ocw_register_device_token *m);
ocw_result ocw_decode_unregister_device_token(ocw_rbuf *p, ocw_slice *token);
ocw_result ocw_decode_device_token_ack(ocw_rbuf *p, ocw_device_token_ack *m);
ocw_result ocw_decode_list_notify_prefs(ocw_rbuf *p);
ocw_result ocw_decode_notify_prefs(ocw_rbuf *p, ocw_notify_pref_entry *entries, uint16_t cap,
                                 uint16_t *out_count, uint8_t *out_default);
ocw_result ocw_decode_schedule_message(ocw_rbuf *p, ocw_schedule_message *m);
ocw_result ocw_decode_cancel_scheduled(ocw_rbuf *p, ocw_cancel_scheduled *m);
ocw_result ocw_decode_update_scheduled(ocw_rbuf *p, ocw_update_scheduled *m);
ocw_result ocw_decode_scheduled(ocw_rbuf *p, ocw_scheduled *m);
ocw_result ocw_decode_scheduled_list(ocw_rbuf *p, ocw_scheduled_list *m);
ocw_result ocw_decode_set_draft(ocw_rbuf *p, ocw_set_draft *m);
ocw_result ocw_decode_draft(ocw_rbuf *p, ocw_draft *m);
ocw_result ocw_decode_drafts(ocw_rbuf *p, ocw_drafts *m);
ocw_result ocw_decode_set_client_setting(ocw_rbuf *p, ocw_set_client_setting *m);
ocw_result ocw_decode_list_client_settings(ocw_rbuf *p, ocw_list_client_settings *m);
/* CLIENT_SETTINGS decodes the entries into a caller buffer; client_type stays a
 * view into the frame. */
ocw_result ocw_decode_client_settings(ocw_rbuf *p, ocw_client_settings *m,
                                    ocw_client_setting_entry *entries, uint16_t cap);
/* The call frames decode their lists into caller buffers of `cap` entries; a
 * longer list is malformed rather than clamped, since a roster or a key list cut
 * short would be a wrong one. */
ocw_result ocw_decode_call_start(ocw_rbuf *p, ocw_call_start *m, uint64_t *invite, uint16_t cap);
ocw_result ocw_decode_call_join(ocw_rbuf *p, ocw_call_join *m);
ocw_result ocw_decode_call_subject(ocw_rbuf *p, ocw_call_subject *m);
ocw_result ocw_decode_call_history(ocw_rbuf *p, ocw_call_history *m);
ocw_result ocw_decode_call_record(ocw_rbuf *p, ocw_call_record *m);
ocw_result ocw_decode_call_history_page(ocw_rbuf *p, ocw_call_history_page *m, ocw_call_hist_entry *entries, uint16_t cap);
ocw_result ocw_decode_call_detail(ocw_rbuf *p, ocw_call_detail *m);
/* Each array OCW_CALL_PAGE_* long; more is malformed. */
ocw_result ocw_decode_call_page(ocw_rbuf *p, ocw_call_page *m, ocw_call_stay *stays, ocw_call_invitee *invitees,
                              ocw_call_event *events, ocw_call_recording *recordings, ocw_call_tline *lines);
ocw_result ocw_decode_call_delete(ocw_rbuf *p, ocw_call_delete *m);
ocw_result ocw_decode_call_leave(ocw_rbuf *p, ocw_call_leave *m);
ocw_result ocw_decode_call_joined(ocw_rbuf *p, ocw_call_joined *m, ocw_call_part *parts, uint16_t cap);
ocw_result ocw_decode_call_roster(ocw_rbuf *p, ocw_call_roster *m, ocw_call_part *parts, uint16_t cap);
ocw_result ocw_decode_call_invite(ocw_rbuf *p, ocw_call_invite *m, uint64_t *users, uint16_t cap);
ocw_result ocw_decode_call_decline(ocw_rbuf *p, ocw_call_decline *m);
ocw_result ocw_decode_call_end(ocw_rbuf *p, ocw_call_end *m);
ocw_result ocw_decode_call_state(ocw_rbuf *p, ocw_call_state *m, uint64_t *parts, uint16_t pcap,
                               uint64_t *invited, uint16_t icap);
ocw_result ocw_decode_call_key(ocw_rbuf *p, ocw_call_key *m, ocw_call_key_entry *entries, uint16_t cap);
ocw_result ocw_decode_call_key_for(ocw_rbuf *p, ocw_call_key_for *m);
ocw_result ocw_decode_pdm_open(ocw_rbuf *p, ocw_pdm_open *m);
ocw_result ocw_decode_pdm_opened(ocw_rbuf *p, ocw_pdm_opened *m);
ocw_result ocw_decode_pdm_invite(ocw_rbuf *p, ocw_pdm_invite *m);
ocw_result ocw_decode_pdm_hs(ocw_rbuf *p, ocw_pdm_hs *m);
ocw_result ocw_decode_pdm_msg(ocw_rbuf *p, ocw_pdm_msg *m);
ocw_result ocw_decode_pdm_end(ocw_rbuf *p, ocw_pdm_end *m);
ocw_result ocw_decode_call_share(ocw_rbuf *p, ocw_call_share *m);
ocw_result ocw_decode_call_media_up(ocw_rbuf *p, ocw_call_media_pkt *m);
ocw_result ocw_decode_call_media_down(ocw_rbuf *p, ocw_call_media_pkt *m);
ocw_result ocw_decode_call_camera(ocw_rbuf *p, ocw_call_camera *m);
/* `users` has room for `cap`; more is malformed. */
ocw_result ocw_decode_call_video_sub(ocw_rbuf *p, ocw_call_video_sub *m, uint64_t *users, uint16_t cap);
ocw_result ocw_decode_call_share_sub(ocw_rbuf *p, ocw_call_share_sub *m);
ocw_result ocw_decode_call_transcribe(ocw_rbuf *p, ocw_call_transcribe *m);
ocw_result ocw_decode_call_transcription(ocw_rbuf *p, ocw_call_transcription *m, uint64_t *consent, uint16_t cap);
ocw_result ocw_decode_upload_begin(ocw_rbuf *p, ocw_upload_begin *m);
ocw_result ocw_decode_upload_ready(ocw_rbuf *p, ocw_upload_ready *m);
ocw_result ocw_decode_upload_chunk(ocw_rbuf *p, ocw_upload_chunk *m);
ocw_result ocw_decode_upload_ack(ocw_rbuf *p, ocw_upload_ack *m);
ocw_result ocw_decode_upload_end(ocw_rbuf *p, ocw_upload_end *m);
ocw_result ocw_decode_upload_ok(ocw_rbuf *p, ocw_upload_ok *m);
ocw_result ocw_decode_tts_info(ocw_rbuf *p, ocw_tts_info *m);
ocw_result ocw_decode_audio_get(ocw_rbuf *p, ocw_audio_get *m);
ocw_result ocw_decode_audio_info(ocw_rbuf *p, ocw_audio_info *m);
ocw_result ocw_decode_audio_chunk(ocw_rbuf *p, ocw_audio_chunk *m);
ocw_result ocw_decode_audio_end(ocw_rbuf *p, ocw_audio_end *m);
ocw_result ocw_decode_export_get(ocw_rbuf *p, ocw_export_get *m);
ocw_result ocw_decode_preview_begin(ocw_rbuf *p, ocw_preview_begin *m);
ocw_result ocw_decode_preview_info(ocw_rbuf *p, ocw_preview_info *m);
ocw_result ocw_decode_preview_page(ocw_rbuf *p, ocw_preview_page *m);
ocw_result ocw_decode_preview_page_info(ocw_rbuf *p, ocw_preview_page_info *m);
ocw_result ocw_decode_preview_chunk(ocw_rbuf *p, ocw_preview_chunk *m);
ocw_result ocw_decode_preview_end(ocw_rbuf *p, ocw_preview_end *m);
ocw_result ocw_decode_create_agent(ocw_rbuf *p, ocw_create_agent *m);
ocw_result ocw_decode_agent_token(ocw_rbuf *p, ocw_agent_token *m);
ocw_result ocw_decode_remove_agent(ocw_rbuf *p, ocw_remove_agent *m);
ocw_result ocw_decode_mint_agent_token(ocw_rbuf *p, ocw_mint_agent_token *m);
ocw_result ocw_decode_list_agent_tokens(ocw_rbuf *p, ocw_list_agent_tokens *m);
/* Entries past `cap` are read and dropped; *out_count is the frame's count. */
ocw_result ocw_decode_agent_token_list(ocw_rbuf *p, uint64_t *agent_id, ocw_agent_token_entry *entries, uint16_t cap,
                                     uint16_t *out_count);
ocw_result ocw_decode_revoke_agent_token(ocw_rbuf *p, ocw_revoke_agent_token *m);
ocw_result ocw_decode_connection_code(ocw_rbuf *p, ocw_connection_code *m);
ocw_result ocw_decode_connection_request(ocw_rbuf *p, ocw_connection_request *m);
ocw_result ocw_decode_connection_decide(ocw_rbuf *p, ocw_connection_decide *m);
ocw_result ocw_decode_connection_decided(ocw_rbuf *p, ocw_connection_decided *m);
ocw_result ocw_decode_list_connections(ocw_rbuf *p, ocw_list_connections *m);
/* Entries past `cap` are read and dropped; *out_count is the frame's count. */
ocw_result ocw_decode_connection_list(ocw_rbuf *p, uint8_t *all, ocw_connection_entry *entries, uint16_t cap,
                                    uint16_t *out_count);
ocw_result ocw_decode_revoke_connection(ocw_rbuf *p, ocw_revoke_connection *m);
/* More than OCW_OUTWH_MAX_CHANNELS channels is MALFORMED. */
ocw_result ocw_decode_create_outgoing_webhook(ocw_rbuf *p, ocw_create_outgoing_webhook *m);
/* A piece past `total`, or a total over OCW_APP_PACKAGE_MAX, is MALFORMED. */
ocw_result ocw_decode_app_upload(ocw_rbuf *p, ocw_app_upload *m);
ocw_result ocw_decode_app_info(ocw_rbuf *p, ocw_app_info *m);
ocw_result ocw_decode_apps_end(ocw_rbuf *p, ocw_apps_end *m);
ocw_result ocw_decode_decide_app(ocw_rbuf *p, ocw_decide_app *m);
ocw_result ocw_decode_uninstall_app(ocw_rbuf *p, ocw_uninstall_app *m);
ocw_result ocw_decode_app_secrets(ocw_rbuf *p, ocw_app_secrets *m);
ocw_result ocw_decode_set_app_runtime(ocw_rbuf *p, ocw_set_app_runtime *m);
ocw_result ocw_decode_app_delegate(ocw_rbuf *p, ocw_app_delegate *m);
/* Up to `cap` entries into `entries`; the count sent in *out_count. */
ocw_result ocw_decode_app_delegates(ocw_rbuf *p, ocw_app_delegate_entry *entries, uint16_t cap, uint16_t *out_count);
ocw_result ocw_decode_app_refused(ocw_rbuf *p, ocw_app_refused *m);
ocw_result ocw_decode_app_code(ocw_rbuf *p, ocw_app_code *m);
ocw_result ocw_decode_app_code_info(ocw_rbuf *p, ocw_app_code_info *m);
ocw_result ocw_decode_ephemeral(ocw_rbuf *p, ocw_ephemeral *m);
ocw_result ocw_decode_app_commands_get(ocw_rbuf *p, ocw_app_commands_get *m);
/* Up to `cap` entries into `entries`; `*channel_id` and `*out_count` the frame's. */
ocw_result ocw_decode_app_commands(ocw_rbuf *p, uint64_t *channel_id, ocw_app_command_entry *entries, uint16_t cap, uint16_t *out_count);
ocw_result ocw_decode_app_run(ocw_rbuf *p, ocw_app_run *m);
ocw_result ocw_decode_message_blocks(ocw_rbuf *p, ocw_message_blocks *m);
ocw_result ocw_decode_app_action(ocw_rbuf *p, ocw_app_action *m);
ocw_result ocw_decode_app_view(ocw_rbuf *p, ocw_app_view *m);
ocw_result ocw_decode_app_view_submit(ocw_rbuf *p, ocw_app_view_submit *m);
ocw_result ocw_decode_app_home_get(ocw_rbuf *p, ocw_app_home_get *m);
ocw_result ocw_decode_set_app_secret(ocw_rbuf *p, ocw_set_app_secret *m);
ocw_result ocw_decode_rotate_app_hook(ocw_rbuf *p, ocw_rotate_app_hook *m);
ocw_result ocw_decode_rotate_app_client_secret(ocw_rbuf *p, ocw_rotate_app_client_secret *m);
ocw_result ocw_decode_app_options_get(ocw_rbuf *p, ocw_app_options_get *m);
ocw_result ocw_decode_app_options(ocw_rbuf *p, ocw_app_options *m);
ocw_result ocw_decode_app_hook(ocw_rbuf *p, ocw_app_hook *m);
ocw_result ocw_decode_app_links_get(ocw_rbuf *p, ocw_app_links_get *m);
/* Up to `cap` entries into `entries`; the count sent in `out_count` and `*all`. */
ocw_result ocw_decode_app_links(ocw_rbuf *p, uint8_t *all, ocw_app_link_entry *entries, uint16_t cap, uint16_t *out_count);
ocw_result ocw_decode_app_link_revoke(ocw_rbuf *p, ocw_app_link_revoke *m);
ocw_result ocw_decode_app_grants_get(ocw_rbuf *p);
/* Up to `cap` of the entries into `entries`; `*out_count` how many the frame holds. */
ocw_result ocw_decode_app_grants(ocw_rbuf *p, ocw_app_grant_entry *entries, uint16_t cap, uint16_t *out_count);
ocw_result ocw_decode_app_grant_revoke(ocw_rbuf *p, ocw_app_grant_revoke *m);
ocw_result ocw_decode_outgoing_webhook_secret(ocw_rbuf *p, ocw_outgoing_webhook_secret *m);
ocw_result ocw_decode_release_notes_get(ocw_rbuf *p, ocw_release_notes_get *m);
ocw_result ocw_decode_sync(ocw_rbuf *p, ocw_sync *m);   /* SYNC and SYNC_DONE alike */
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
ocw_result ocw_decode_clock_advance_harness(ocw_rbuf *p, ocw_clock_advance_harness *m);
/* CLOCK_ADVANCE_DONE: its token, as SYNC_DONE's (ocw_decode_sync). */
#endif
ocw_result ocw_decode_release_notes(ocw_rbuf *p, ocw_release_notes *m);
/* Entries past `cap` are read and dropped; *out_count is the frame's count. */
ocw_result ocw_decode_outgoing_webhook_list(ocw_rbuf *p, ocw_outgoing_webhook_entry *entries, uint16_t cap,
                                          uint16_t *out_count);
ocw_result ocw_decode_set_outgoing_webhook(ocw_rbuf *p, ocw_set_outgoing_webhook *m);
ocw_result ocw_decode_delete_outgoing_webhook(ocw_rbuf *p, ocw_delete_outgoing_webhook *m);
ocw_result ocw_decode_export_info(ocw_rbuf *p, ocw_export_info *m);
ocw_result ocw_decode_export_chunk(ocw_rbuf *p, ocw_export_chunk *m);
ocw_result ocw_decode_export_end(ocw_rbuf *p, ocw_export_end *m);
ocw_result ocw_decode_capabilities(ocw_rbuf *p, ocw_capabilities *m);
ocw_result ocw_decode_workspace_settings(ocw_rbuf *p, ocw_workspace_settings *m);
ocw_result ocw_decode_read_receipts(ocw_rbuf *p, ocw_read_receipts *m);
ocw_result ocw_decode_voice_preview_get(ocw_rbuf *p, ocw_voice_preview_get *m);
ocw_result ocw_decode_stt_info(ocw_rbuf *p, ocw_stt_info *m);
ocw_result ocw_decode_stt_begin(ocw_rbuf *p, ocw_stt_begin *m);
ocw_result ocw_decode_stt_chunk(ocw_rbuf *p, ocw_stt_chunk *m);
ocw_result ocw_decode_stt_end(ocw_rbuf *p, ocw_stt_end *m);
ocw_result ocw_decode_stt_text(ocw_rbuf *p, ocw_stt_text *m);
ocw_result ocw_decode_download_begin(ocw_rbuf *p, ocw_download_begin *m);
ocw_result ocw_decode_download_info(ocw_rbuf *p, ocw_download_info *m);
ocw_result ocw_decode_download_chunk(ocw_rbuf *p, ocw_download_chunk *m);
ocw_result ocw_decode_download_end(ocw_rbuf *p, ocw_download_end *m);
ocw_result ocw_decode_transfer_cancel(ocw_rbuf *p, ocw_transfer_cancel *m);
ocw_result ocw_decode_list_users(ocw_rbuf *p);
ocw_result ocw_decode_user_list(ocw_rbuf *p, ocw_user_list_entry *entries, uint16_t cap, uint16_t *out_count);
ocw_result ocw_decode_set_role(ocw_rbuf *p, ocw_set_role *m);
ocw_result ocw_decode_invite_user(ocw_rbuf *p, ocw_invite_user *m);
ocw_result ocw_decode_remove_user(ocw_rbuf *p, ocw_remove_user *m);
ocw_result ocw_decode_reset_credential(ocw_rbuf *p, ocw_reset_credential *m);
ocw_result ocw_decode_credential_reset(ocw_rbuf *p, ocw_credential_reset *m);
ocw_result ocw_decode_enable_user(ocw_rbuf *p, ocw_enable_user *m);
ocw_result ocw_decode_get_profile(ocw_rbuf *p, ocw_get_profile *m);
ocw_result ocw_decode_revoke_session(ocw_rbuf *p, ocw_revoke_session *m);
ocw_result ocw_decode_set_email(ocw_rbuf *p, ocw_set_email *m);
ocw_result ocw_decode_user_updated(ocw_rbuf *p, ocw_user_updated *m);
ocw_result ocw_decode_invite_created(ocw_rbuf *p, ocw_invite_created *m);
ocw_result ocw_decode_set_display_name(ocw_rbuf *p, ocw_set_display_name *m);
ocw_result ocw_decode_profile_updated(ocw_rbuf *p, ocw_profile_updated *m);
ocw_result ocw_decode_search(ocw_rbuf *p, ocw_search *m);
ocw_result ocw_decode_search_results(ocw_rbuf *p, ocw_search_result_entry *entries, uint16_t cap, uint16_t *out_count, uint8_t *out_truncated);
ocw_result ocw_decode_history_request(ocw_rbuf *p, ocw_history_request *m);
ocw_result ocw_decode_history_around(ocw_rbuf *p, ocw_history_around *m);
ocw_result ocw_decode_find_at_time(ocw_rbuf *p, ocw_find_at_time *m);
ocw_result ocw_decode_found_at_time(ocw_rbuf *p, ocw_found_at_time *m);
ocw_result ocw_decode_backfill_request(ocw_rbuf *p, ocw_cursor *cursors, uint16_t cap, uint16_t *out_count);
ocw_result ocw_decode_backfill_done(ocw_rbuf *p, ocw_backfill_done *m);
ocw_result ocw_decode_error(ocw_rbuf *p, ocw_error *m);

/* --- Inner credential codec (AUTH.md §2; PROTOCOL.md §4.2) --------------- */
/* A local credential is `str username` followed by `str password`, as the
 * daemon's sign-in pages hand it to the writer (an AUTH frame never carries
 * one, AUTH.md §8.10). These pack/parse that payload, kept here so every side
 * shares one definition of the format. Encode writes
 * into `w` (whose bytes then become the credential slice); parse reads a
 * credential slice, rejecting trailing garbage with OCW_E_MALFORMED. */
ocw_result ocw_encode_local_credential(ocw_wbuf *w, ocw_slice username, ocw_slice password);
ocw_result ocw_parse_local_credential(ocw_slice credential, ocw_slice *username, ocw_slice *password);

#endif /* OCW_PROTOCOL_H */
