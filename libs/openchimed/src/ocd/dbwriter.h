/*
 * OpenChime DB-writer thread (ARCH-5) + the write-job queue.
 *
 * The single SQLite write connection is owned by one dedicated thread; the
 * network event loop never touches the database. The net thread submits jobs
 * (AUTH, SEND) via ocd_dbwriter_submit and is woken to collect results by an
 * eventfd it polls in epoll (ARCH-22) — keeping all socket I/O on the net
 * thread and all DB writes on this one. On startup the writer opens the
 * database in WAL mode and applies migrations (ARCH-27).
 */

#ifndef OCD_DBWRITER_H
#define OCD_DBWRITER_H

/* What an address for mail is of (mail_addresses.kind), and a file that came in one. */
enum { OCD_MAIL_KIND_CHANNEL = 0, OCD_MAIL_KIND_PERSON, OCD_MAIL_KIND_REPLY };
typedef struct ocd_mail_file { char *key, *name, *mime; uint64_t size; uint8_t sha256[32]; } ocd_mail_file;

/* An outbox row's state (EMAIL.md §4). */
enum { OCD_EMAIL_STATE_WAITING = 0, OCD_EMAIL_STATE_SENT, OCD_EMAIL_STATE_REFUSED, OCD_EMAIL_STATE_LATE };

/* A member's history floor (SCHEMA.md, channel_members.history_from_id):
 * someone added to a DM "from now" reads nothing before the message that was
 * newest when they were added. SQL that is true when message `M` is above
 * user `U`'s floor in its conversation; every read path that leaves out what a
 * block withheld from the reader uses it beside that, with the same `U` and
 * `M` (both SQL text: a parameter like "?1", a column like "m.id"). */
#define OCD_SQL_ABOVE_FLOOR(U, M) \
    " (" M " > (SELECT COALESCE(MAX(hf.history_from_id), 0) FROM channel_members hf" \
    "          JOIN messages hm ON hm.channel_id = hf.channel_id WHERE hm.id = " M " AND hf.user_id = " U ")) "

#include "ocd/sum_worker.h"   /* summaries: the worker's batch and answer (ARCH-116) */
#include <stddef.h>
#include <stdint.h>

#include "ocw/protocol.h"   /* OCW_SESSION_TOKEN_LEN, OC_AUTH_*, OCW_ROLE_* */

/* At most this many URLs of a message are unfurled and stored (ARCH-105). */
#define OCD_UNFURL_MAX_URLS 3
#include "ocd/totp.h"       /* the sealed length of an outgoing webhook's secret */
#include "ocd/scim.h"       /* SCIM provisioning's requests (AUTH.md §8.14) */

#define OCD_IDEM_LEN 16

/* The stub AUTH auto-provisions this one shared channel and joins every user to
 * it, so the SEND/BROADCAST path has somewhere to deliver. Real channel
 * create/join is a later feature. */
#define OCD_DEFAULT_CHANNEL 1

/* ARCH-104's participation predicate, written ONCE. Three callers ask "is this
 * user in this thread" — the push audience (REQ-061), the cross-channel thread
 * list (REQ-062), and the per-recipient byte on THREAD_REPLY — and ARCH-104
 * requires that they cannot disagree, because a view that lists a thread while
 * the notification skips it is two answers to one question.
 *
 * Participation is DERIVED, never stored: you are in a thread if you wrote its
 * root or a live reply to it. `thread_follows` carries only overrides — state 1
 * an explicit follow of one you never wrote in, state 0 an explicit unfollow --
 * and `notification_prefs.follow_threads` follows every thread in a
 * conversation at once (REQ-282).
 * The UNFOLLOW is an outer guard rather than an arm of the OR, because it
 * OUTRANKS having replied: that is the whole meaning of "turn off replies", and
 * it is the rule a plain OR silently loses.
 *
 * A deleted reply does not keep you in a thread. Deriving rather than storing is
 * what makes that answerable at all (ARCH-104's own argument for the shape), and
 * the two hand-written copies this replaces disagreed about it — the list
 * excluded deleted replies and the push audience did not.
 *
 * `usr` and `root` are SQL expressions, so a caller substitutes its own column
 * or bind parameter. Both are used more than once; neither may have side
 * effects. */
#define OCD_THREAD_PARTICIPANT_SQL(usr, root)                                    \
    "( NOT EXISTS(SELECT 1 FROM thread_follows tfx "                            \
    "              WHERE tfx.user_id = " usr " AND tfx.root_id = " root " "     \
    "                AND tfx.state = 0) "                                       \
    "  AND ( EXISTS(SELECT 1 FROM messages rmx "                                \
    "                WHERE rmx.id = " root " AND rmx.author_id = " usr ") "     \
    "     OR EXISTS(SELECT 1 FROM messages rpx "                                \
    "                WHERE rpx.parent_id = " root " AND rpx.author_id = " usr " " \
    "                  AND rpx.deleted_at_ms IS NULL) "                         \
    "     OR EXISTS(SELECT 1 FROM thread_follows tfy "                          \
    "                WHERE tfy.user_id = " usr " AND tfy.root_id = " root " "   \
    "                  AND tfy.state = 1) "                                     \
    /* Every thread in the conversation, followed (REQ-282): the per-thread     \
     * unfollow above still outranks it for its thread, and mute, which the    \
     * decision weighs, outranks both. */                                      \
    "     OR EXISTS(SELECT 1 FROM messages rcx "                                \
    "                JOIN notification_prefs npx "                              \
    "                  ON npx.channel_id = rcx.channel_id AND npx.user_id = " usr " " \
    "                WHERE rcx.id = " root " AND npx.follow_threads = 1) ) )"

/* --- Jobs (net thread -> writer) ---------------------------------------- */

enum { OCD_JOB_AUTH = 1, OCD_JOB_SEND = 2, OCD_JOB_BACKFILL = 3, OCD_JOB_REGISTER = 4,
       OCD_JOB_SET_ROLE = 5, OCD_JOB_LOGOUT = 6, OCD_JOB_EDIT = 7, OCD_JOB_DELETE = 8,
       OCD_JOB_CREATE_CHANNEL = 9, OCD_JOB_LIST_CHANNELS = 10, OCD_JOB_JOIN_CHANNEL = 11,
       OCD_JOB_LEAVE_CHANNEL = 12, OCD_JOB_INVITE_CHANNEL = 13, OCD_JOB_REMOVE_CHANNEL = 14,
       OCD_JOB_LIST_USERS = 15, OCD_JOB_INVITE_USER = 16, OCD_JOB_REMOVE_USER = 17,
       OCD_JOB_REDEEM = 18, OCD_JOB_REACT = 19, OCD_JOB_LIST_REACTIONS = 20,
       OCD_JOB_SEND_REPLY = 21, OCD_JOB_LIST_THREAD = 22, OCD_JOB_SEARCH = 23,
       OCD_JOB_SETUP_INVITE = 24, OCD_JOB_CLIENT_ACK = 25,
       OCD_JOB_LOAD_IDENTITY = 26, OCD_JOB_STORE_IDENTITY = 27, OCD_JOB_OPEN_DM = 28,
       OCD_JOB_TYPING = 29,
       /* Pins (REQ-230, ARCH-90). PIN is a write (add/remove); LIST_PINS is a
        * read served on the reader connection. */
       OCD_JOB_PIN = 62, OCD_JOB_LIST_PINS = 63,
       /* Channel details (REQ-031, REQ-143). Both reads. */
       OCD_JOB_LIST_MEMBERS = 64, OCD_JOB_LIST_FILES = 65,
       /* Channel mutability (REQ-034/035/036, ARCH-93). */
       OCD_JOB_UPDATE_CHANNEL = 66,
       /* Saved items + activity (REQ-231/139, ARCH-95). SAVE is a write; the
        * two listings are reads. */
       OCD_JOB_SAVE_ITEM = 67, OCD_JOB_LIST_SAVED = 68, OCD_JOB_LIST_ACTIVITY = 69,
       /* Attachments (REQ-140/141, ARCH-69/70). CREATE mints a pending row + a
        * storage key on UPLOAD_BEGIN (write); FINALIZE records the streamed
        * size + digest on UPLOAD_END (write); LOOKUP authorizes + fetches the
        * pointer for a download (read). */
       OCD_JOB_ATTACH_CREATE = 30, OCD_JOB_ATTACH_FINALIZE = 31,
       OCD_JOB_ATTACH_LOOKUP = 32,
       /* Incoming webhooks (REQ-170). CREATE_WEBHOOK mints a per-channel token
        * for a client; WEBHOOK_POST resolves a token presented over HTTP and
        * posts the message as the webhook's creator. */
       OCD_JOB_CREATE_WEBHOOK = 33, OCD_JOB_WEBHOOK_POST = 34,
       OCD_JOB_LIST_WEBHOOKS = 35, OCD_JOB_DELETE_WEBHOOK = 36,
       /* Notification preferences (REQ-130/131). */
       OCD_JOB_SET_NOTIFY_PREF = 37, /* 38 was SET_DND, retired with REQ-131's window */
       OCD_JOB_LIST_NOTIFY_PREFS = 39,
       /* Who may be invited to a call (CALLS.md §1). Read. */
       OCD_JOB_CALL_AUTH = 40,
       /* Synced client settings bucket. SET upserts/deletes one key; LIST reads a
        * client_type bucket. Both answer with a CLIENT_SETTINGS snapshot. */
       OCD_JOB_SET_CLIENT_SETTING = 41, OCD_JOB_LIST_CLIENT_SETTINGS = 42,
       /* Self-service profile (REQ-020): rename yourself / rotate your local
        * password (verifies the old one). Both are writes. */
       OCD_JOB_SET_DISPLAY_NAME = 43, /* 44 was CHANGE_PASSWORD: passwords change on the page */
       /* Storage maintenance pass (ARCH-78): find what to reclaim. Read-mostly
        * but it tombstones rows, so it runs on the writer. */
       OCD_JOB_STORAGE_MAINT = 45,
       /* Storage usage report for an owner/admin (REQ-214). Read-only. */
       OCD_JOB_STORAGE_STATUS = 46,
       OCD_JOB_AUDIT_QUERY = 47,
       OCD_JOB_LOAD_ENROLLMENT = 48, OCD_JOB_STORE_ENROLLMENT = 49,
       /* Push device tokens (ARCH-85, REQ-132). REGISTER/UNREGISTER are client
        * writes; PRUNE is submitted by the push worker when central reports a
        * token stale (fire-and-forget, no result). */
       OCD_JOB_REGISTER_DEVICE_TOKEN = 50, OCD_JOB_UNREGISTER_DEVICE_TOKEN = 51,
       OCD_JOB_PRUNE_DEVICE_TOKEN = 52,
       /* Page backwards through one channel's history (§6.3). Read-only; it
        * answers with the same BACKFILL_OK shape the forward replay uses. */
       OCD_JOB_HISTORY = 53,
       /* Invite management (REQ-026) and webhook lifecycle. Both
        * read/write tables that already had the columns; only the ops were missing. */
       OCD_JOB_LIST_INVITES = 54, OCD_JOB_REVOKE_INVITE = 55,
       OCD_JOB_SET_WEBHOOK_STATE = 56, OCD_JOB_ROTATE_WEBHOOK = 57,
       /* Mute (REQ-137) and mark-unread (REQ-235). The latter is deliberately NOT
        * OCD_JOB_CLIENT_ACK: that one may only advance. */
       OCD_JOB_SET_MUTE = 58, OCD_JOB_SET_READ_CURSOR = 59,
       /* Custom status (REQ-241) and profile fields (REQ-240).
        *
        * Numbered from 70, PAST the current maximum, not into the gap at 54-61: this
        * enum has gaps AND a later block (PIN..LIST_ACTIVITY at 62-69), so "the next
        * free-looking number" collided GET_PROFILE with OCD_JOB_PIN. The dispatcher
        * then routed every pin to the profile handler, which the pin tests caught —
        * reading the enum would not have, because the two declarations are 200 lines
        * apart. New jobs go after the highest value, always. */
       OCD_JOB_SET_STATUS = 70, OCD_JOB_SET_PROFILE = 71, OCD_JOB_GET_PROFILE = 72,
       OCD_JOB_LIST_FILE_CHANNELS = 73,   /* */
       OCD_JOB_LIST_SESSIONS = 74,        /* REQ-182 */
       OCD_JOB_SET_NOTIFY_DEFAULT = 75,   /* REQ-134 */
       OCD_JOB_SET_AVATAR = 76,           /* */
       OCD_JOB_OPEN_GROUP_DM = 77,        /* REQ-056 */
       /* Custom emoji (REQ-072). ADD carries ch_name + message_id (attachment). */
       OCD_JOB_ADD_EMOJI = 78, OCD_JOB_DELETE_EMOJI = 79, OCD_JOB_LIST_EMOJI = 80,
       /* Drafts (REQ-223, ARCH-101). SET reuses channel_id + parent_id (the
        * thread root) + body/body_len — the same fields SEND already carries,
        * because a draft is the message you have not sent. */
       OCD_JOB_SET_DRAFT = 81, OCD_JOB_LIST_DRAFTS = 82,
       /* Scheduled messages (REQ-224, ARCH-102). FIRE_SCHEDULED is raised by the
        * netloop's timer with no connection behind it, like STORAGE_MAINT. */
       OCD_JOB_SCHEDULE = 83, OCD_JOB_LIST_SCHEDULED = 84,
       OCD_JOB_CANCEL_SCHEDULED = 85, OCD_JOB_UPDATE_SCHEDULED = 86,
       OCD_JOB_FIRE_SCHEDULED = 87,
       /* Pause notifications (REQ-278). Minutes from now in `snooze_minutes`,
        * 0 to end it — one job, because ending early is just "until now". */
       OCD_JOB_SET_SNOOZE = 88,
       /* The recurring schedule and the two alert lists (REQ-135/136). Each
        * REPLACES what was there: the lists are short and a client editing one
        * holds all of it, so an add/remove pair would need ids for terms that
        * are their own identity. */
       OCD_JOB_SET_SCHEDULE = 89, OCD_JOB_SET_KEYWORDS = 90, OCD_JOB_SET_PRIORITY = 91,
       /* Threads across channels (REQ-062, ARCH-104). */
       OCD_JOB_LIST_THREADS = 92, OCD_JOB_SET_THREAD_FOLLOW = 93,
       OCD_JOB_MARK_THREAD_READ = 94,
       /* The client's current UTC offset, refreshed on every connect (ARCH-103).
        * Fire-and-forget: nothing is returned, because nothing about the
        * session changes — it only keeps the stored offset from going stale
        * when the user travels or crosses a daylight-saving boundary. */
       OCD_JOB_SET_TZ_OFFSET = 95,
       /* Store a completed link unfurl (REQ-222, ARCH-105). Submitted by the
        * unfurl worker with conn_id 0 — never by a client frame. */
       OCD_JOB_UNFURL_STORE = 96,
       /* Mark a finalized upload as a video message (REQ-162/164, ARCH-110).
        * attachment_id + media_* below; att_size carries the byte cap. Write. */
       OCD_JOB_ATTACH_MEDIA_SET = 97,
       /* Read-aloud (REQ-291-293, ARCH-111). LOOKUP is the whole question a
        * client's AUDIO_GET asks: may this user read the message, is there
        * anything to say, in whose voice, and has that rendering been made
        * already. Read. STORE records a finished rendering, TOUCH marks one used
        * (both conn_id 0, fire and forget), VOICE_SET writes back the voice the
        * daemon chose for an author so it is visible and correctable. Writes. */
       OCD_JOB_TTS_LOOKUP = 98, OCD_JOB_TTS_STORE = 99, OCD_JOB_TTS_TOUCH = 100,
       OCD_JOB_TTS_VOICE_SET = 101, OCD_JOB_TTS_PREVIEW = 102,
       /* Voice input (REQ-296-300, ARCH-112): before a segment is recognized,
        * may this user put words in this conversation -- post, in free talk;
        * read, in push to talk -- and who are its members, by display name, for
        * turning a spoken "at Name" into a mention. user_id, channel_id,
        * stt_mode, stt_req. Read. */
       OCD_JOB_STT_PREP = 103,
       /* 104 was CALL_EVENT, the missed-call line: a call now writes its own
        * record (CALL_START, CALL_LOG). */
       /* Catch-up: advance every one of a user's memberships (OCW_MSG_MARK_ALL_READ).
        * A write, and on the writer for the same reason CLIENT_ACK is. */
       OCD_JOB_MARK_ALL_READ = 105,
       /* A channel's long-form description (REQ-034). A read, on the reader. */
       OCD_JOB_GET_CHANNEL_DESCRIPTION = 106, OCD_JOB_GET_CHANNEL_INFO = 332,
       /* A managed workspace's first boot: create #general with a welcome
        * topic and description (ch_name carries the workspace's name). Write,
        * setup-time only. */
       OCD_JOB_WELCOME_GENERAL = 107,
       /* User groups (REQ-307-309, ARCH-114). LIST is a read; the rest write.
        * The group's text rides grp_handle/grp_name/grp_desc, its id group_id,
        * the people grp_uids; a channel op names channel_id and group_id. */
       OCD_JOB_LIST_GROUPS = 108,
       OCD_JOB_CREATE_GROUP = 109,
       OCD_JOB_UPDATE_GROUP = 110,
       OCD_JOB_DELETE_GROUP = 111,
       OCD_JOB_GROUP_ADD_MEMBERS = 112,
       OCD_JOB_GROUP_REMOVE_MEMBERS = 113,
       OCD_JOB_CHANNEL_ADD_GROUP = 114,
       OCD_JOB_CHANNEL_REMOVE_GROUP = 115,
       OCD_JOB_LOAD_TLS_STATE = 116, OCD_JOB_STORE_ACME_ACCOUNT = 117, OCD_JOB_STORE_TLS_CERT = 118,
       /* Critical failures (REQ-263): raised or cleared by the daemon's own
        * workers (`alert_key`, `alert_message`), listed and acknowledged by an
        * owner or admin (`alert_id`, 0 for every one). */
       OCD_JOB_ALERT_RAISE = 119, OCD_JOB_ALERT_CLEAR = 120,
       OCD_JOB_ALERTS_LIST = 121, OCD_JOB_ALERT_ACK = 122,
       /* A delete taken back, by the person who made it (REQ-052):
        * channel_id, message_id, user_id. */
       OCD_JOB_RESTORE = 123,
       /* A local account's second step (AUTH.md §8.6): `user_id`, the credential
        * version its password was checked against (`auth_version`), the code in
        * `token`, which page it finishes (`web`) with that page's `web_nonce`
        * and, for a password change, the new password's key (`pw_*`). */
       OCD_JOB_AUTH_STEP = 124,
       /* The second step's own page (AUTH.md §8.6), past its password: `scope`
        * 1 confirms a new secret with its first code (in `token`) and hands out
        * recovery codes, 2 turns the step off with a current code. `user_id`
        * and `auth_version` as for AUTH_STEP. */
       OCD_JOB_SECURITY = 125,
       /* An administrator's reset of a local account (AUTH.md §2): actor
        * `user_id`, account `target_user_id`, `scope` 1 to clear its second
        * step too. Answered CREDENTIAL_RESET, or USER_ERR. */
       OCD_JOB_RESET_CREDENTIAL = 126,
       /* The reset page's new password, for the link's token (hex, `token`):
        * `pf_new_pw`. Derived on the auth pool, then stored. WEB_OK/WEB_ERR. */
       OCD_JOB_RESET_REDEEM = 127,
       /* A removed member brought back (REQ-033): actor `user_id`, member
        * `target_user_id`. USER_UPDATED (disabled 0; for a local account
        * `body` a reset link's token), or USER_ERR. */
       OCD_JOB_ENABLE_USER = 128,
       /* Sign one of `user_id`'s sessions out (REQ-182): `target_user_id` is the
        * session's id, `message_id` the asking connection's own. Answered with a
        * SESSION_LIST, `revoked_session` the one that went. */
       OCD_JOB_REVOKE_SESSION = 129,
       /* Sessions in use (REQ-181): `grp_uids` holds their ids, `n_grp_uids`
        * how many; each one's last_seen_ms becomes now. No answer. */
       OCD_JOB_SESSIONS_SEEN = 130,
       /* A local account's own address (`pf_name` the address): PROFILE_INFO, or
        * PROFILE_ERR. */
       OCD_JOB_SET_EMAIL = 131,
       /* Summaries (REQ-310, ARCH-116): find a period's summary, or say what
        * the worker must build; and store what the worker built. */
       OCD_JOB_SUMMARY_LOOKUP = 132,
       OCD_JOB_SUMMARY_STORE = 133,
       /* The queue of summaries someone waits on (summary_requests): QUEUE adds
        * the request (`sum_*`, channel_id, user_id, conn_id); TAKE marks row
        * `sum_row` running for the worker, which waits on `sum_batch`; DROP
        * deletes conn_id's queued rows. Each answers with every waiting
        * request's place (OCD_RES_SUMMARY_QUEUE). */
       OCD_JOB_SUMMARY_QUEUE = 134,
       OCD_JOB_SUMMARY_TAKE = 135,
       OCD_JOB_SUMMARY_DROP = 136,
       /* Summaries did not come up: every waiting request is deleted and
        * answered (OCD_RES_SUMMARY_FAILALL). */
       OCD_JOB_SUMMARY_FAIL = 137,
       /* A request its asker stopped watching (DETACH: conn_id's req `sum_req`),
        * or cancelled (CANCEL); a notice opened (OPEN: `sum_notice`, answered
        * as SUMMARY to `sum_req`), or seen (SEEN: dismissed, or its summary
        * delivered live). */
       OCD_JOB_SUMMARY_DETACH = 138,
       OCD_JOB_SUMMARY_CANCEL = 139,
       OCD_JOB_SUMMARY_OPEN = 140,
       OCD_JOB_SUMMARY_SEEN = 141,
       /* A demo workspace's first start (AUTH.md §8.12): its sample channels
        * and messages, by an author nobody signs in as. Write, setup-time. */
       OCD_JOB_SEED_DEMO = 142,
       /* An encrypted DM ended (PRIVATE-DM.md): it is closed, archived like any
        * channel, for the maintenance pass to remove. Write, no answer. */
       OCD_JOB_E2E_CLOSE = 143,
       /* Polls (REQ-225, ARCH-119). A poll is posted as a SEND or SEND_REPLY
        * carrying poll_* fields. VOTE replaces the voter's whole selection
        * (poll_picks); LIST_POLL_VOTERS is a read. */
       OCD_JOB_VOTE = 144, OCD_JOB_LIST_POLL_VOTERS = 145,
       /* The author changes a poll: poll_opts/poll_flags/poll_close_at_ms are
        * all of it, as it is now to be. */
       OCD_JOB_EDIT_POLL = 146,
       /* READ_RECEIPTS (REQ-090): receipts_op 0/1 sets whether I share my
        * read position, OCW_RECEIPTS_ASK asks. Answered OCD_RES_READ_RECEIPTS. */
       OCD_JOB_READ_RECEIPTS = 147,
       OCD_JOB_DEACTIVATE_SELF = 148,   /* a person deactivates their own account */
       /* Fold a message away for its reader, or open it (message_id, save_op
        * 1 or 0): a per-person set, told to all of their connections. */
       OCD_JOB_SET_COLLAPSED = 149,
       /* Follow every thread in a conversation, or stop (REQ-282): channel_id
        * and follow_on; answered with the NOTIFY_PREFS snapshot. */
       OCD_JOB_SET_CHANNEL_THREAD_FOLLOW = 150,
       /* MOVE_MESSAGE (REQ-053). Answered OCD_RES_MESSAGE_MOVED to both
        * channels, or OCD_RES_MOVE_ERR to the mover. */
       OCD_JOB_MOVE_MESSAGE = 151,
       /* FIND_AT_TIME: the message at `find_at_ms` in channel_id, in the
        * thread parent_id or its main scroll (0). A read. */
       OCD_JOB_FIND_AT_TIME = 152,
       /* USAGE_REQ (REQ-043): the workspace's usage over the last usage_days
        * UTC days, for an owner or admin. Answered OCD_RES_USAGE, or
        * OCD_RES_USAGE_ERR (FORBIDDEN, INVALID). Read-only. */
       OCD_JOB_USAGE = 153,
       /* SET_USER_MUTE: mute (mute_on 1) or unmute target_user_id for user_id
        * alone. Answered OCD_RES_MUTED_USERS to every connection of user_id. */
       OCD_JOB_SET_USER_MUTE = 154,
       /* SET_SEARCH_EXCLUDE (REQ-081): channel_id left out of user_id's search
        * (mute_on 1) or put back. Answered OCD_RES_SEARCH_EXCLUDED to every
        * connection of user_id. */
       OCD_JOB_SET_SEARCH_EXCLUDE = 289,
       /* Blocks and DM privacy. SET_BLOCK blocks (block_on 1) or unblocks
        * target_user_id for user_id; SET_DM_PRIVACY sets user_id's dm_privacy
        * (OCW_DM_PRIVACY_*). Both answered OCD_RES_BLOCKS to every connection of
        * user_id. LIST_BLOCKS (owner/admin, read-only) answered
        * OCD_RES_BLOCK_LIST, or OCD_RES_BLOCK_LIST_ERR. */
       OCD_JOB_SET_BLOCK = 155, OCD_JOB_LIST_BLOCKS = 156, OCD_JOB_SET_DM_PRIVACY = 157,
       /* The workspace's own profile fields. SET_PROFILE_FIELD: message_id the
        * field (0 adds), pfd_op/pfd_kind/pfd_position, pf_name the label;
        * owner or admin; answered OCD_RES_PROFILE_FIELDS. SET_PROFILE_FIELD_VALUE:
        * message_id the field, pf_name the value, for user_id; answered
        * PROFILE_INFO. The definitions also ride AUTH_OK (pfd). */
       OCD_JOB_SET_PROFILE_FIELD = 158, OCD_JOB_SET_PROFILE_FIELD_VALUE = 159,
       /* Reminders come due (REQ-283), on the scheduled-message tick: each
        * fires once, answered as one OCD_RES_REMINDER_DUE apiece. Write. */
       OCD_JOB_FIRE_REMINDERS = 160,
       /* Out of office (REQ-122): ooo_start/ooo_end, pf_name the message; an
        * end of 0 or past clears it. Answered PROFILE_INFO to the person's
        * connections, with their roster row (ulist, `joined`) for everyone. */
       OCD_JOB_SET_OUT_OF_OFFICE = 240,
       /* A channel's managers (REQ-036b): channel_id, target_user_id; a
        * manager, admin or owner. Answered CHANNEL_INFO, to every member. */
       OCD_JOB_CHANNEL_ADD_MANAGER = 241, OCD_JOB_CHANNEL_REMOVE_MANAGER = 242,
       /* Rename a custom emoji (REQ-072): ch_name the name, pf_name the new
        * one. Answered EMOJI_LIST, to everyone. */
       OCD_JOB_RENAME_EMOJI = 243,
       /* To-do lists: a task added (todo_name, todo_desc), marked (todo_task,
        * todo_done), or the list renamed by its author (todo_name). Writes;
        * answered OCD_RES_TODO to the conversation, or OCD_RES_TODO_ERR. */
       OCD_JOB_TODO_ADD = 161, OCD_JOB_TODO_MARK = 162, OCD_JOB_TODO_RENAME = 163,
       /* The export of a video message (ARCH-135). EXPORT_LOOKUP (read):
        * attachment_id + user_id, with exp_version the codecs' version; answered
        * OCD_RES_EXPORT_META -- the source to transcode, or the copy already made --
        * or OCD_RES_EXPORT_ERR. EXPORT_STORE writes a finished copy's row,
        * EXPORT_TOUCH marks one served: write, fire and forget. */
       OCD_JOB_EXPORT_LOOKUP = 164, OCD_JOB_EXPORT_STORE = 165, OCD_JOB_EXPORT_TOUCH = 166,
       /* A call's record (CALLS.md §1, SCHEMA.md `calls`). CALL_START: user_id
        * the starter, call_subject, channel_id the conversation it is started
        * from (0 none), call_uids the people asked; makes the row and its
        * invitees (the starter the first), answered OCD_RES_CALL_STARTED with
        * the call's id and the invitees taken, or OCD_RES_CALL_ERR. CALL_LOG:
        * one change to call_id, call_log the OCD_CALL_LOG_* -- write, fire and
        * forget. */
       OCD_JOB_CALL_START = 244, OCD_JOB_CALL_LOG = 245,
       /* Calls home and a call's page (CALLS.md §1). CALL_HISTORY (read):
        * user_id, call_before_ms, call_limit; answered OCD_RES_CALL_FRAME.
        * CALL_DETAIL (read): user_id, call_id, call_line_from; answered
        * OCD_RES_CALL_FRAME, or OCD_RES_CALL_ERR to anyone not asked to it.
        * CALL_DELETE (write): user_id, call_id, call_del_what, call_del_id;
        * answered OCD_RES_CALL_DELETED or OCD_RES_CALL_ERR. CALL_TRANSCRIPT
        * (write, fire and forget): a transcript stored, ocd_dbwriter_call_transcript. */
       OCD_JOB_CALL_HISTORY = 246, OCD_JOB_CALL_DETAIL = 247, OCD_JOB_CALL_DELETE = 248,
       OCD_JOB_CALL_TRANSCRIPT = 249,
       /* A call's recording (CALLS.md §8). RECORDING_START (write): call_id,
        * user_id who started it, call_spool the directory its spool is made in
        * (as <call_spool>/<rec_id>),
        * call_cap_bytes the recordings' cap (0 none); answered
        * OCD_RES_RECORDING_STARTED with rec_id, or OCD_RES_CALL_ERR at the cap.
        * RECORDING_STOP (write, fire and forget): rec_id stopped, to process. */
       OCD_JOB_RECORDING_START = 250, OCD_JOB_RECORDING_STOP = 251,
       /* RECORDINGS_PENDING (read): the recordings waiting to be processed,
        * answered OCD_RES_RECORDINGS_PENDING with `rec_ids`/`rec_spools`.
        * RECORDING_DONE (write): rec_id made (call_spool the blob key,
        * exp_bytes, exp_duration_ms) or not (rec_failed, body the reason);
        * answered OCD_RES_RECORDING_DONE with the message it posts in the
        * call's chat, or OCD_RES_OK. */
       OCD_JOB_RECORDINGS_PENDING = 252, OCD_JOB_RECORDING_DONE = 253,
       /* REC_PEOPLE (read): who call_uids are -- a name and an avatar's store
        * key each -- for call_id's recording; answered OCD_RES_REC_PEOPLE. */
       OCD_JOB_REC_PEOPLE = 254,
       /* Image previews (ARCH-137, SCHEMA.md `attachment_previews`).
        * PREVIEW_STORE (write, fire and forget): attachment_id's dimensions
        * (pv_width, pv_height; 0 unknown) and its pv_count rungs (pv_keys,
        * pv_w, pv_h, pv_size, pv_mime); answered OCD_RES_PREVIEW_STORED, whose
        * pv_drop names the rungs' bytes to delete when the attachment went
        * while they were made. PREVIEW_LOOKUP (read): attachment_id + user_id
        * + pv_rung, the download's gate; answered OCD_RES_PREVIEW_META or
        * OCD_RES_PREVIEW_ERR. PREVIEW_TOUCH (write, fire and forget): a rung
        * served, for the least-recently-used reclaim. */
       OCD_JOB_PREVIEW_STORE = 255, OCD_JOB_PREVIEW_LOOKUP = 256, OCD_JOB_PREVIEW_TOUCH = 257,
       /* TTS_USE (write): message_id's speech was looked up under tts_handle,
        * so a removal by age (REQ-250) finds the rendering and deletes it;
        * answered OCD_RES_OK. */
       OCD_JOB_TTS_USE = 258,
       /* Agents and their tokens (docs/details/MCP.md §3.1, §6; SCHEMA.md
        * `principal_tokens`). All but TOKEN_LOOKUP are an owner's or admin's,
        * user_id the actor. AGENT_CREATE: agent_name, and its first token's
        * token_name and token_scopes; answered OCD_RES_AGENT_TOKEN with the
        * agent's roster row. AGENT_REMOVE: target_user_id; answered
        * OCD_RES_USER_UPDATED (disabled) with the memberships it ended.
        * TOKEN_MINT: target_user_id, token_name, token_scopes; answered
        * OCD_RES_AGENT_TOKEN. TOKEN_LIST: target_user_id; answered
        * OCD_RES_TOKEN_LIST. TOKEN_REVOKE: target_user_id, token_id; answered
        * OCD_RES_TOKEN_LIST. Each refused as OCD_RES_AGENT_ERR. TOKEN_LOOKUP:
        * token/token_len the presented token, token_from its address; answered
        * OCD_RES_TOKEN_PRINCIPAL, or OCD_RES_AGENT_ERR when it is no token. */
       OCD_JOB_AGENT_CREATE = 259, OCD_JOB_AGENT_REMOVE = 260, OCD_JOB_TOKEN_MINT = 261,
       OCD_JOB_TOKEN_LIST = 262, OCD_JOB_TOKEN_REVOKE = 263, OCD_JOB_TOKEN_LOOKUP = 264,
       /* The MCP surface (docs/details/MCP.md), as an agent, user_id. Reads:
        * MCP_CHANNELS, the conversations it is a member of (OCD_RES_MCP_CHANNELS);
        * MCP_READ, channel_id's messages or thread mcp_thread's replies, paged by
        * mcp_before / mcp_after / mcp_since and mcp_limit; MCP_SEARCH, mcp_query
        * over its channels (channel_id 0: all), mcp_from, mcp_since, mcp_until,
        * after the cursor (mcp_rank, mcp_after), in public channels only when
        * mcp_pub and private ones when mcp_priv; both answered
        * OCD_RES_MCP_MESSAGES, or that with err_code. MCP_AUDIT (write, fire and
        * forget): one row in family mcp_family. */
       OCD_JOB_MCP_CHANNELS = 265, OCD_JOB_MCP_READ = 266, OCD_JOB_MCP_SEARCH = 267, OCD_JOB_MCP_AUDIT = 268,
       /* A person's AI clients (docs/details/AUTH.md §8.13; SCHEMA.md 0091),
        * every one a write. OAUTH_REGISTER: oa_name, oa_uris (one to a line),
        * token_from the registering address; answered OCD_RES_OAUTH_CLIENT with
        * the minted oa_client_id. OAUTH_DOC_STORE: a fetched metadata document,
        * oa_client_id its URL, oa_name, oa_uris; answered OCD_RES_OAUTH_CLIENT.
        * OAUTH_BEGIN: the checked authorize request (oa_client_id,
        * oa_redirect, oa_challenge, oa_state, oa_resource), token_from;
        * answered OCD_RES_OAUTH_PAGE (pending: oa_name, oa_code, oa_request),
        * OCD_RES_OAUTH_NEED_FETCH (a document's URL unknown or older than a
        * day), or OCD_RES_OAUTH_ERR (oa_error: the page's sentence).
        * OAUTH_POLL: oa_request, the page's handle; answered OCD_RES_OAUTH_PAGE
        * (pending, or oa_page OCD_OAUTH_PAGE_EXPIRED) or OCD_RES_OAUTH_REDIRECT
        * (oa_redirect, oa_state, and oa_code the authorization code or
        * oa_error "access_denied"). OAUTH_CODE_FIND: oa_code as the person
        * typed it, user_id the person; answered OCD_RES_OAUTH_APPROVAL (oa_name,
        * oa_redirect). OAUTH_DECIDE: the same and oa_approve, oa_lifetime;
        * answered OCD_RES_OAUTH_DECIDED. OAUTH_EXCHANGE: oa_code, oa_verifier,
        * oa_redirect, oa_client_id, oa_resource; OAUTH_REFRESH: oa_refresh,
        * oa_client_id, oa_resource; both answered OCD_RES_OAUTH_TOKENS
        * (oa_access, oa_refresh) or OCD_RES_OAUTH_ERR (oa_error, the OAuth
        * code). OAUTH_LOOKUP: token, token_from; answered
        * OCD_RES_TOKEN_PRINCIPAL with oa_person set, or OCD_RES_AGENT_ERR.
        * OAUTH_LIST: user_id, oa_all for everyone's (an owner's or admin's);
        * OAUTH_REVOKE: the same and oa_conn_id; both answered
        * OCD_RES_OAUTH_LIST. Refusals to a person are OCD_RES_OAUTH_ERR with
        * err_code. */
       OCD_JOB_OAUTH_REGISTER = 269, OCD_JOB_OAUTH_DOC_STORE = 270, OCD_JOB_OAUTH_BEGIN = 271,
       OCD_JOB_OAUTH_POLL = 272, OCD_JOB_OAUTH_CODE_FIND = 273, OCD_JOB_OAUTH_DECIDE = 274,
       OCD_JOB_OAUTH_EXCHANGE = 275, OCD_JOB_OAUTH_REFRESH = 276, OCD_JOB_OAUTH_LOOKUP = 277,
       OCD_JOB_OAUTH_LIST = 278, OCD_JOB_OAUTH_REVOKE = 279,
       /* Outgoing webhooks (docs/details/WEBHOOKS.md; SCHEMA.md
        * `outgoing_webhooks`). All but TAKE and DONE are an owner's or admin's,
        * user_id the actor. OUTWH_CREATE: owh_url, owh_events, owh_channels.
        * Without owh_verified it is checked and answered OCD_RES_OUTWH_CHECK
        * with a new secret, for the endpoint check; with it (and that secret,
        * owh_secret) it is saved, answered OCD_RES_OUTWH_SECRET. OUTWH_LIST;
        * OUTWH_SET, owh_id and owh_enabled; OUTWH_DELETE, owh_id: each
        * answered OCD_RES_OUTWH_LIST. Each refused as OCD_RES_OUTWH_ERR.
        * OUTWH_TAKE (the net thread, for the worker): up to owh_limit
        * deliveries due, each held for OCD_OUTWH_LEASE_MS, answered
        * OCD_RES_OUTWH_DUE. OUTWH_DONE: delivery owh_delivery succeeded (owh_ok)
        * or failed with owh_reason, answered OCD_RES_OUTWH_DONE. */
       OCD_JOB_OUTWH_CREATE = 280, OCD_JOB_OUTWH_LIST = 281, OCD_JOB_OUTWH_SET = 282,
       OCD_JOB_OUTWH_DELETE = 283, OCD_JOB_OUTWH_TAKE = 284, OCD_JOB_OUTWH_DONE = 285,
       /* Timed mutes come to their end (REQ-137), on the reminder tick: each
        * lapsed one is cleared, and each person it was theirs answered with an
        * OCD_RES_NOTIFY_PREFS for all their connections; none due, one with
        * user_id 0, which sends nothing. Write. */
       OCD_JOB_EXPIRE_MUTES = 286,
       OCD_JOB_ADD_TO_DM = 287,      /* people added to a DM in place (PROTOCOL.md §5.16g) */
       /* SET_ALT_TEXT: attachment_id, alt; its uploader alone. OCD_RES_ALT_TEXT
        * (channel_id, message_id, attachment_id, body = the description,
        * members) or OCD_RES_ALT_TEXT_ERR. Write. */
       OCD_JOB_SET_ALT_TEXT = 288,
       /* CHANNEL_VISITED: stamp channel_members.last_visit_ms; no answer. */
       OCD_JOB_CHANNEL_VISITED = 290,
       /* A channel's bookmarks: listed (read), set (bm_id 0 adds), removed,
        * moved. OCD_RES_BOOKMARKS (bm_rows; ch_fanout and members after a
        * change) or OCD_RES_BOOKMARK_ERR. */
       OCD_JOB_LIST_BOOKMARKS = 291, OCD_JOB_SET_BOOKMARK = 292, OCD_JOB_REMOVE_BOOKMARK = 293,
       OCD_JOB_MOVE_BOOKMARK = 294,
       /* GET_MESSAGE_VERSIONS: an edited message's earlier versions (REQ-051). */
       OCD_JOB_MESSAGE_VERSIONS = 295,
       /* SET_REMINDER (REQ-283): add, change, delete or list one's reminders. */
       OCD_JOB_SET_REMINDER = 296,
       /* Files a delete detached (REQ-052): listed, and one posted again. */
       OCD_JOB_LIST_DELETED_FILES = 297, OCD_JOB_RESTORE_FILE = 298,
       /* SET_LINKIFIER (MARKDOWN.md §4): owner or admin. */
       OCD_JOB_SET_LINKIFIER = 299,
       /* SET_CLOSED: channel_id, conv_close; the caller's alone. OCD_RES_CONV_CLOSED
        * (user_id, channel_id, conv_close) to all their connections, or
        * OCD_RES_CHANNEL_ERR. Write. */
       OCD_JOB_SET_CLOSED = 300,
       /* A DM turned into a private channel: proposed (ch_name the name),
        * answered (dmc_agree), withdrawn. OCD_RES_DMCONV (the state now, to
        * its members; with the channel's state when it was converted) or
        * OCD_RES_CHANNEL_ERR. Write. */
       OCD_JOB_DMCONV_PROPOSE = 301, OCD_JOB_DMCONV_ANSWER = 302, OCD_JOB_DMCONV_WITHDRAW = 303,
       /* SET_TODO (REQ-231): todo_op on todo_id (0 to add), body the text,
        * todo_due_ms and remind_at_ms; answered OCD_RES_TODO, to the person's
        * every connection, or LIST_ERR. */
       OCD_JOB_SET_TODO = 304,
       /* The daily recap (REQ-310). RECAP_SET: `recap`, the whole; answered
        * OCD_RES_RECAP to every connection of user_id, or CHANNEL_ERR.
        * RECAP_GET: answered OCD_RES_RECAP to conn_id. RECAP_DUE, on the
        * scheduled tick: queues the recaps due as summary requests; answered
        * OCD_RES_RECAP_QUEUED. */
       OCD_JOB_RECAP_SET = 305, OCD_JOB_RECAP_GET = 306, OCD_JOB_RECAP_DUE = 307,
       /* A person's own file folders (REQ-143). LIST: theirs, answered
        * OCD_RES_FILE_FOLDERS to the asker; read. SET: fld_op (OCW_FOLDER_*) on
        * fld_id with fld_name and fld_position; ITEM: fld_op (OCW_FOLDER_ITEM_*)
        * of attachment_id in fld_id; both write, answered OCD_RES_FILE_FOLDERS
        * with fld_push for all the person's connections, or OCD_RES_FOLDER_ERR. */
       OCD_JOB_LIST_FILE_FOLDERS = 308, OCD_JOB_SET_FILE_FOLDER = 309, OCD_JOB_FILE_FOLDER_ITEM = 310,
       /* SCIM provisioning (scim.h, AUTH.md §8.14): one request, its route and
        * what its body says in `scim` (heap); answered OCD_RES_SCIM. */
       OCD_JOB_SCIM = 311,
       /* A call's transcript told (REQ-306, CALLS.md §8.5): its lines from
        * tr_from (ms into the call) on, as "Name: text", answered
        * OCD_RES_TRANSCRIPT_LINES for the summary worker's notes when
        * tr_want_notes; else posted in the call's chat as user_id, with
        * tr_notes (heap, may be NULL) above them, answered
        * OCD_RES_TRANSCRIPT_POSTED. Nothing when there are no lines. Write. */
       OCD_JOB_TRANSCRIPT_POST = 320,
       /* The web widget (WEB-WIDGET.md). SESSION: a visitor made (wg_create,
        * its token's hash wg_token and its site wg_origin) or found by its
        * token's hash; answered OCD_RES_WIDGET_SESSION (author_id the visitor,
        * 0 for an unknown token; message_id its chat's opening, 0 before it wrote;
        * channel_id where it is, wg_private when that is its own channel;
        * wg_ready when it can write; `members` who answers; wg_emailed once
        * it left an address). Write. POLL: the visitor user_id's chat after
        * message wg_after, as the widget's JSON, answered
        * OCD_RES_WIDGET_MESSAGES. Read. OPEN: where the chat user_id is about
        * to begin goes, its channel made when it has one of its own, answered
        * OCD_RES_WIDGET_OPENED. Write. EMAIL: the address `body` user_id left.
        * Write. A visitor's own posts are SEND (the chat's opening, and every
        * message in a channel of its own) and SEND_REPLY with `widget` set,
        * which hold it to its own chat. */
       OCD_JOB_WIDGET_SESSION = 330, OCD_JOB_WIDGET_POLL = 331, OCD_JOB_WIDGET_OPEN = 334, OCD_JOB_WIDGET_EMAIL = 335,
       /* Whether the operator's webhook vouched (owh_ok) for the name visitor user_id gave. */
       OCD_JOB_WIDGET_VOUCHED = 336,
       /* Search channels (SEARCH-CHANNELS.md). CREATE: a channel of kind
        * 'search' named ch_name, its query `body` and its scope sc_scope,
        * for user_id. SET_QUERY: channel_id's query, by its creator, a notice
        * in it saying so. Both answered OCD_RES_SEARCH_CHANNEL, or
        * OCD_RES_CHANNEL_ERR. Write. */
       OCD_JOB_CREATE_SEARCH_CHANNEL = 340, OCD_JOB_SET_SEARCH_QUERY = 341,
       /* A channel's feeds (REQ-403). LIST: a channel's, to a reader of it;
        * read. SET: feed_op (OCW_FEED_*) of feed_url, or of feed_id, by a
        * manager, an admin or an owner; write. Both answered
        * OCD_RES_CHANNEL_FEEDS (a change with ch_fanout, for its members), or
        * OCD_RES_FEED_ERR. DUE: at most feed_limit feeds whose time has come,
        * marked fetched now, answered OCD_RES_FEEDS_DUE; write. STORE: a
        * fetch's outcome (feed_outcome, OCD_FEED_*) and the items to post
        * (feed_posts), from the feed worker; write, answered with its posts and,
        * when the list changed, OCD_RES_CHANNEL_FEEDS. */
       OCD_JOB_LIST_CHANNEL_FEEDS = 342, OCD_JOB_SET_CHANNEL_FEED = 343, OCD_JOB_FEEDS_DUE = 344,
       OCD_JOB_FEED_STORE = 345,
       /* FILE_ACCESS (REQ-143): attachment_id, for user_id, who must be able
        * to read it; answered OCD_RES_FILE_ACCESS (channel_id, fa_kind,
        * fa_name, fa_members) or OCD_RES_FILE_ACCESS_ERR. Read. */
       OCD_JOB_FILE_ACCESS = 346,
       /* EDIT_SNIPPET (REQ-226): message_id's snippet attachment_id replaced by
        * snip_new_id; answered OCD_RES_SNIPPET_EDITED (channel_id, the
        * message's attachments now, members) or LIST_ERR. */
       OCD_JOB_EDIT_SNIPPET = 347,
       /* GET_SIDEBAR_SUGGESTIONS: for user_id; answered
        * OCD_RES_SIDEBAR_SUGGESTIONS (suggest). Read. */
       OCD_JOB_SIDEBAR_SUGGESTIONS = 348,
       /* Email (EMAIL.md). EMAIL_DUE, on the scheduled messages' tick, writes
        * what is owed into the outbox: OCD_RES_EMAIL_OWED with how many.
        * EMAIL_DONE records what became of mail_row. SET_EMAIL_PREFS
        * (email_prefs, for user_id) is answered OCD_RES_EMAIL_PREFS for every
        * connection of theirs, or OCD_RES_NOTIFY_ERR. EMAIL_LINK: a confirm or
        * unsubscribe link followed, mail_what of mail_address. */
       OCD_JOB_EMAIL_DUE = 349, OCD_JOB_EMAIL_DONE = 350, OCD_JOB_SET_EMAIL_PREFS = 351, OCD_JOB_EMAIL_LINK = 352,
       /* Mail in (EMAIL.md §10). MAIL_ADDRESS (mail_op, channel_id or 0 for
        * user_id's own, mail_policy, mail_allow) answers OCD_RES_MAIL_ADDRESS;
        * MAIL_OPEN (email) the channel of the conversation with that address.
        * MAIL_POST, from the pipeline, answers OCD_RES_MAIL_POSTED, or
        * OCD_RES_MAIL_REFUSED, for its mail_ticket. */
       OCD_JOB_MAIL_ADDRESS = 353, OCD_JOB_MAIL_OPEN = 354, OCD_JOB_MAIL_POST = 355,
       /* The HTTP API (webapi.h, API.md): one call of method wa_method by the
        * agent user_id holding token token_id (its scopes wa_scopes), with its
        * arguments wa_args. WEBAPI reads, on a reader; WEBAPI_WRITE writes,
        * through the wire's own job for the act. Each is answered first with
        * OCD_RES_WEBAPI, for conn_id; a write's own results follow it. */
       OCD_JOB_WEBAPI = 356, OCD_JOB_WEBAPI_WRITE = 357,
       /* An upload to the address files.getUploadURLExternal gave (API.md §9):
        * `token` the address's ticket, taken once. OCD_RES_WEBAPI_UPLOAD with
        * the upload's attachment_id, storage_key, att_size, filename, mime,
        * user_id (the agent) and message_id (its token), or with err_code.
        * Write. */
       OCD_JOB_WEBAPI_UPLOAD = 358,
       /* Apps (apppkg.h, dbwriter.apps.c), each an owner's or admin's (user_id):
        * APP_UPLOAD a package (app_pkg) to wait for approval, as an install
        * or an update of the app it names; APP_APPROVE or APP_DECLINE that
        * upload (app_pending_id); APP_UNINSTALL an install (app_install_id);
        * APP_LIST the installs and the uploads waiting. Each answers
        * OCD_RES_APPS, or OCD_RES_APP_ERR with err_code and app_err.
        * APP_DELEGATE_ADD a delegate key (app_text), APP_DELEGATE_REMOVE one
        * by fingerprint (app_text), APP_DELEGATE_LIST them: OCD_RES_APP_DELEGATES.
        * APP_RUNTIME switches an in-workspace app's runtime (app_install_id,
        * app_on). APP_CODE_FIND the install by OAuth an approval code names
        * (app_text, as typed): OCD_RES_APP_CODE, its app in apps[0], app_code
        * the code, app_redirect where it returns. APP_CODE_DECIDE approves it
        * (app_on) or declines it: approved, an upload waiting for that app is
        * installed (its secrets, but never its bot token, in the result);
        * OCD_RES_APPS. APP_OAUTH_ACCESS is oauth.v2.access: oa_client_id, and
        * oa_code, oa_verifier and oa_redirect, or oa_refresh; answered
        * OCD_RES_APP_OAUTH with app_json, the answer whole. Write. */
       OCD_JOB_APP_CODE_FIND = 368, OCD_JOB_APP_CODE_DECIDE = 369, OCD_JOB_APP_OAUTH_ACCESS = 370,
       /* An app's icon stored (app_text the key, app_pkg_len the size,
        * app_sha): an attachment of its bot's (target_user_id) and its
        * picture; OCD_RES_APPS with the bot's roster row. Asked by the loop
        * alone, of nobody. Write. */
       OCD_JOB_APP_ICON = 371,
       /* App Home opened by user_id (APPS.md §8): the app of bot
        * target_user_id, on tab app_text ("home" or "messages"), told if it
        * subscribed. OCD_RES_OK. Write. */
       OCD_JOB_APP_HOME_OPENED = 372,
       /* Socket Mode (APPS.md §5.3): up to owh_limit of install
        * app_install_id's waiting events, leased as OUTWH_TAKE leases a
        * webhook's -- those due, or with app_on (its first connection) every
        * one. OCD_RES_APP_SOCK_DUE with them in owh_due (each `app`) and
        * app_install_id. Their outcomes come back as OUTWH_DONE with
        * owh_app. Asked by the loop alone. Write. */
       OCD_JOB_APP_SOCK_TAKE = 373,
       /* Apps' slash commands and shortcuts (APPS.md §6). COMMANDS_LIST: what
        * user_id may use in channel_id, OCD_RES_APP_COMMANDS. RUN: one run by
        * user_id in channel_id (parent_id its thread, message_id a message
        * shortcut's message), app_on its OCW_APP_RUN_* kind, app_text the
        * command line or the shortcut's callback_id, app_install_id the
        * shortcut's app, app_trigger the trigger_id the loop made and wa_base
        * the workspace's address: OCD_RES_APP_RUN, what to deliver, or an
        * OCD_RES_EPHEMERAL telling the person why not. RESPOND: a response
        * (app_pkg, its JSON) to a response_url's token (app_text) -- or, with
        * none, to response app_pending_id as its run's acknowledgement, which
        * uses none of it: OCD_RES_APP_RESPOND, where and as whom it goes, or
        * why not. Read and write. */
       OCD_JOB_APP_COMMANDS_LIST = 374, OCD_JOB_APP_RUN = 375, OCD_JOB_APP_RESPOND = 376,
       /* Interactions (APPS.md §7.2). APP_ACTION: user_id acted on block
        * app_block's element app_el of a message (app_surface 0: channel_id,
        * message_id) or a view (1: message_id the view), choosing app_text;
        * app_trigger its trigger_id; OCD_RES_APP_RUN as a run's, app_on
        * OCD_APP_ON_ACTION. APP_VIEW_SUBMIT: user_id submitted view
        * message_id with its inputs' values (app_text, as APP_VIEW_SUBMIT
        * carries them), or closed it (app_on 1): OCD_RES_APP_RUN (app_on
        * OCD_APP_ON_SUBMIT or _CLOSED), or OCD_RES_APP_VIEW when the app is not
        * asked. APP_VIEW_ANSWER: the app's acknowledgement (app_pkg) of view
        * message_id's submission by user_id: OCD_RES_APP_VIEW. APP_HOME:
        * user_id opened bot target_user_id's Home tab: OCD_RES_APP_VIEW, and
        * app_home_opened to the app. */
       OCD_JOB_APP_ACTION = 377, OCD_JOB_APP_VIEW_SUBMIT = 378, OCD_JOB_APP_VIEW_ANSWER = 379, OCD_JOB_APP_HOME = 380,
       OCD_JOB_APP_UPLOAD = 359, OCD_JOB_APP_APPROVE = 360, OCD_JOB_APP_DECLINE = 361,
       OCD_JOB_APP_UNINSTALL = 362, OCD_JOB_APP_LIST = 363, OCD_JOB_APP_DELEGATE_ADD = 364,
       OCD_JOB_APP_DELEGATE_REMOVE = 365, OCD_JOB_APP_DELEGATE_LIST = 366, OCD_JOB_APP_RUNTIME = 367,
       /* An in-workspace app's services (APPS.md §10.4; dbwriter.appsvc.c), the
        * loop's for the runtime: app_on the OCD_APPSVC_* op, app_install_id
        * whose, app_text the key, name, prefix, provider, state or token,
        * app_pkg a value, target_user_id the person, wa_base the workspace's
        * address. OCD_RES_APP_SVC with the answer's JSON in app_json (rt_rows
        * for RT_LIST). */
       OCD_JOB_APP_SVC = 381,
       /* An owner's or admin's (user_id): APP_SECRET_SET sets secret app_text
        * of app_install_id to app_pkg, audited, never shown again: OCD_RES_APPS.
        * APP_HOOK_ROTATE makes app_install_id's inbound webhook address anew:
        * OCD_RES_APP_HOOK, the address once in app_redirect. APP_LINKS lists
        * user_id's connections to providers, or with app_on everyone's (an
        * admin's): OCD_RES_APP_LINKS. APP_LINK_REVOKE ends target_user_id's
        * connection to provider app_text of app_install_id -- their own, or
        * anyone's for an admin: OCD_RES_APP_LINKS. */
       OCD_JOB_APP_SECRET_SET = 382, OCD_JOB_APP_HOOK_ROTATE = 383, OCD_JOB_APP_LINKS = 384,
       OCD_JOB_APP_LINK_REVOKE = 385,
       /* APP_CLIENT_SECRET_ROTATE: a new OAuth client secret for app_install_id's
        * app, the old one ended at once: OCD_RES_APPS, the secret once in
        * app_client_secret. An owner's or admin's. */
       OCD_JOB_APP_CLIENT_SECRET_ROTATE = 386,
       /* APP_OPTIONS: user_id typed app_text into block app_block's external
        * select app_el, of a message or a view as APP_ACTION names one;
        * app_request the client's number for it. OCD_RES_APP_RUN, app_on
        * OCD_APP_ON_OPTIONS, the block_suggestion to deliver (its
        * app_response_id the request); or OCD_RES_APP_OPTIONS with why not. */
       OCD_JOB_APP_OPTIONS = 387,
       /* The apps acting as user_id by a user token (APPS.md §4): APP_GRANTS
        * lists them, APP_GRANT_REVOKE ends app_install_id's, its token
        * stopping at once, audited. Each a person's own. OCD_RES_APP_GRANTS. */
       OCD_JOB_APP_GRANTS = 388, OCD_JOB_APP_GRANT_REVOKE = 389 };
/* OCD_JOB_APP_SVC's ops. */
enum { OCD_APPSVC_KV_GET = 1, OCD_APPSVC_KV_SET, OCD_APPSVC_KV_DELETE, OCD_APPSVC_KV_LIST,
       OCD_APPSVC_FILE_PUT, OCD_APPSVC_FILE_GET, OCD_APPSVC_FILE_DELETE, OCD_APPSVC_FILE_LIST,
       OCD_APPSVC_SECRET_GET, OCD_APPSVC_LINK_URL, OCD_APPSVC_LINK_GET, OCD_APPSVC_LINK_STORE,
       OCD_APPSVC_STATE_TAKE, OCD_APPSVC_HOOK_FIND, OCD_APPSVC_RT_LIST, OCD_APPSVC_SCHED_DUE,
       OCD_APPSVC_QUARANTINE, OCD_APPSVC_STATE_PEEK };
/* Whether calendar expression `expr` (ocw_cron_valid) names a minute, in
 * the server's time zone, after `last_ms` and no later than `now_ms`. */
int ocd_app_cron_due(const char *expr, uint64_t last_ms, uint64_t now_ms);
/* The services' quotas (APPS.md §10.4). */
#define OCD_APP_KV_KEY_MAX     256u
#define OCD_APP_KV_VALUE_MAX   (64u << 10)
#define OCD_APP_KV_TOTAL_MAX   (4u << 20)        /* keys and values, an install's */
#define OCD_APP_FILE_NAME_MAX  200u
#define OCD_APP_FILE_MAX       (4u << 20)
#define OCD_APP_FILES_MAX      (32u << 20)       /* an install's files together */
#define OCD_APP_SECRET_MAX     4096u
#define OCD_APP_LINK_STATE_MS  (10u * 60u * 1000u)
#define OCD_APP_LIST_MAX       1000              /* keys or files a list gives */
/* Where a person connects an account, and where the provider sends them back
 * (APPS.md §10.4); where an install's inbound webhooks arrive (§11). */
#define OCD_APP_CONNECT_PREFIX "/apps/connect/"
#define OCD_APP_CONNECT_RETURN "/apps/connect/return"
#define OCD_APP_HOOK_PREFIX    "/hooks/"
/* A feed fetch's outcome (OCD_JOB_FEED_STORE). */
enum { OCD_FEED_FAILED = 0, OCD_FEED_OK = 1, OCD_FEED_UNCHANGED = 2 };
/* Failed fetches in a row that pause a feed. */
#define OCD_FEED_FAILURES_MAX 10


/* A SCIM request as the net loop parsed it. */
typedef struct { ocd_scim_route route; ocd_scim_user user; } ocd_scim_job;

/* Outgoing webhooks (docs/details/WEBHOOKS.md). A signing secret is 20 random
 * bytes, shown and used as its 40 hex digits; it is kept sealed under the
 * factor key (libs/openchimed/src/ocd/totp.h). */
#define OCD_OUTWH_SECRET_LEN   OCD_TOTP_SECRET_LEN
/* Retries, Slack's: almost at once, a minute later, five minutes after that,
 * then hourly; none later than OCD_OUTWH_RETRY_FOR_MS after the first
 * attempt (ocd_dbw_owh_retry_at). */
#define OCD_OUTWH_RETRY_FOR_MS (24ull * 60 * 60 * 1000)
/* The retry reason of an endpoint that answered X-Slack-No-Retry: 1: never retried. */
#define OCD_OUTWH_NO_RETRY     "no_retry"
/* When to try again after failed attempt number `failed` (1 the first),
 * `now`, for a delivery first tried at `first_at`; 0 when it is not tried
 * again. */
uint64_t ocd_dbw_owh_retry_at(uint64_t first_at, uint32_t failed, uint64_t now);
#define OCD_OUTWH_DISABLE_MS   (24ull * 60 * 60 * 1000) /* failing this long: disabled */
#define OCD_OUTWH_LEASE_MS     60000u                  /* a taken delivery's hold */
#define OCD_OUTWH_TAKE_MAX     16

/* One outgoing webhook, as the list shows it: never its secret. */
typedef struct {
    uint64_t id, created_by, created_at_ms;
    char    *url, *events, *disabled_reason;   /* heap */
    uint8_t  enabled;
    uint16_t n_channels;
    uint64_t channels[OCW_OUTWH_MAX_CHANNELS];
} ocd_outwh_row;

/* One delivery due, for the worker: the webhook's secret still sealed. */
typedef struct {
    uint64_t id, webhook_id;
    uint32_t attempts;                     /* made before this one */
    char     last_reason[24];              /* the last one's retry reason */
    char    *url, *event_id, *payload;     /* heap */
    uint8_t  sealed[OCD_TOTP_SEALED_LEN];
    size_t   sealed_len;
    /* An app's event (APPS.md §5): webhook_id is its install, url its
     * events address, and it is signed with app_secret, its signing secret
     * as the app was shown it, in place of a sealed one. */
    uint8_t  app;
    uint8_t  inws;                         /* an in-workspace app's: to its runtime, not posted */
    char     app_secret[65];
} ocd_outwh_due;

/* At most this many tokens an agent holds (docs/details/MCP.md §3.1). */
#define OCD_AGENT_MAX_TOKENS 10

/* One token of an agent, as its list shows it: never the token. */
typedef struct {
    uint64_t id;
    char    *name;          /* heap */
    char    *scopes;        /* heap: names separated by single spaces */
    uint64_t created_by;
    uint64_t created_at_ms;
    uint64_t last_used_at_ms;
    char    *last_used_from;/* heap */
} ocd_token_row;

/* An app, as an owner or admin is shown it (OCD_RES_APPS): an install, or an
 * upload waiting for approval. The manifest is the JSON as given, for the
 * client to tell in words (ocw_manifest_parse). Strings heap. */
/* A slash command or shortcut a person may use (OCD_RES_APP_COMMANDS). */
typedef struct {
    uint64_t install_id, bot_user_id;
    uint8_t  kind, alias, channel_scoped;      /* OCW_APP_RUN_* */
    char     app_key[64], app_name[96], name[64], callback_id[64], description[256], usage_hint[256];
} ocd_app_cmd_row;

typedef struct ocd_app_row {
    uint64_t id;                 /* the install's, or the upload's */
    uint8_t  pending;            /* an upload waiting */
    uint8_t  update;             /* waiting, of an app installed now */
    uint8_t  runtime_on;         /* an in-workspace app's runtime switch */
    char    *app_key, *name, *version, *manifest, *signer;
    char    *installed_version;  /* an update's: the version it replaces */
    uint64_t bot_user_id, by, at_ms, quarantined_at_ms;
    char    *secrets_set;        /* an install's secrets with a value, space-separated */
    uint8_t  hook_set;           /* it has an inbound webhook address */
} ocd_app_row;

/* CALL_LOG's changes. JOIN opens user_id's stay and LEAVE closes it; INVITE
 * adds call_uids, asked by user_id; DECLINE marks user_id's invitation;
 * EVENT adds call_event (OCW_CALL_EV_*) by user_id; SUBJECT sets call_subject
 * and adds its event; END ends the call (call_reason, OCD_CALL_END_*) and every
 * stay still open. */
enum { OCD_CALL_LOG_JOIN = 1, OCD_CALL_LOG_LEAVE = 2, OCD_CALL_LOG_INVITE = 3, OCD_CALL_LOG_DECLINE = 4,
       OCD_CALL_LOG_EVENT = 5, OCD_CALL_LOG_SUBJECT = 6, OCD_CALL_LOG_END = 7 };
enum { OCD_CALL_END_LEFT = 0, OCD_CALL_END_ENDED = 1, OCD_CALL_END_STOPPED = 2 };
/* call_event is OCW_CALL_EV_* (protocol.h). */
/* OCD_JOB_SECURITY's scopes (AUTH.md §8.6). */
#define OCD_SEC_CONFIRM_TOTP 1   /* a new secret's first code: on, with recovery codes */
#define OCD_SEC_TURN_OFF     2   /* a code: the step off, passkeys and codes gone */
#define OCD_SEC_PASSKEY_ASK  3   /* a code: a passkey may be added (WEB_OK, step_pw 3) */
#define OCD_SEC_PASSKEY_ADD  4   /* a passkey's registration (WEB_OK, step_pw 4) */

/* A direct connection's sign-in (AUTH.md §8.5), as its worker hands it over:
 * the provider's checked identity, or why there is none (`err`, an OCW_ERR_*,
 * and `reason` for the audit). */
typedef struct {
    uint16_t err;
    char     reason[48];
    char     iss[256];        /* the provider's issuer */
    char     sub[520];        /* "<issuer>|<subject>": sub, or oid where the connection says */
    char     email[256], name[256];
    char     tenant[256];     /* Google's hd, Microsoft's tid */
    char     idp[32];         /* google, microsoft, or oidc */
    int      email_verified;
} ocd_direct_auth;

/* Per-channel reconnect cursor: replay messages with id > after_message_id. */
typedef struct { uint64_t channel_id; uint64_t after_message_id; } ocd_bf_cursor;

/* Where a password sign-in is on its way (see auth_stage below). */
#define OCD_WEB_NONE     0
#define OCD_WEB_SIGNIN   1
#define OCD_WEB_PASSWORD 2
#define OCD_WEB_SIGNUP   3
#define OCD_WEB_SECURITY 4   /* the second step's own page: set it up or turn it off */
#define OCD_AUTH_STAGE_NEW     0   /* as submitted: the writer checks the limiter */
#define OCD_AUTH_STAGE_READ    1   /* a reader fetches the credential */
#define OCD_AUTH_STAGE_CHECKED 2   /* back from the auth pool: the writer finishes */

typedef struct ocd_job {
    struct ocd_job *next;
    int            type;
    uint64_t       conn_id;   /* originating connection, echoed on the result */
    uint64_t       user_id;   /* the authenticated user (for SEND author / backfill auth) */
    /* Which state of the connection's this job's answer is for -- the net
     * thread's counter for it: a transfer's, a call join's -- echoed on every
     * result it gives, 0 for work that has none. A result for a transfer since
     * cancelled, or a join since left, is then known for what it is, and never
     * taken for the one after it (REQ-140, REQ-301). */
    uint32_t       gen;

    /* OPEN_DM: an encrypted DM (PRIVATE-DM.md), a new conversation each time. */
    uint8_t        e2e;

    /* AUTH */
    uint8_t        method;    /* OCW_AUTH_LOCAL / OCW_AUTH_OIDC / OCW_AUTH_SESSION */
    char          *token;     /* heap; the raw credential bytes (method-specific) */
    size_t         token_len; /* credential length (token has a trailing NUL too) */
    char           source[46];/* peer IP string, for per-source rate limiting ("" if none) */
    char          *proof;     /* heap; the verifier a browser sign-in carries (AUTH.md §8.2) */
    size_t         proof_len;
    char           auth_source[16];   /* AUTH: the source it names ("local", "relay"; "" none) */
    /* From the daemon's own sign-in pages (AUTH.md §8.10) rather than a frame:
     * which page (OCD_WEB_*), and for a sign-in or sign-up the PKCE challenge the
     * token it ends with is bound to. An AUTH job signs in or changes a password;
     * a REDEEM job signs up. */
    uint8_t        web;
    uint8_t        demo_invite;   /* REDEEM: `token` is central's signed demo invite */
    char           web_nonce[48];
    /* A password sign-in's path (AUTH.md §2): the writer checks the limiter, a
     * reader fetches the credential and its version, the auth pool checks the
     * password, and the writer mints the session if that version is still the
     * stored one. The stage says which of these the job is at. */
    int            auth_stage;              /* OCD_AUTH_STAGE_* */
    int            auth_ok;                 /* CHECKED: the password matched */
    uint64_t       auth_uid;                /* CHECKED: whose credential it was */
    uint64_t       auth_version;            /* CHECKED: which version of it */
    /* A password change, CHECKED: the new password's key, derived on the pool. */
    int            pw_derived;
    uint32_t       pw_mem;
    uint8_t        pw_salt[16];             /* OCD_PW_SALT_LEN */
    uint8_t        pw_hash[32];             /* OCD_PW_HASH_LEN */
    char          *email;     /* heap; INVITE_USER: the address the invite is bound to */
    /* INVITE_USER queued by central (central_invites.h): central's id for it, 32
     * lower-case hex digits, or empty for one a user asked for. Echoed on the result. */
    char           central_id[33];
    /* A passkey (AUTH.md §8.6): the trusted name it is for -- its relying party
     * and origin -- the ceremony's challenge, and what the browser answered,
     * each base64url: a credential id, client data, authenticator data, a
     * signature, an attestation object. */
    char           wa_rp[256], wa_origin[300], wa_challenge[48];
    char          *wa_cred, *wa_cd, *wa_ad, *wa_sig, *wa_att;
    /* AUTH from a direct connection's worker (heap, or NULL): the identity it
     * checked, in place of a token. */
    ocd_direct_auth *direct;

    /* REGISTER (create a local account; AUTH.md §2 — bootstrap / invite) */
    char          *username;  /* heap */
    char          *password;  /* heap */
    char          *display;   /* heap, or NULL: a demo visitor's display name (AUTH.md §8.12) */
    uint8_t        role;      /* OCW_ROLE_* for the new account (also SET_ROLE next) */
    uint16_t       uses;      /* INVITE_USER: how many may redeem it; 0 = no limit */
    uint32_t       mem_kib;/* Argon2id memory, KiB (0 -> the writer's, OCD_PW_MEM_KIB) */

    /* SET_ROLE (change a user's tenant role; ARCH-60). Actor is `user_id`.
     * Also carries the target for channel INVITE/REMOVE. */
    uint64_t       target_user_id;
    /* OPEN_GROUP_DM (REQ-056): the other participants. A small fixed array rather
     * than a heap list — the wire caps it at OCW_MAX_GROUP_DM, so there is nothing
     * to allocate and nothing to free. */
    uint64_t       group_uids[8];
    uint16_t       n_group_uids;
    uint8_t        dm_history;   /* ADD_TO_DM: OCW_DM_HISTORY_* */

    /* CREATE_CHANNEL */
    char          *ch_name;    /* heap */
    /* User groups (REQ-307-309). */
    uint64_t       group_id;
    char          *grp_handle, *grp_name, *grp_desc;   /* heap */
    uint64_t      *grp_uids;                            /* heap */
    uint16_t       n_grp_uids;
    /* GROUP_ADD_MEMBERS from usergroups.users.update: the people taken out in
     * the same change, before grp_uids are put in. */
    uint64_t      *grp_rm_uids;                         /* heap */
    uint16_t       n_grp_rm_uids;
    uint8_t        ch_is_public;

    /* STORE_IDENTITY (persist the TLS cert+key PEM) */
    char          *cert_pem;   /* heap */
    char          *key_pem;    /* heap */
    struct ocd_tls_state *tls_state;   /* heap: STORE_ACME_ACCOUNT, STORE_TLS_CERT */

    /* STORE_ENROLLMENT (ARCH-84): the enrollment keypair + audience + state. */
    char          *enroll_privkey;   /* heap */
    char          *enroll_audience;  /* heap */
    int            enroll_active;
    int            enroll_quiet;     /* fire and forget: no result comes back */

    /* REGISTER/UNREGISTER/PRUNE_DEVICE_TOKEN (ARCH-85). */
    char          *device_token;     /* heap */
    uint8_t        device_platform;  /* OCW_PUSH_APNS / OCW_PUSH_FCM */

    /* SET_PROFILE (REQ-240). Its own named fields, for the reason the
     * `hook_disabled` comment below gives: two of these used to ride `ch_name`
     * and `body`, which was survivable at two fields and is not at five — a
     * reader should not have to know that "ch_name" secretly means "title" for
     * one job type. All heap, all freed in job_free. */
    char          *pf_full_name;
    char          *pf_title;
    char          *pf_pronouns;
    char          *pf_phone;
    char          *pf_timezone;
    char          *pf_voice_id;   /* read-aloud's voice (REQ-292); "" keeps the current one */
    char          *pf_pronunciation;   /* how the name is said (REQ-240); "" clears it */

    /* Read-aloud (ARCH-111). LOOKUP reads message_id + user_id and needs the
     * model version to find a rendering made by THIS model; STORE and TOUCH
     * carry what the render worker produced. `tts_text` on a result is the
     * speakable form the daemon will hand the worker. */
    char          *tts_model_version;
    char          *tts_text;      /* TTS_PREVIEW: the sentence, said in tts_voice; NULL with
                                   * target_user_id: that person's pronunciation (REQ-240) */
    char          *tts_voices;    /* the engine's voice ids, comma separated */
    char          *tts_lang;      /* the language it speaks; picks the voice rules */
    char          *tts_blob_key;
    uint8_t        tts_handle[32];
    uint64_t       tts_seq;    /* TTS_LOOKUP/PREVIEW: the net thread's count, echoed */
    uint64_t       tts_bytes;
    uint32_t       tts_duration_ms;
    uint8_t        tts_voice;
    /* A WARMING job: the same cache probe, with nobody waiting for the answer.
     * The eight voices all audition with one sentence, so rendering it once per
     * voice at startup turns every later press of Play into a cache hit
     * (docs/details/READ-ALOUD.md §5). */
    uint8_t        tts_warm;

    /* The export of a video message (ARCH-135): attachment_id (the upload
     * fields, below), and the codecs' version (exp_version) the cache is keyed
     * by; STORE adds what the worker made. */
    char          *exp_version;
    char          *exp_blob_key;
    uint64_t       exp_bytes;
    uint32_t       exp_duration_ms;

    /* Agents and tokens: AGENT_CREATE's name, a token's name and scopes
     * (names separated by single spaces), TOKEN_REVOKE's token, and
     * TOKEN_LOOKUP's address. All heap. */
    char          *agent_name, *token_name, *token_scopes, *token_from;
    uint64_t       token_id;

    /* The MCP surface's reads and audit rows (OCD_JOB_MCP_*). Strings heap. */
    uint64_t       mcp_thread, mcp_before, mcp_after, mcp_since, mcp_until;
    uint8_t        mcp_has_before, mcp_has_after, mcp_has_since, mcp_has_until;
    uint16_t       mcp_limit;
    uint8_t        mcp_pub, mcp_priv, mcp_has_cursor;
    /* As a person through an AI client (AUTH.md §8.13), not an agent: DMs and
     * group DMs are theirs to read too, never an encrypted one. */
    uint8_t        mcp_person;
    double         mcp_rank;
    char          *mcp_query, *mcp_from;
    int            mcp_family;
    uint8_t        mcp_outcome;
    char          *mcp_action, *mcp_target, *mcp_detail;

    /* OCD_JOB_SCIM's request (heap). */
    ocd_scim_job  *scim;

    /* A person's AI clients (OCD_JOB_OAUTH_*). Strings heap. `via` on a SEND
     * or SEND_REPLY: the client a post came through, stored on the message. */
    char          *oa_client_id, *oa_name, *oa_uris, *oa_redirect, *oa_challenge, *oa_state, *oa_resource;
    char          *oa_request, *oa_code, *oa_verifier, *oa_refresh, *via;
    char          *oa_client_secret;   /* APP_OAUTH_ACCESS: an external app's client secret, if it sent one */
    char          *oa_user_scope;      /* OAUTH_BEGIN of an app: what it asks of the person approving (user_scope) */
    /* SEND, SEND_REPLY, EDIT: the message's Block Kit JSON (heap), checked;
     * on an EDIT, blocks_set 1 replaces them (NULL takes them away), 0 keeps. */
    char          *blocks;
    uint8_t        blocks_set;
    /* SEND, SEND_REPLY: the name and icon an app posts under
     * (chat:write.customize), heap, NULL for its own; the icon an emoji's
     * `:name:` or an https address. */
    char          *author_name, *author_icon;
    uint32_t       oa_lifetime;
    uint8_t        oa_approve, oa_all;
    uint64_t       oa_conn_id;

    /* Image previews (ARCH-137): PREVIEW_STORE's and PREVIEW_LOOKUP's
     * fields, with attachment_id. pv_keys and pv_mime are heap. */
    uint8_t        pv_rung;
    uint8_t        pv_count;
    uint32_t       pv_width, pv_height;
    char          *pv_keys[2];
    char          *pv_mime[2];
    uint32_t       pv_w[2], pv_h[2];
    uint64_t       pv_size[2];

    /* REACT (channel_id + message_id above); emoji is heap, op is add/remove. */
    char          *emoji;      /* heap */
    uint8_t        react_op;

    /* PIN (channel_id + message_id above); op is add/remove (REQ-230). */
    uint8_t        pin_op;

    /* UPDATE_CHANNEL (channel_id above): op + the new topic/name in ch_name. */
    uint8_t        chup_op;

    /* SAVE_ITEM (message_id above): add/remove, and with add the reminder
     * (REQ-283), 0 for none. */
    uint8_t        save_op;
    uint64_t       remind_at_ms;
    /* TODO_ADD / TODO_MARK / TODO_RENAME (channel_id, message_id above). */
    char          *todo_name, *todo_desc;   /* heap */
    uint16_t       todo_task;
    uint8_t        todo_done;
    /* SET_TODO: the op (OCW_TODO_*), the item (0 to add), its due time. */
    uint8_t        todo_op;
    uint64_t       todo_id, todo_due_ms;
    /* SET_WEBHOOK_STATE's desired state. Its own field rather than reusing
     * one of the *_op flags above: a reader should not have to know that "save_op"
     * secretly means "disabled" for a different job type. */
    uint8_t        hook_disabled;
    uint8_t        counted;      /* test hooks: counted in ocd_dbwriter_outstanding */
    /* Search filters (REQ-081) and the paging cursor (carried in
     * message_id). Parsed by the CLIENT via libs/octext/src/oct/searchq.c — the daemon receives
     * predicates, never a grammar to interpret. */
    char          *sq_from;      /* heap; "" or NULL = any */
    char          *sq_in;
    uint64_t       sq_channel;   /* one conversation by id, 0 for none (REQ-080) */
    uint8_t        sq_has;
    uint64_t       sq_after, sq_before;

    /* HISTORY: 0 pages backwards from message_id, 1 fetches AROUND it (ARCH-96). */
    uint8_t        hist_around;
    uint64_t       find_at_ms;  /* FIND_AT_TIME: the moment asked for */

    /* USAGE: how many UTC days, today included (1..OCW_USAGE_MAX_DAYS). */
    uint16_t       usage_days;

    /* SET_USER_MUTE: 1 mutes target_user_id, 0 unmutes. */
    uint8_t        mute_on;

    /* SET_BLOCK: 1 blocks target_user_id, 0 unblocks. SET_DM_PRIVACY: the value. */
    uint8_t        block_on;
    uint8_t        dm_privacy;

    /* SEARCH: query text is carried in body/body_len; this bounds the result.
     * `search_sort` is OCW_SEARCH_*, and `search_cursor_rank` the relevance
     * cursor's rank beside the id in message_id (protocol.h, ocw_search). */
    uint16_t       search_limit;
    uint8_t        search_sort;
    int64_t        search_cursor_rank;

    /* LOGOUT (revoke sessions; REQ-182). Actor is `user_id`; the token to revoke
     * (scope THIS) is carried in `token`/`token_len`. */
    uint8_t        scope;     /* OCW_LOGOUT_THIS / OCW_LOGOUT_ALL */

    /* SEND / EDIT / DELETE / SEND_REPLY */
    uint64_t       channel_id;
    uint64_t       message_id; /* target message for EDIT / DELETE */
    uint64_t       parent_id;  /* thread parent for SEND_REPLY / LIST_THREAD */
    uint8_t        also_channel; /* SEND_REPLY: also to the channel's main scroll (REQ-062) */
    /* MOVE_MESSAGE (REQ-053): message_id, channel_id the destination, parent_id
     * the destination thread (0 its top level), and whether to leave a line. */
    uint8_t        move_marker;
    uint64_t       sched_at_ms; /* SCHEDULE / UPDATE_SCHEDULED: when to send */
    uint8_t        act_filter;  /* LIST_ACTIVITY: OCW_ACTF_* (REQ-139) */
    char          *recipients;  /* SET_DRAFT with no channel (REQ-229); heap */
    uint64_t       draft_id;    /* SET_DRAFT: a named draft to replace or delete, 0 a new one */
    char          *draft_name;  /* SET_DRAFT: a named draft's name, NULL the composer's; heap */
    uint8_t        idem[OCD_IDEM_LEN];
    uint8_t       *body;      /* heap (SEND / EDIT new body) */
    size_t         body_len;
    /* SEND: attachment ids to link to this message (REQ-140). */
    uint64_t       attach_ids[OCW_MAX_ATTACH];
    uint16_t       n_attach;
    /* SEND: the forward source (REQ-057), 0/0 when not a forward. The client
     * sends only these two ids; the author, the excerpt and the attachment
     * count are resolved here from the row the daemon already holds, so a
     * client cannot assert who said what. */
    uint64_t       src_channel, src_message;

    /* Notification prefs (REQ-130/131). SET_NOTIFY_PREF uses channel_id + level;
     * SET_DND uses the dnd_* fields. */
    uint8_t        notify_level;
    uint32_t       snooze_minutes;   /* SET_SNOOZE: from now; 0 ends the pause.
                                      * SET_MUTE: the mute's minutes from now, 0
                                      * for no end (REQ-137) */
    int16_t        tz_offset_min;    /* SET_TZ_OFFSET: minutes east of UTC */
    /* SET_SCHEDULE (REQ-136). `sched_days` is heap when n_sched_days > 0. */
    uint8_t          sched_mode;
    int16_t          sched_tz_offset_min;
    uint16_t         sched_start_min, sched_end_min;
    ocw_schedule_day *sched_days;
    uint8_t          n_sched_days;
    /* Threads (REQ-062): LIST reads `thread_filter`; FOLLOW reads channel_id +
     * parent_id + `follow_on`; MARK_READ reads parent_id + message_id (0 = all). */
    uint8_t        thread_filter;
    uint8_t        follow_on;
    uint8_t        receipts_op;   /* OCD_JOB_READ_RECEIPTS: 0, 1, or OCW_RECEIPTS_ASK */
    /* SET_KEYWORDS / SET_PRIORITY (REQ-135), both heap and both wholesale. */
    char           **kw_terms;
    uint8_t          n_kw_terms;
    /* SEND / SEND_REPLY that posts a poll (REQ-225): its options, heap, and
     * OCW_POLL_* flags; n_poll_opts 0 is an ordinary message. VOTE reads
     * poll_picks (option indexes, none to withdraw). */
    char           **poll_opts;
    uint8_t          n_poll_opts;
    uint8_t          poll_flags;
    uint64_t         poll_close_at_ms;
    uint8_t          poll_picks[OCW_POLL_MAX_OPTIONS];
    uint8_t          n_poll_picks;
    uint64_t        *pri_people;
    uint8_t          n_pri_people;

    /* BACKFILL */
    ocd_bf_cursor  *cursors;   /* heap */
    size_t         n_cursors;

    /* Attachments (REQ-140). CREATE reads channel_id/user_id/idem + att_size +
     * filename/mime; FINALIZE + LOOKUP read attachment_id; FINALIZE also carries
     * the streamed size (att_size) and digest (att_sha256). */
    uint64_t       attachment_id;
    uint64_t       att_size;
    char          *filename;   /* heap */
    char          *mime;       /* heap */
    uint8_t        att_sha256[32];
    /* ATTACH_MEDIA_SET (REQ-162): the client-measured facts and the poster. */
    uint8_t        media_kind;
    uint32_t       media_duration_ms;
    uint16_t       media_width, media_height;
    uint64_t       media_poster_id;
    uint64_t       media_transcript_id;   /* a video message's transcript upload; its text in snip_text */
    /* ...or, for a snippet (REQ-226), its title, language and the first bytes
     * of its text for search. All heap. */
    char          *snip_title, *snip_lang;
    uint64_t       snip_new_id;   /* EDIT_SNIPPET: the new text's attachment */
    char          *snip_text;
    size_t         snip_text_len;

    /* Synced client settings. SET uses client_type + key + value (empty value
     * deletes); LIST uses client_type only. */
    char          *cs_client_type; /* heap */
    char          *cs_key;         /* heap */
    char          *cs_value;       /* heap */

    /* Self-service profile (REQ-020). SET_DISPLAY_NAME uses pf_name;
     * The password page uses pf_new_pw. */
    char          *pf_name;        /* heap */
    char          *pf_section;     /* SET_PROFILE_FIELD: the field's section, heap; NULL none */

    /* SET_REMINDER (REQ-283): `message_id` is the reminder's id (0 adds). */
    uint8_t        rem_op, rem_repeat;
    uint64_t       rem_user, rem_channel, rem_message, rem_at;
    char          *rem_text;       /* heap */

    /* SET_LINKIFIER: `message_id` is its id; op, position, pattern, address. */
    uint8_t        lk_op;
    uint16_t       lk_position;
    char          *lk_pattern, *lk_address;   /* heap */
    char          *pf_new_pw;      /* heap */

    /* UNFURL_STORE (REQ-222): the fetched preview for one URL of message_id.
     * All heap; the writer re-validates the message before storing. */
    char          *unf_url;
    char          *unf_title;
    char          *unf_descr;

    /* Storage maintenance pass inputs (ARCH-78). */
    uint64_t       maint_max_age_ms;  /* expire attachments older than this (0 = never) */
    uint64_t       maint_grace_ms;    /* never reclaim anything younger than this */
    uint32_t       maint_batch;       /* cap on rows reclaimed in one pass */
    uint32_t       audit_limit;       /* AUDIT_QUERY: rows per page */
    uint64_t       audit_before_ms;   /* AUDIT_QUERY: page backwards from here (0 = newest) */
    uint8_t        audit_family;      /* AUDIT_QUERY: only this family (0 = any); the action is in body */
    uint64_t       audit_actor;       /* AUDIT_QUERY: only this actor (0 = any) */
    /* LIST_FILES: the keyset cursor -- the created-at and id of the last row the
     * caller has, 0/0 for the first page (REQ-143). */
    uint64_t       files_before_ms, files_before_id;
    uint64_t       files_uploader;      /* LIST_FILES: one person's files only, 0 anyone's */
    uint64_t       audit_max_age_ms;  /* STORAGE_MAINT: age out audit entries past this */
    uint32_t       maint_widget_days; /* STORAGE_MAINT: end the widget chats idle this long (0 = keep) */
    uint32_t       maint_rec_days;    /* STORAGE_MAINT: delete calls' recordings this old (0 = keep) */
    uint32_t       maint_retention_days; /* STORAGE_MAINT: delete messages and calls this old (REQ-250; 0 = keep) */
    int            maint_evict;       /* also evict oldest under pressure (REQ-215) */
    /* STT_PREP (ARCH-112): the segment this answers, and its mode. */
    uint64_t       stt_req;
    uint8_t        stt_mode;
    /* CALL_AUTH (REQ-301/302): what is being asked -- OCD_CALL_OP_* -- and the
     * users to invite, heap. */
    uint8_t        call_op;
    uint64_t      *call_uids;
    uint16_t       n_call_uids;
    uint8_t        call_key[OCW_CALL_DEVICE_KEY_LEN];   /* a join's device key, echoed */
    uint8_t        call_codecs;                        /* a join's decodable codecs, echoed */
    /* CALL_START / CALL_LOG: the call, its subject (heap), the change. */
    uint64_t       call_id;
    char          *call_subject;
    uint8_t        call_log, call_reason, call_event;
    /* RECORDING_START / _STOP: the spool (heap), the cap, the recording. */
    char          *call_spool;
    uint64_t       call_cap_bytes;
    uint64_t       rec_id;
    uint8_t        rec_failed;
    /* CALL_HISTORY, CALL_DETAIL, CALL_DELETE. */
    uint64_t       call_before_ms;
    uint16_t       call_limit;
    uint32_t       call_line_from;
    uint8_t        call_del_what;
    uint64_t       call_del_id;
    /* CALL_TRANSCRIPT: the language (heap) and the lines (heap, each text heap). */
    /* The web widget: a visitor's own post (the visitor, set by the loop's
     * widget path alone), and WIDGET_SESSION's and WIDGET_POLL's fields. */
    uint64_t       widget;
    uint8_t        wg_create;
    uint8_t        wg_token[32];
    char          *wg_origin;
    uint64_t       wg_after;
    /* WIDGET_SESSION: the site's token for who the visitor is, or the name and
     * address it gave itself (each heap, NULL when not given). */
    char          *wg_id_token, *wg_name, *wg_email;
    uint8_t        sc_scope;       /* CREATE_SEARCH_CHANNEL: OCW_SEARCH_SCOPE_* */
    char          *tr_lang;
    struct ocd_transcript_line *tr_lines;
    size_t         n_tr_lines;
    size_t         tr_checked; /* CALL_TRANSCRIPT: lines before it already passed a content check (DLP.md); the writer ignores it */
    /* TRANSCRIPT_POST: where the told part starts, whether notes are wanted
     * first, and the notes (heap). */
    uint32_t       tr_from;
    uint8_t        tr_want_notes;
    char          *tr_notes;
    /* ALERT_* (REQ-263): heap strings; the entry acknowledged. */
    char          *alert_key, *alert_message;
    uint64_t       alert_id;
    /* SUMMARY_LOOKUP (REQ-310): the request as sent, and the version current
     * summaries are built with (heap). SUMMARY_STORE: the worker's batch,
     * borrowed -- the worker waits on it until the writer is done. */
    uint32_t       sum_req;
    uint8_t        sum_scope;
    uint64_t       sum_start, sum_end;
    uint64_t       sum_root;       /* OCW_SUM_THREAD: the thread's root */
    uint64_t       sum_attachment;   /* OCW_SUM_FILE: the file */
    int            sum_tz;
    int64_t        sum_row;
    uint64_t       sum_notice;
    char          *sum_version;
    /* RECAP_SET (REQ-310): the recap, whole. */
    ocw_recap      recap;
    struct ocd_sum_batch *sum_batch;
    /* SET_PROFILE_FIELD: OCW_PROFILE_FIELD_SET/DELETE, the kind, the position. */
    uint8_t        pfd_op, pfd_kind;
    uint16_t       pfd_position;
    uint64_t       ooo_start, ooo_end;   /* SET_OUT_OF_OFFICE */
    /* Outgoing webhooks (OCD_JOB_OUTWH_*). owh_url, owh_events and owh_reason
     * heap. */
    char          *owh_url, *owh_events, *owh_reason;
    uint16_t       owh_n_channels, owh_limit;
    uint64_t       owh_channels[OCW_OUTWH_MAX_CHANNELS];
    uint8_t        owh_secret[OCD_OUTWH_SECRET_LEN];
    uint8_t        owh_verified, owh_enabled, owh_ok;
    uint8_t        owh_app;      /* OUTWH_DONE: owh_delivery is an app's (app_deliveries) */
    uint64_t       owh_id, owh_delivery;
    /* ATTACH_CREATE, SET_ALT_TEXT: an image's description (heap; "" for none). */
    char          *alt;

    /* CREATE_CHANNEL: the topic and description it is made with (heap; "" for none). */
    char          *ch_topic, *ch_descr;

    /* A channel's bookmarks: which, where to, and its title and address (heap). */
    uint64_t       bm_id;
    uint16_t       bm_position;
    uint8_t        bm_as_tab;
    /* EMAIL_DONE: an outbox row, its tries, its state (OCD_EMAIL_STATE_*) and when
     * it is next due; EMAIL_LINK: what (OCD_EMAIL_LINK_*) of whom; and, on an
     * invitation, that its mail is not to be sent (the demo's limit). */
    uint64_t       mail_row, mail_due_ms;
    int            mail_attempts, mail_state, mail_what;
    char           mail_address[256];
    uint8_t        mail_withheld;
    uint8_t        mail_op, mail_policy;       /* MAIL_ADDRESS */
    char          *mail_allow;
    /* MAIL_POST: the address's hash, who wrote, the files already in the store. */
    uint64_t       mail_ticket;
    uint8_t        mail_hash[32];
    char           mail_from[256], mail_name[300];
    struct ocd_mail_file *mail_files;
    int            n_mail_files;
    ocw_email_prefs email_prefs;
    char           device[96];     /* AUTH: what the device calls itself (HELLO's client_info) */
    char          *bm_title, *bm_address;

    /* LIST_FILES: a search over names and types (heap; "" or NULL for none). */
    char          *files_name;
    uint8_t        conv_close;   /* SET_CLOSED: 1 closes, 0 opens */
    uint8_t        dmc_agree;   /* DMCONV_ANSWER: 1 agrees, 0 declines */

    /* File folders (OCD_JOB_*_FILE_FOLDER*). fld_name heap. LIST_FILES:
     * files_folder_id, a folder of the asker's, in place of the channel. */
    uint8_t        fld_op;
    uint16_t       fld_position;
    uint64_t       fld_id;
    char          *fld_name;
    uint64_t       files_folder_id;

    /* A channel's feeds (OCD_JOB_*FEED*). Strings and feed_posts heap. */
    uint8_t        feed_op, feed_outcome;
    uint16_t       feed_limit;
    uint64_t       feed_id;
    char          *feed_url, *feed_title, *feed_etag, *feed_lm, *feed_last_item;
    char         **feed_posts;          /* oldest first */
    int            feed_n_posts, feed_more;

    /* OCD_JOB_WEBAPI*: the method (ocd_webapi_method_id), the arguments and
     * the token's scopes (heap); wa_base the workspace's "https://<host>";
     * wa_idem the Idempotency-Key sent, if any. */
    uint16_t                 wa_method;
    struct ocd_webapi_args  *wa_args;
    char                    *wa_scopes, *wa_base, *wa_idem;
    uint8_t                  wa_bot;   /* the token is an app's bot's (docs/details/APPS.md §4) */
    uint8_t                  wa_user;  /* the token is an app's user token: it acts as its person (APPS.md §4) */
    /* An app's response to a run by this person (APPS.md §6): an ephemeral
     * goes to them wherever they ran it, the bot a member there or not. */
    uint64_t                 wa_respond;

    /* OCD_JOB_APP_*: a package (heap), the upload or install named, a
     * delegate key or fingerprint (heap), a switch. */
    uint8_t                 *app_pkg;
    size_t                   app_pkg_len;
    uint64_t                 app_pending_id, app_install_id;
    char                    *app_text;
    uint8_t                  oa_app;   /* OAUTH_BEGIN: an app's install (oauth.h, OCD_APP_AUTHORIZE_PATH) */
    uint8_t                  app_on;
    /* APP_ICON: the stored icon's sha256 (app_text its storage key,
     * app_pkg_len its size, target_user_id the bot). */
    uint8_t                  app_sha[32];
    char                     app_trigger[48];   /* APP_RUN, APP_ACTION, APP_VIEW_SUBMIT */
    uint16_t                 app_block;         /* APP_ACTION */
    int16_t                  app_el;
    uint8_t                  app_surface;
    uint32_t                 app_request;       /* APP_OPTIONS: the client's number for it */
} ocd_job;

/* What a run delivered to an app is (ocd_job.app_on, ocd_dbres.app_on): a
 * command or shortcut (OCW_APP_RUN_*), or an interaction. */
enum { OCD_APP_ON_ACTION = 3, OCD_APP_ON_SUBMIT = 4, OCD_APP_ON_CLOSED = 5, OCD_APP_ON_OPTIONS = 6 };

/* CALL_AUTH's question: who of call_uids may be invited to call_id (CALLS.md
 * §1) -- each an account that is on and not a visitor. */
enum { OCD_CALL_OP_INVITE = 1 };

/* Apps' slash commands and shortcuts (APPS.md §6): where a run's response_url
 * points, under the workspace's address; how long its trigger_id is good. */
#define OCD_APP_RESPONSE_PREFIX "/apps/response/"
#define OCD_APP_TRIGGER_MS      3000u

/* --- Results (writer -> net thread) ------------------------------------- */

enum { OCD_RES_AUTH_OK = 1, OCD_RES_AUTH_ERR = 2, OCD_RES_SEND_OK = 3,
       OCD_RES_SEND_ERR = 4, OCD_RES_BACKFILL_OK = 5,
       OCD_RES_REGISTER_OK = 6, OCD_RES_REGISTER_ERR = 7,
       OCD_RES_SETROLE_OK = 8, OCD_RES_SETROLE_ERR = 9,
       OCD_RES_LOGOUT_OK = 10, OCD_RES_LOGOUT_ERR = 11,
       OCD_RES_EDIT_OK = 12, OCD_RES_EDIT_ERR = 13,
       OCD_RES_DELETE_OK = 14, OCD_RES_DELETE_ERR = 15,
       OCD_RES_CHANNEL_INFO = 16, OCD_RES_CHANNEL_ERR = 17,
       OCD_RES_CHANNEL_LIST = 18, OCD_RES_USER_LIST = 19,
       OCD_RES_INVITE_OK = 20, OCD_RES_INVITE_ERR = 21,
       OCD_RES_USER_UPDATED = 22, OCD_RES_USER_ERR = 23,
       OCD_RES_REACTION_OK = 24, OCD_RES_REACTION_ERR = 25, OCD_RES_REACTIONS = 26,
       OCD_RES_REPLY_OK = 27, OCD_RES_REPLY_ERR = 28, OCD_RES_THREAD = 29,
       OCD_RES_SEARCH = 30, OCD_RES_IDENTITY = 31, OCD_RES_OK = 32,
       OCD_RES_TYPING = 33,
       /* Attachments. CREATED: a minted pending row + storage key (net thread
        * opens the blob). ATTACH_OK: an upload finalized. ATTACH_META: an
        * authorized download's pointer + metadata. ATTACH_ERR: err_code. */
       OCD_RES_ATTACH_CREATED = 34, OCD_RES_ATTACH_OK = 35,
       OCD_RES_ATTACH_META = 36, OCD_RES_ATTACH_ERR = 37,
       /* Webhooks. CREATED: a minted token for a client. POSTED: a message
        * posted via HTTP (carries SEND-style broadcast fields). ERR: err_code. */
       OCD_RES_WEBHOOK_CREATED = 38, OCD_RES_WEBHOOK_POSTED = 39,
       OCD_RES_WEBHOOK_ERR = 40, OCD_RES_WEBHOOK_LIST = 41,
       OCD_RES_WEBHOOK_DELETED = 42,
       /* Notification prefs snapshot (also a sync push); ERR on a bad set. */
       OCD_RES_NOTIFY_PREFS = 43, OCD_RES_NOTIFY_ERR = 44,
       /* Who may be invited to a call (CALL_AUTH) / a call request refused. */
       OCD_RES_CALL_AUTH = 45, OCD_RES_CALL_ERR = 46,
       /* Synced client settings bucket snapshot (also fanned as a device-sync push). */
       OCD_RES_CLIENT_SETTINGS = 47,
       /* Profile change ok (display name fanned tenant-wide; also the self ack for a
        * password change) / denied (bad old password, etc.). */
       OCD_RES_PROFILE_UPDATED = 48, OCD_RES_PROFILE_ERR = 49,
       /* Storage keys whose bytes the net thread should hand to the transfer
        * pool for deletion (ARCH-78). */
       OCD_RES_STORAGE_MAINT = 51,
       OCD_RES_STORAGE_STATUS = 52, OCD_RES_STORAGE_ERR = 53,
       OCD_RES_AUDIT_PAGE = 54, OCD_RES_AUDIT_ERR = 55,
       /* A read cursor advanced (REQ-090 seen-by): fan the acker's new cursor to
        * the channel's members + backfill the acker with the others' cursors. */
       OCD_RES_READ_CURSOR = 50, OCD_RES_ENROLLMENT = 56,
       /* Device-token register/unregister acknowledged / rejected (ARCH-85). */
       OCD_RES_DEVICE_TOKEN_OK = 57, OCD_RES_DEVICE_TOKEN_ERR = 58,
       /* Pins (REQ-230). PIN_OK fans out to the channel's members; PINS is the
        * channel's pinned-message list; PIN_ERR carries err_code. */
       OCD_RES_PIN_OK = 59, OCD_RES_PIN_ERR = 60, OCD_RES_PINS = 61,
       /* A channel's member roster / its shared files; ERR carries err_code. */
       OCD_RES_MEMBER_LIST = 66, OCD_RES_FILE_LIST = 67, OCD_RES_LIST_ERR = 68,
       OCD_RES_SAVED_OK = 69, OCD_RES_SAVED_LIST = 70, OCD_RES_ACTIVITY = 71,
       OCD_RES_INVITE_LIST = 72, OCD_RES_INVITE_REVOKED = 73,
       OCD_RES_PROFILE_INFO = 74, OCD_RES_FILE_CHANNELS = 75,
       OCD_RES_SESSION_LIST = 76, OCD_RES_EMOJI_LIST = 77,
       /* One draft — fanned to the user's OTHER connections as a device sync
        * (ARCH-101) — and the full list for the connection that asked. */
       OCD_RES_DRAFT = 78, OCD_RES_DRAFTS = 79,
       /* One scheduled row (list entry and push) and the list terminator. FIRED
        * carries the messages the sweep actually delivered, which the net thread
        * broadcasts exactly as it would an ordinary send. */
       OCD_RES_SCHEDULED = 80, OCD_RES_SCHEDULED_LIST = 81, OCD_RES_SCHED_FIRED = 82,
       /* The pause's new end instant, to that user's own connections (REQ-278).
        * The net thread also re-broadcasts their presence, because the FACT that
        * they are paused is public even though this instant is not. */
       OCD_RES_SNOOZE = 83,
       /* The schedule as stored, and the two alert lists — both self-only, both
        * fanned to every one of the user's connections like NOTIFY_PREFS. */
       OCD_RES_SCHEDULE = 84, OCD_RES_ALERT_PREFS = 85,
       /* The aggregated thread list, and the ack for a follow/read change —
        * which carries the ONE row that changed, so a client folds it without
        * re-listing (the shape DRAFT already uses). */
       OCD_RES_THREAD_LIST = 86, OCD_RES_THREAD_ONE = 87,
       /* A stored link unfurl to fan out (REQ-222): message/channel ids,
        * unf_* strings, and `members` for the recipients. */
       OCD_RES_UNFURL_STORED = 88,
       /* ATTACH_MEDIA_SET accepted (attachment_id), or refused (err_code). */
       OCD_RES_MEDIA_OK = 89, OCD_RES_MEDIA_ERR = 90,
       /* Read-aloud (ARCH-111): what to do about one AUDIO_GET -- serve the
        * stored rendering, render it first, or refuse (err_code). */
       OCD_RES_TTS_META = 91, OCD_RES_TTS_ERR = 92,
       /* Voice input (ARCH-112): the STT_PREP answer -- err_code 0 and the
        * member names, or the refusal. stt_req names the segment. */
       OCD_RES_STT_PREP = 93,
       /* A call's message in the conversation it was started from (CALLS.md
        * §1), changed as the call is renamed or ends: the SEND-shaped fields
        * and `members`, which the net thread sends as MSG_EDITED. */
       OCD_RES_CALL_EVENT = 94,
       /* A channel's description: the answer to a fetch (to the asker only) and,
        * with ch_fanout, the announcement of a change (to every member). The
        * text rides `body`/`body_len`. */
       OCD_RES_CHANNEL_DESCRIPTION = 95,
       /* User groups (REQ-307-309). LIST answers the asker with `groups`;
        * CHANGED and DELETED are pushed to everyone signed in (groups[0], or
        * group_id), with `mchan`/`mchg` saying who gained or lost a channel by
        * it; ERR answers the actor with err_code. */
       OCD_RES_GROUP_LIST = 96,
       OCD_RES_GROUP_CHANGED = 97,
       OCD_RES_GROUP_DELETED = 98,
       OCD_RES_GROUP_ERR = 99,
       /* Mark unread (REQ-235): the reader's own cursor moved, backwards as
        * likely as forwards. Sent to every connection of user_id as a
        * READ_CURSOR naming them, so each of their devices resets its count; the
        * channel's other members are not told -- having seen a message stays
        * true. */
       OCD_RES_OWN_READ_CURSOR = 100,
       OCD_RES_TLS_STATE = 101,
       /* The daemon's own sign-in pages (AUTH.md §8.10): done -- `body` the ID
        * token for a sign-in or sign-up, empty for a password change -- or
        * refused, `err_code` why. */
       OCD_RES_WEB_OK = 102, OCD_RES_WEB_ERR = 103,
       /* Critical failures (REQ-263): the counts, to every owner and admin
        * connected (conn_id 0) or to the one that asked; the entries; a
        * refusal (err_code). */
       OCD_RES_ALERTS_SUMMARY = 104, OCD_RES_ALERTS = 105, OCD_RES_ALERTS_ERR = 106,
       /* A rendering's row has been written (ARCH-111): `tts_handle`. Until this
        * comes the net thread answers lookups for it from memory. */
       OCD_RES_TTS_STORED = 107,
       /* RESTORE: the message whole again -- author, time, body, attachments,
        * the members to tell -- or refused (err_code). */
       OCD_RES_RESTORE_OK = 108, OCD_RES_RESTORE_ERR = 109,
       /* A page's password was right and the account has a second step: no token
        * yet. `user_id`, `step_version`, and a password change's new key. */
       OCD_RES_WEB_STEP2 = 110,
       /* The second step's page, past its password: `step_version`, and either
        * the account has one (`step_pw` 1) or a new secret waits for its first
        * code, `body` its base32. */
       OCD_RES_WEB_SECURITY = 111,
       /* A reset link made: `user_id` the account, `body` the token, hex. */
       OCD_RES_CREDENTIAL_RESET = 112,
       /* SUMMARY: the answer to a SUMMARIZE (sum_status, sum_body); SUMMARY_NEED:
        * nothing stored yet -- the span, for the worker to build. */
       OCD_RES_SUMMARY = 113, OCD_RES_SUMMARY_NEED = 114,
       /* The summary queue moved: `sum_places` holds where each request in it
        * now is (also on a SUMMARY the queue moved with). On a QUEUE that was
        * refused because the queue is full, `sum_status` is UNAVAILABLE. */
       OCD_RES_SUMMARY_QUEUE = 115,
       /* Every request that was waiting when summaries failed to come up, in
        * `sum_places`, now deleted: each is told summaries are unavailable. */
       OCD_RES_SUMMARY_FAILALL = 116,
       /* Polls (REQ-225). POLL: a vote landed; rpoll[0] is the tally with the
        * voter's own selection, `user_id` the voter, `members` the
        * conversation. POLL_VOTERS: `pvoters` for the asker. POLL_ERR: either
        * refused, err_code saying why. */
       OCD_RES_POLL = 117, OCD_RES_POLL_VOTERS = 118, OCD_RES_POLL_ERR = 119,
       /* The author changed a poll: rpoll[0] for the conversation, nobody's
        * selection in it. */
       OCD_RES_POLL_EDITED = 120,
       /* A to-do list changed: rtodo is its state, for the conversation's
        * members; or refused, OCD_RES_TODO_ERR, to the asker with message_id. */
       OCD_RES_TODO = 136, OCD_RES_TODO_ERR = 137,
       /* A notice the workspace's own sender posted (its welcome, a member
        * joined, a channel made or changed, a person added or given a role):
        * the SEND-shaped fields and `members`, broadcast as an ordinary
        * message. Chained onto the answer of the job that caused it. */
       OCD_RES_NOTICE = 121,
       /* Whether user_id shares their read receipts (rc_share): to the asker
        * (rc_asked), or to every device of theirs when it changed. */
       OCD_RES_READ_RECEIPTS = 122,
       /* A roster row everyone connected is told (its `ulist`, with `joined`),
        * and nothing else: the workspace's own sender, made by this job. */
       OCD_RES_ROSTER_ROW = 123,
       /* A message folded or opened (message_id, save_op): to every
        * connection of user_id. */
       OCD_RES_COLLAPSED = 124,
       /* A message, or a thread, moved (REQ-053): MESSAGE_MOVED to both
        * channels' members, and the moved rows to the destination's. */
       OCD_RES_MESSAGE_MOVED = 125, OCD_RES_MOVE_ERR = 126,
       /* FOUND_AT_TIME to the asker: channel_id, parent_id, message_id (0 for
        * none), server_time, and found_exact. */
       OCD_RES_FOUND_AT_TIME = 127,
       /* The usage figures (`usage`) to the asker, or why not (err_code). */
       OCD_RES_USAGE = 128, OCD_RES_USAGE_ERR = 129,
       /* Everyone user_id has muted (mu_ids), to every connection of theirs. */
       OCD_RES_MUTED_USERS = 130,
       OCD_RES_SEARCH_EXCLUDED = 171,   /* se_ids: what user_id leaves out of search */
       /* Whom user_id blocks (bl_ids) and their dm_privacy (bl_privacy), to every
        * connection of theirs; the workspace's blocks (blk_entries) to an admin,
        * or why not (err_code). */
       OCD_RES_BLOCKS = 131, OCD_RES_BLOCK_LIST = 132, OCD_RES_BLOCK_LIST_ERR = 133,
       /* The workspace's profile fields (pfd): to conn_id, or to everyone
        * signed in when they changed (ch_fanout). */
       OCD_RES_PROFILE_FIELDS = 134,
       /* A reminder fired: user_id's, on message_id in channel_id, at
        * server_time; saved_at and remind_at the item's. To that person's
        * connections and their devices' push. A chain, one per reminder; an
        * empty one (user_id 0) when none was due. */
       OCD_RES_REMINDER_DUE = 135,
       /* EXPORT_LOOKUP's answer (ARCH-135): `exp_cached` says the copy is stored,
        * described by exp_blob_key/exp_bytes/exp_duration_ms; otherwise
        * exp_src_key/exp_src_size is the video to transcode. EXPORT_ERR carries
        * err_code. attachment_id is echoed either way. */
       OCD_RES_EXPORT_META = 138, OCD_RES_EXPORT_ERR = 139,
       /* A call's row made (OCD_JOB_CALL_START): call_id, server_time its start,
        * call_uids the invitees taken; and when it was started from a
        * conversation, the message it left there -- the SEND-shaped fields and
        * `members` -- which the net thread broadcasts with kind
        * OCW_MSG_KIND_CALL. */
       OCD_RES_CALL_STARTED = 140,
       /* An answer the writer encoded whole (frame/frame_len), for the asker:
        * CALL_HISTORY_PAGE or CALL_PAGE. */
       OCD_RES_CALL_FRAME = 141,
       /* A call's transcript or recording deleted: call_id, call_del_what,
        * call_del_id; `members` the call's invitees, who are told; `reclaim`
        * what bytes go. */
       OCD_RES_CALL_DELETED = 142,
       /* A recording's row made: call_id, rec_id, user_id who started it. */
       OCD_RES_RECORDING_STARTED = 143,
       /* The recordings to process: rec_ids and rec_spools, n_recs of each. */
       OCD_RES_RECORDINGS_PENDING = 144,
       /* A recording made: the message carrying it in the call's chat, the
        * SEND-shaped fields with its attachment, and `members`. */
       OCD_RES_RECORDING_DONE = 145,
       /* Who people in a recording are: call_id, rec_people (n_rec_people). */
       OCD_RES_REC_PEOPLE = 146,
       /* Image previews (ARCH-137): a rung to serve (pv_key, pv_size, pv_w,
        * pv_h, pv_mime, pv_rung), or why not (err_code); and a store done. */
       OCD_RES_PREVIEW_META = 147, OCD_RES_PREVIEW_ERR = 148, OCD_RES_PREVIEW_STORED = 149,
       /* Agents and tokens: a token minted (user_id the agent, message_id the
        * token's id, session_token its bytes, shown once; ulist the agent's
        * roster row when it was just created); an agent's token list
        * (user_id, ptokens); a refusal (err_code); and a token found
        * (user_id its agent, message_id its id, tok_scopes). */
       OCD_RES_AGENT_TOKEN = 150, OCD_RES_TOKEN_LIST = 151, OCD_RES_AGENT_ERR = 152,
       OCD_RES_TOKEN_PRINCIPAL = 153,
       /* The MCP surface: an agent's conversations (mcp_chans), and a page of
        * messages (mcp_rows, in id order, with mcp_more_older / mcp_more_newer,
        * and mcp_newest_kept when it was read backwards). */
       OCD_RES_MCP_CHANNELS = 154, OCD_RES_MCP_MESSAGES = 155,
       /* A person's AI clients (OCD_JOB_OAUTH_*): what each job above answers. */
       OCD_RES_OAUTH_CLIENT = 156, OCD_RES_OAUTH_PAGE = 157, OCD_RES_OAUTH_REDIRECT = 158,
       OCD_RES_OAUTH_NEED_FETCH = 159, OCD_RES_OAUTH_TOKENS = 160, OCD_RES_OAUTH_ERR = 161,
       OCD_RES_OAUTH_APPROVAL = 162, OCD_RES_OAUTH_DECIDED = 163, OCD_RES_OAUTH_LIST = 164,
       /* Outgoing webhooks: a creation may be checked (owh_url, owh_events,
        * owh_channels, and owh_secret, new); one saved (message_id its id,
        * owh_secret, shown once); the list (owh_rows); a refusal (err_code);
        * deliveries due (owh_due); a delivery's outcome written (owh_disabled
        * when it turned its webhook off). */
       OCD_RES_OUTWH_CHECK = 165, OCD_RES_OUTWH_SECRET = 166, OCD_RES_OUTWH_LIST = 167,
       OCD_RES_OUTWH_ERR = 168, OCD_RES_OUTWH_DUE = 169, OCD_RES_OUTWH_DONE = 170,
       OCD_RES_ALT_TEXT = 172, OCD_RES_ALT_TEXT_ERR = 173,
       OCD_RES_BOOKMARKS = 174, OCD_RES_BOOKMARK_ERR = 175,
       OCD_RES_MESSAGE_VERSIONS = 176, OCD_RES_MESSAGE_VERSIONS_ERR = 177,
       OCD_RES_REMINDERS = 178, OCD_RES_REMINDER_ERR = 179,
       OCD_RES_DELETED_FILES = 180, OCD_RES_RESTORE_FILE_ERR = 181,
       OCD_RES_LINKIFIERS = 182, OCD_RES_LINKIFIER_ERR = 183,
       OCD_RES_CONV_CLOSED = 184,
       OCD_RES_DMCONV = 185,
       /* One to-do item changed (OCD_JOB_SET_TODO): `todo_item`, for every
        * connection of user_id. */
       OCD_RES_TODO_ITEM = 186,
       /* The daily recap: `recap` for user_id (to every connection of theirs when
        * recap_all, else to conn_id); RECAP_QUEUED: `recap_queued` requests made. */
       OCD_RES_RECAP = 187, OCD_RES_RECAP_QUEUED = 188,
       /* A person's file folders (folders), and a refusal (err_code). */
       OCD_RES_FILE_FOLDERS = 189, OCD_RES_FOLDER_ERR = 190,
       /* A SCIM answer: scim_status and the JSON in body; with scim_fanout, an
        * account deactivated or brought back, as USER_UPDATED (user_id, role,
        * disabled), for its connections and every roster. */
       OCD_RES_SCIM = 191,
       /* TRANSCRIPT_POST: the lines for notes (body, NUL-terminated; call_id,
        * author_id the poster, tr_from); the message posted, as
        * RECORDING_DONE's. */
       OCD_RES_TRANSCRIPT_LINES = 200, OCD_RES_TRANSCRIPT_POSTED = 201,
       /* WIDGET_SESSION's and WIDGET_POLL's answers: the messages one JSON
        * object a line in `body` (message_id the last one's id, 0 for none).
        * OPENED: the chat of author_id goes in channel_id (0: nowhere), its own
        * when wg_private, and opens with `body` (none when it is open already,
        * at message_id). */
       OCD_RES_WIDGET_SESSION = 210, OCD_RES_WIDGET_MESSAGES = 211, OCD_RES_WIDGET_OPENED = 212,
       /* A search channel made or its query changed: ch_* and sc_* for
        * CHANNEL_INFO and SEARCH_CHANNEL_INFO, to `members`. */
       OCD_RES_SEARCH_CHANNEL = 220,
       /* A channel's feeds (feeds), a refusal (err_code), the feeds due (feed_due). */
       OCD_RES_CHANNEL_FEEDS = 221, OCD_RES_FEED_ERR = 222, OCD_RES_FEEDS_DUE = 223,
       /* FILE_ACCESS's answer, and its refusal (err_code). */
       OCD_RES_FILE_ACCESS = 224, OCD_RES_FILE_ACCESS_ERR = 225,
       OCD_RES_SNIPPET_EDITED = 226,
       OCD_RES_SIDEBAR_SUGGESTIONS = 227,
       OCD_RES_EMAIL_OWED = 228, OCD_RES_EMAIL_PREFS = 229,
       OCD_RES_MAIL_ADDRESS = 230, OCD_RES_MAIL_POSTED = 231, OCD_RES_MAIL_REFUSED = 232,
       /* An HTTP API call's answer: wa_status and the JSON in wa_body; wa_ok,
        * wa_target (a conversation as "#name") and wa_detail (ids and counts,
        * never text) for its audit row. */
       OCD_RES_WEBAPI = 233, OCD_RES_WEBAPI_UPLOAD = 234,
       /* Apps: the installs and uploads waiting (apps); on an approval, the
        * install's secrets, shown once (app_bot_token, app_level_token,
        * app_signing_secret) and app_install_id. The delegate keys
        * (app_delegates). A refusal: err_code and the reason (app_err). */
       OCD_RES_APPS = 235, OCD_RES_APP_DELEGATES = 236, OCD_RES_APP_ERR = 237, OCD_RES_APP_CODE = 238,
       OCD_RES_APP_OAUTH = 239,
       /* A message one person sees, never stored (chat.postEphemeral):
        * user_id whom, channel_id where, author_id by, server_time,
        * parent_id the thread or 0, message_id its id, body. */
       OCD_RES_EPHEMERAL = 240,
       OCD_RES_APP_SOCK_DUE = 241,
       /* OCD_JOB_APP_COMMANDS_LIST: channel_id and app_cmds. */
       OCD_RES_APP_COMMANDS = 242,
       /* OCD_JOB_APP_RUN: to deliver to app_install_id, whose bot is
        * app_bot_id and name app_name -- by socket (app_socket) as app_json,
        * or posted to app_redirect as the form app_form signed with
        * app_signing_secret; app_on its OCW_APP_RUN_* kind; user_id who ran
        * it, in channel_id (parent_id its thread), app_response_id its
        * response_url's row; app_can_post whether its bot may post there. */
       OCD_RES_APP_RUN = 243,
       /* OCD_JOB_APP_RESPOND: wa_status and wa_body, the response_url's
        * answer; when it is to be shown, app_bot_id says it, as an ephemeral to
        * user_id or (app_can_post) a post, in channel_id ("C"/"D" prefix in
        * app_code), in the thread app_redirect (a ts, or NULL), the response's
        * text in app_json. */
       OCD_RES_APP_RESPOND = 244,
       /* A view for user_id to show or change: app_on the OCW_APP_VIEW_* op,
        * message_id the view, app_install_id, app_bot_id and app_name whose,
        * app_json the view's JSON, app_form the errors (ERRORS). conn_id, when
        * set, is the only connection told (APP_HOME). */
       OCD_RES_APP_VIEW = 245,
       /* OCD_JOB_APP_SVC: app_on the op, app_json the answer (heap), or
        * rt_rows (RT_LIST). */
       OCD_RES_APP_SVC = 246,
       /* OCD_JOB_APP_HOOK_ROTATE: app_install_id's address, once, in app_redirect. */
       OCD_RES_APP_HOOK = 247,
       /* OCD_JOB_APP_LINKS, _LINK_REVOKE: app_links. */
       OCD_RES_APP_LINKS = 248,
       /* An external select's options for connection conn_id's request
        * app_response_id: app_json the app's answer, or app_err why none. */
       OCD_RES_APP_OPTIONS = 249,
       /* OCD_JOB_APP_GRANTS, _GRANT_REVOKE: app_grants, user_id's. */
       OCD_RES_APP_GRANTS = 250 };

/* An in-workspace app as its runtime loads it (OCD_APPSVC_RT_LIST). Heap strings. */
typedef struct ocd_apprt_row {
    uint64_t install, bot_user_id, token_id;
    uint8_t  runtime_on, quarantined;
    char    *name, *scopes, *manifest, *entry, *source;
    size_t   source_len;
    char     digest[65];         /* the package's, hex: a change means load again */
} ocd_apprt_row;

/* A person's connection to a provider an app names (OCD_RES_APP_LINKS). */
typedef struct ocd_app_link_row {
    uint64_t install_id, user_id, at_ms;
    char     provider[64], app_name[96], user_name[96];
} ocd_app_link_row;

/* A user token's id as OCD_RES_TOKEN_PRINCIPAL gives it (message_id), and as
 * a job carries it on (token_id): marked so, apart from principal_tokens'. */
#define OCD_TOKEN_ID_USER (1ull << 62)

/* An app acting as a person by a user token (OCD_RES_APP_GRANTS): never the token. */
typedef struct ocd_app_grant_row {
    uint64_t install_id, granted_ms, used_ms;
    char     app_name[96], scopes[1024];
} ocd_app_grant_row;

/* One AI-client connection as a list shows it: never a token. */
typedef struct {
    uint64_t id, user_id;
    char    *user_name, *client_name;   /* heap */
    uint64_t created_ms, last_used_ms, expires_ms;   /* expires 0: never */
    uint32_t lifetime_days;
} ocd_conn_row;

/* A conversation an agent may read, as the MCP surface names it. */
/* `is_dm`: a DM or group DM, its name the others' handles ("alice" or
 * "alice,@bob"), shown with '@' where a channel's is shown with '#'. */
typedef struct { uint64_t id; char *name; uint8_t is_public, is_dm; } ocd_mcp_chan;
/* A message as the MCP surface returns it; every string heap. */
typedef struct {
    uint64_t id, channel_id, at_ms;
    char    *author, *handle, *kind, *text, *channel;
    size_t   text_len;
    uint8_t  edited;
    uint32_t replies;
    double   rank;              /* search: bm25, lower is better */
    size_t   n_files;
    char   **file_names, **file_types;
    uint64_t *file_sizes;
} ocd_mcp_row;

/* A line of a call's transcript as the daemon's transcript function takes it:
 * the speaker (0 unknown), from and to in ms from the call's start, the text. */
typedef struct ocd_transcript_line {
    uint64_t    speaker;
    uint32_t    start_ms, end_ms;
    char       *text;
} ocd_transcript_line;

/* The usage figures (REQ-043), as USAGE carries them; the channels' names are
 * held here, since the frame only points at them. */
typedef struct ocd_usage_report {
    uint16_t         days, n_days, n_weeks, n_channels;
    ocw_usage_day     day[OCW_USAGE_MAX_DAYS];
    ocw_usage_week    week[OCW_USAGE_MAX_WEEKS];
    uint64_t         ch_id[OCW_USAGE_TOP_CHANNELS];
    uint32_t         ch_messages[OCW_USAGE_TOP_CHANNELS];
    uint8_t          ch_private[OCW_USAGE_TOP_CHANNELS];
    char             ch_name[OCW_USAGE_TOP_CHANNELS][128];
} ocd_usage_report;

/* The ISO week `day` (days since the epoch, UTC) falls in, as yyyyww, and the
 * day its Monday is (`monday`, optional). */
uint32_t ocd_usage_iso_week(uint32_t day, uint32_t *monday);

/* One user group (REQ-307). Heap strings and member array. */
typedef struct ocd_group_row {
    uint64_t  id, created_by;
    char     *handle, *name, *description;
    uint64_t *members;
    uint16_t  n_members;
} ocd_group_row;

/* A channel whose membership a change touched (REQ-309): what a CHANNEL_INFO
 * says of it, the groups it has, and its members after the change. */
typedef struct ocd_chan_brief {
    uint64_t  channel_id, created_at;
    uint8_t   kind, is_public, archived, post_policy, call_policy, hidden_tabs;
    uint8_t   groups_changed;   /* its groups changed: tell every member */
    char     *name, *topic;     /* heap */
    uint64_t  groups[OCW_MAX_CHANNEL_GROUPS];
    uint16_t  n_groups;
    uint64_t *members;          /* heap */
    size_t    n_members;
} ocd_chan_brief;

/* One person who gained (joined=1) or lost a channel. */
typedef struct { uint64_t channel_id, user_id; uint8_t joined; } ocd_memb_change;

/* One thread in the aggregated view (REQ-062). Mirrors ocw_thread_summary on the
 * wire; `preview` is heap. */
typedef struct ocd_thread_row {
    uint64_t root_id, channel_id, root_author;
    uint64_t root_at, last_reply_at;
    uint32_t reply_count, unread;
    uint8_t  following;
    char    *preview;
    uint8_t  action;   /* the root is an action; preview is its text (REQ-058) */
} ocd_thread_row;

/* One custom emoji (REQ-072). */
typedef struct ocd_emoji_row {
    char    *name;          /* heap; lowercase, no colons */
    uint64_t attachment_id;
    uint64_t created_by;
    uint64_t created_at;
    char    *aliases[OCW_MAX_EMOJI_ALIASES];   /* heap; its old names */
    uint8_t  n_aliases;
} ocd_emoji_row;

/* One saved message (REQ-231). Carries its body for the same reason a pin does:
 * a saved message is usually far outside loaded history. */
typedef struct {
    uint64_t message_id, channel_id, author_id, created_at, saved_at;
    char    *body, *attach_name;   /* heap */
    uint8_t  action;               /* body is the action text (REQ-058) */
    uint64_t remind_at;            /* its reminder (REQ-283), 0 for none */
    uint64_t done_at;              /* checked off, 0 not */
} ocd_saved_row;

/* One to-do item (REQ-231). */
typedef struct {
    uint64_t id, due_ms, remind_at_ms, done_at_ms, created_at_ms;
    char    *text;                 /* heap */
    uint8_t  deleted;
} ocd_todo_row;

/* One activity item (REQ-139). `text` is the message body for a mention or a
 * reply, and the emoji for a reaction. */
typedef struct {
    uint8_t  kind;
    uint64_t message_id, channel_id, actor_id, at;
    char    *text;                 /* heap */
    uint8_t  action;               /* text is the action text (REQ-058) */
} ocd_activity_row;

/* One row of a channel's member roster (REQ-031). */
/* `only_via_group`: in the channel only through a group (REQ-309). */
typedef struct { uint64_t user_id, joined_at; uint8_t role; uint8_t only_via_group; } ocd_chanmem_row;

/* One shared file (REQ-143, ARCH-91). */
typedef struct {
    uint64_t id, channel_id, message_id, uploader_id, size, created_at;
    uint8_t  reclaimed;
    char    *filename, *mime;   /* heap */
    uint8_t  media_kind;        /* OCW_MEDIA_* (REQ-165) */
    uint32_t duration_ms;
} ocd_file_row;

/* One row in a PINS result. The body travels with it because a pinned message
 * is usually scrolled out of the client's loaded history — a list of bare ids
 * would force the client to fetch each one. */
typedef struct {
    uint64_t message_id, author_id, created_at_ms, pinned_by, pinned_at;
    char    *body;         /* heap; NULL for a tombstoned message */
    char    *attach_name;  /* heap; first attachment's filename, else NULL */
    uint8_t  action;       /* body is the action text (REQ-058) */
} ocd_pin_row;

/* One row in a REACTIONS result (a distinct emoji + one reacting user). */
typedef struct { char *emoji; uint64_t user_id; } ocd_reaction_row;

/* One row in a CHANNEL_LIST result (net thread renders as a list entry). */
typedef struct {
    uint64_t channel_id;
    char    *name;       /* heap */
    uint8_t  is_public;
    uint8_t  joined;     /* 1 if the requesting user is a member */
    uint8_t  kind;       /* OCW_CHANNEL_KIND / OCW_CHANNEL_KIND_DM */
    char    *topic;      /* heap; NULL = none (REQ-034) */
    uint8_t  archived;   /* REQ-035 */
    uint8_t  post_policy;   /* OCW_POST_* */
    uint8_t  closed;     /* a DM put out of this person's sidebar */
    uint64_t created_at;
    /* Sidebar ordering + badging for a client that caches nothing (ARCH-88):
     * the newest top-level message's time, and how many of them sit past this
     * user's delivery cursor (REQ-090). Both are 0 for an empty channel. */
    uint64_t last_message_at;
    uint32_t unread;
    uint64_t peer_id;    /* DM: the other participant, so a client can name it */
    /* GROUP DM (REQ-056): every participant. Empty unless this is a DM with more
     * than two, so the sidebar can title it on FIRST paint — a group whose name
     * arrives only after you open it is a row you cannot choose between. */
    uint64_t peers[9];
    uint16_t n_peers;
    char    *preview;       /* heap; newest top-level body, truncated */
    uint64_t preview_author;
    uint8_t  preview_action;   /* preview is the action text (REQ-058) */
    uint64_t groups[OCW_MAX_CHANNEL_GROUPS];   /* the channel's groups (REQ-309) */
    uint16_t n_groups;
    uint8_t  e2e;              /* an encrypted DM (PRIVATE-DM.md) */
    uint64_t last_visit;       /* last opened, or joined when never; 0 not a member */
    uint8_t  may_leave;        /* a direct member, not only through a group */
    uint8_t  call_policy;      /* OCW_CALLS_* */
    uint8_t  hidden_tabs;      /* OCW_TAB_* */

    /* This user's read position in it (REQ-201): the newest message they have
     * acked, 0 when none -- sent after the list so a client that keeps nothing
     * between runs (ARCH-88) starts from where the person left off (ARCH-45). */
    uint64_t read_upto;
    uint32_t member_count;          /* its members (CHANNEL_LIST, protocol 92) */
} ocd_channel_row;

/* One row in a NOTIFY_PREFS result (REQ-130): a channel and its level. */
/* `muted_until_ms`: when a timed mute ends, 0 for a mute with no end or none
 * (REQ-137); a passed one is reported as no mute at all. */
typedef struct { uint64_t channel_id; uint8_t level; uint8_t muted; uint8_t follow_threads;
                 uint64_t muted_until_ms; } ocd_notify_pref_row;

/* One row in a CLIENT_SETTINGS result: a synced key/value. */
typedef struct { char *key; char *value; } ocd_client_setting_row;
typedef struct { uint64_t id, channel_id, thread_root, updated_ms;
                 char *recipients, *body, *name; } ocd_draft_row;   /* name: "" the composer's */
/* One scheduled message (REQ-224). `state` is OCW_SCHED_*; `fail_reason` is set
 * only when the sweep could not deliver it, and is what the author is shown. */
typedef struct { uint64_t id, channel_id, thread_root, send_at_ms, created_ms;
                 uint8_t state; char *fail_reason, *body; } ocd_sched_row;
/* One blob the maintenance pass decided to reclaim (ARCH-78). The row is already
 * tombstoned in SQLite; only the bytes remain, and deleting those is the net
 * thread's job via the transfer pool because it can block on S3. */
/* Why a blob was reclaimed, recorded on the attachments row (migration 0015) so
 * REQ-215's audit trail is a query rather than a second log. */
/* Audit families (REQ-251, ARCH-79). The cap is applied per family so a flood of
 * attacker-controlled security events cannot evict administrative history. */
enum { OCD_AUDIT_ADMIN = 1, OCD_AUDIT_ACCOUNT = 2,
       OCD_AUDIT_SECURITY = 3, OCD_AUDIT_MODERATION = 4,
       /* What reached the MCP surface (REQ-325): one row per tool call. Kept
        * 365 days whatever the other families' age, so heavy reading cannot
        * push their entries out. */
       OCD_AUDIT_MCP = 5,
       /* Send-time data-loss prevention's decisions (REQ-277, DLP.md):
        * dlp.replace, dlp.block, dlp.failure, dlp.unscanned_e2e -- who, where
        * and what was decided, never what was written. */
       OCD_AUDIT_DLP = 6 };
#define OCD_AUDIT_MCP_KEEP_MS (365ull * 24 * 60 * 60 * 1000)

enum { OCD_RECLAIM_NONE = 0, OCD_RECLAIM_ORPHAN = 1,
       OCD_RECLAIM_EXPIRED = 2, OCD_RECLAIM_EVICTED = 3,
       OCD_RECLAIM_DELETED = 4 };   /* deleted by someone allowed to: a call's recording */

typedef struct { char *storage_key; uint64_t attachment_id; } ocd_reclaim_row;

/* One audit entry as read back for an admin (REQ-251). */
typedef struct ocd_audit_row {
    uint64_t at_ms;
    uint64_t actor_id;
    uint64_t target_id;
    char    *actor_name;   /* heap; denormalized, the actor may since be removed */
    char    *action;       /* heap */
    char    *target;       /* heap */
    char    *detail;       /* heap; never carries the secret involved */
    uint8_t  family;
    uint8_t  outcome;      /* 1 ok, 0 denied/failed */
    uint64_t channel_id;   /* the channel it happened in; 0 none, or written before 0084 */
} ocd_audit_row;

/* One row in a READ_CURSOR result: a member's read position in the channel. */
typedef struct { uint64_t user_id; uint64_t message_id; } ocd_read_cursor_row;

/* One row in a WEBHOOK_LIST result (REQ-170); the token is never returned. */
typedef struct {
    uint64_t id;
    uint64_t channel_id;
    char    *label;       /* heap */
    uint8_t  disabled;
} ocd_webhook_row;

/* One row in a USER_LIST result. */
typedef struct {
    uint64_t user_id;
    uint8_t  role;
    uint8_t  disabled;
    char    *email;         /* heap; may be "" */
    char    *display_name;  /* heap; may be "" */
    uint64_t avatar_id;     /* attachment id, 0 = none */
    /* REQ-289: the profile fields a directory needs, and the ones PROFILE_INFO
     * was sending only to their owner. Expired status reads as absent, the same
     * rule build_profile applies. */
    char    *title;         /* heap; may be "" */
    char    *timezone;      /* heap; may be "" */
    char    *status_emoji;  /* heap; may be "" */
    char    *status_text;   /* heap; may be "" */
    /* Read BESIDE a name, so the roster is where every client learns them
     * (REQ-240/289). `phone` is deliberately not here: it is contact detail,
     * and PROFILE_INFO carries it to whoever opened the card. */
    char    *full_name;     /* heap; may be "" */
    char    *pronouns;      /* heap; may be "" */
    /* The voice this person is read aloud in (REQ-292). Everyone hears the same
     * one for the same author, so the roster carries it like a name decoration. */
    char    *voice_id;      /* heap; may be "" */
    char    *pronunciation; /* heap; may be "": how the name is said (REQ-240) */
    uint8_t  flags;         /* OCW_USER_SYSTEM: the workspace's own sender */
    /* Out of office (REQ-122), as stored: the reader decides whether it is in force. */
    uint64_t ooo_start, ooo_end;
    char    *ooo_message;   /* heap; may be "" */
    /* The newest of their sessions' last use: filled for LIST_USERS' answer
     * to an owner or an admin alone, 0 in every list sent to others. */
    uint64_t last_seen;
} ocd_user_row;

/* One message to replay on reconnect (rendered as a BROADCAST by the net thread),
 * or one reply in a THREAD. reply_count/last_reply_at are set for backfilled
 * top-level messages that have thread replies (drives THREAD_META). */
/* One attachment linked to a message (REQ-140): its id + metadata for delivery.
 * filename/mime are heap; the blob itself lives in object storage. */
typedef struct {
    uint64_t id;
    char    *filename;   /* heap */
    char    *mime;       /* heap */
    uint64_t size;
    uint8_t  reclaimed;  /* bytes removed by age or pressure; row is a tombstone */
    /* A video message's media row (REQ-165), else media_kind 0. */
    uint8_t  media_kind;
    uint32_t duration_ms;
    uint16_t width, height;
    uint64_t poster_id;
    uint64_t transcript_id;      /* a video message's transcript upload, or 0 */
    char    *title, *language;   /* heap; a snippet's (REQ-226), else NULL */
    char    *alt;                /* heap; an image's description, "" for none */
    uint64_t edited_at;          /* a snippet's last edit by its uploader, 0 none */
} ocd_attach_meta;

typedef struct {
    uint64_t message_id, channel_id, author_id, server_time;
    uint8_t *body;       /* heap */
    size_t   body_len;
    uint32_t reply_count;
    uint64_t last_reply_at;
    /* Its most recent distinct repliers, newest first (THREAD_META, REQ-060). */
    uint8_t  n_repliers;
    uint64_t repliers[OCW_THREAD_REPLIERS_MAX];
    ocd_attach_meta attach[OCW_MAX_ATTACH];  /* linked attachments (REQ-140) */
    size_t         n_attach;
    char    *author_name;  /* heap; override display name (webhooks), else NULL */
    char    *author_icon;  /* heap; the icon an app posted it under, else NULL */
    /* Pin state (REQ-230). A BROADCAST carries none, so without this every pin
     * vanished the moment a client reloaded — the same defect the reaction
     * replay above exists to prevent. */
    uint64_t pinned_by;    /* 0 when not pinned */
    uint64_t pinned_at;
    /* When it was last edited (REQ-051), 0 never: a BROADCAST says nothing of
     * it, so the replay sends a MSG_EDITED, and "(edited)" survives a reload. */
    uint64_t edited_at;
    /* Saved-for-later state (REQ-231), for the REQUESTING user only — a pin is a
     * channel-wide fact, this is private, so it can never travel in a fan-out
     * BROADCAST. It rides the per-connection replay and the net thread turns it
     * into a SAVED_UPDATED, exactly as pins do above. */
    uint8_t  saved;
    uint64_t saved_at;
    uint64_t remind_at;   /* the saved item's reminder (REQ-283), 0 for none */
    uint64_t saved_done_at;   /* when it was checked off (REQ-231), 0 not */
    /* Folded away by the REQUESTING user, likewise private to them: the net
     * thread replays it as a COLLAPSED_UPDATED down this connection. */
    uint8_t  collapsed;
    /* The AI client it was posted through (messages.via), heap, NULL for none. */
    char    *via;
    char    *blocks;       /* its Block Kit (message_blocks), heap, NULL for none */
    uint8_t  kind;         /* OCW_MSG_KIND_*: a call event is drawn as history (REQ-304) */
    uint64_t call_id;      /* a call message's call (CALLS.md §1), 0 for none */
    uint64_t call_line;    /* SEARCH: a transcript line's id (its hit), 0 for a message */
    /* Replays and THREAD: its send stored a broadcast mention row (REQ-221),
     * whatever the body says now; the byte BROADCAST and THREAD_REPLY carry. */
    uint8_t  broadcast_stored;
    /* Replays: a thread reply also posted to the channel (REQ-062) is in the
     * main scroll with its thread's root here; 0 for a top-level message. */
    uint64_t parent_id;
    /* SEARCH only: the snippet in `body` is cut from an action's text
     * (REQ-058). A replay carries actions on their own frames instead. */
    uint8_t  action;
    /* SEARCH only: the row's relevance, bm25 × 1,000,000 (0 unless sorted so). */
    int64_t  rank;
} ocd_replay_msg;

/* Who someone in a recording is (OCD_RES_REC_PEOPLE): their name, and their
 * avatar's store key, "" for none. */
typedef struct ocd_rec_person { uint64_t user; char name[81]; char avatar_key[65]; } ocd_rec_person;

typedef struct ocd_dbres {
    struct ocd_dbres *next;
    int            type;
    uint64_t       conn_id;
    uint32_t       gen;  /* the job's, echoed (ocd_job) */
    uint16_t       err_code;  /* reason code for *_ERR */
    int            pw_verdict; /* a reset's new password refused (ocd_pw_verdict), 0 otherwise */
    /* WEB_STEP2: the credential version the password was checked against, and a
     * password change's new key, held for the step that finishes it. */
    uint64_t       step_version;
    int            step_pw;
    /* WEB_STEP2, and SECURITY's passkey screens: the account's passkeys on the
     * job's relying party, base64url, comma-separated (heap, or NULL). */
    char          *pk_creds;
    uint32_t       step_mem;
    uint8_t        step_salt[16], step_hash[32];
    /* LOGOUT_OK, WEB_OK, PROFILE_UPDATED: the user's sessions were revoked, so
     * every connection of `user_id` closes but `conn_id`'s (REQ-182). */
    uint8_t        revoked;
    /* SESSION_LIST from REVOKE_SESSION: the session signed out, whose connection
     * closes too. */
    uint64_t       revoked_session;

    /* AUTH_OK / REGISTER_OK */
    uint64_t       user_id;
    uint8_t        role;                              /* OCW_ROLE_* */
    uint64_t       session_expiry;                    /* ms since epoch */
    uint8_t        session_token[OCW_SESSION_TOKEN_LEN];
    int            has_session_token;                 /* 0 on session re-auth */

    /* FOUND_AT_TIME: 1 when message_id is at or after the time asked, 0 when
     * it is the last before it. */
    uint8_t        found_exact;
    /* MESSAGE_MOVED (REQ-053): where it went -- channel_id is where it was,
     * parent_id the thread it went into (0 the top level), reply_count how many
     * moved -- and the destination's members, besides `members`, the source's.
     * The moved rows ride `replay`. */
    uint64_t       move_to;
    uint64_t      *dest_members;   /* heap */
    size_t         n_dest_members;

    /* SEND_OK */
    uint64_t       message_id;
    uint64_t       server_time;
    uint64_t       channel_id;
    uint64_t       author_id;
    uint8_t        idem[OCD_IDEM_LEN];
    uint8_t       *body;      /* heap; for the broadcast */
    size_t         body_len;
    uint64_t      *members;   /* heap; user ids to fan the broadcast out to */
    size_t         n_members;
    uint8_t        wg_private, wg_ready, wg_emailed;   /* WIDGET_SESSION, WIDGET_OPENED */
    uint64_t      *wg_gone;   /* heap; STORAGE_MAINT: the visitors whose chats it ended */
    uint8_t       *wg_kept;   /* heap, beside wg_gone: 1 for a visitor kept, whose session stays */
    size_t         n_wg_gone;
    /* WIDGET_SESSION: what to ask the verification webhook about the name the
     * visitor just gave (heap; NULL when there is nothing to ask); wg_signed
     * when the site's token said who it is, err_code when that was refused. */
    char          *wg_vouch;
    uint8_t        wg_signed;
    /* REPLY_OK only: parallel to members, 1 where that member is in the thread
     * (ARCH-104). THREAD_REPLY's `participant` byte is the one per-recipient
     * field on a fan-out frame, and the net thread has no database to ask, so
     * the answer travels with the audience. NULL for every other result. */
    uint8_t       *member_participant;
    /* THREAD only: the caller's own answer to the same question, for the
     * THREAD_REPLY frames a LIST_THREAD replay streams back. One recipient, so
     * one flag rather than an array. */
    uint8_t        list_participant;
    int            duplicate; /* idempotent replay: ack only, no broadcast */
    ocd_attach_meta attach[OCW_MAX_ATTACH];  /* SEND_OK: attachments linked to this message */
    /* SEND_OK: names that are people here but not in this channel (REQ-287).
     * count == 0 for the overwhelming majority of sends. */
    ocw_mention_unresolved unres;
    uint16_t       unres_total;     /* everyone it could not reach, beyond unres's eight (REQ-308) */
    size_t         n_attach;
    char          *author_name;  /* heap; SEND_OK/WEBHOOK_POSTED override name, else NULL */
    char          *author_icon;  /* heap; SEND_OK/REPLY_OK/EPHEMERAL: the icon an app posted under, else NULL */
    /* SEND_OK, REPLY_OK, RESTORE_OK, WEBHOOK_POSTED, NOTICE: the send stored
     * a broadcast mention row, so a broadcast in the body notifies (REQ-221). */
    uint8_t        broadcast_stored;

    /* BACKFILL_OK */
    ocd_replay_msg *replay;    /* heap array, ascending message_id */
    size_t         n_replay;
    /* Reaction aggregates for the replayed messages, one row per
     * (message, emoji). A BROADCAST carries no reaction state, so without these
     * every reaction disappeared from a client that reloaded — permanently,
     * now that clients keep no local cache (ARCH-88). `user_id` is the
     * requesting user when they are one of the reactors, else any other
     * reactor, which is exactly what the client needs to render the "mine"
     * state without a second round trip. */
    struct ocd_replay_react { uint64_t message_id, channel_id, user_id, count; char *emoji; }
                  *rreact;
    size_t         n_rreact;
    /* Link unfurls for the replayed messages (REQ-222, ARCH-105) — the same
     * reasoning as the reactions above: a BROADCAST carries none, an unfurl
     * travels on its own frame, and a client that reloads must not silently
     * lose every preview. Also carries UNFURL_STORED's own strings. */
    struct ocd_replay_unfurl { uint64_t message_id, channel_id; char *url, *title, *descr; }
                  *runfurl;
    size_t         n_runfurl;
    /* Forward references (REQ-057), for the same reason as the two above: the
     * reference travels on its own FORWARD frame rather than in the
     * BROADCAST, so a replay that omitted it would lose the attribution on
     * every reload. ONE array serves both the live send (one entry) and the
     * replay (one per forwarded message in the window), so the two cannot
     * drift the way reactions once did. */
    struct ocd_replay_forward { uint64_t message_id, channel_id,
                                        src_channel, src_message, src_author;
                               char *excerpt, *attach_name; uint16_t n_attach;
                               uint8_t src_action; }
                  *rfwd;
    size_t         n_rfwd;
    /* Actions (REQ-058, ARCH-115), on the forward's pattern above: the object
     * travels on its own ACTION frame, one array serves the live result and the
     * replay. text_len 0 is an entry saying "not an action" -- what an edit or
     * restore sends when the body no longer is one. actor_name is heap, NULL
     * for the actor's current name. */
    struct ocd_replay_action { uint64_t message_id, channel_id, actor_id;
                              char *actor_name; uint32_t text_start, text_len; }
                  *ract;
    size_t         n_ract;
    /* Polls (REQ-225, ARCH-119), on the same pattern: one array for the live
     * send, a vote and the replay. `mine` is the selection of the user the
     * result is for (OCW_POLL_HAS_MINE in flags when it is known); a fan-out to
     * the whole conversation clears it. Labels are heap. */
    struct ocd_replay_poll { uint64_t message_id, channel_id, close_at_ms;
                            uint8_t flags, n_options; uint16_t mine; uint32_t voters;
                            char *labels[OCW_POLL_MAX_OPTIONS];
                            uint32_t counts[OCW_POLL_MAX_OPTIONS]; }
                  *rpoll;
    size_t         n_rpoll;
    /* To-do lists: each entry one TODO frame, tasks [first, first + n) of
     * `total`; a list past OCW_TODO_CHUNK tasks is several entries in order.
     * Strings heap. */
    struct ocd_replay_todo { uint64_t message_id, channel_id, author_id;
                            char *title; uint16_t total, first; uint8_t n;
                            struct { char *name, *desc; uint8_t done; uint64_t done_by, done_at_ms; }
                                tasks[OCW_TODO_CHUNK]; }
                  *rtodo;
    size_t         n_rtodo;
    /* POLL_VOTERS: who picked which option, ordered by option then user. */
    ocw_poll_voter *pvoters;
    size_t         n_pvoters;
    char          *unf_url;    /* heap; UNFURL_STORED */
    char          *unf_title;  /* heap */
    char          *unf_descr;  /* heap */
    uint64_t       high_water;
    uint8_t        truncated;  /* results hit the per-response cap (backfill/search/thread) */

    /* CHANNEL_INFO (create/join/leave/invite/remove ack). channel_id above. */
    uint8_t        ch_kind;
    char          *ch_name;         /* heap */
    uint8_t        ch_is_public;
    uint8_t        ch_joined;       /* the actor's membership after the op */
    uint64_t       ch_created_at;
    char          *ch_topic;        /* heap; NULL = none (REQ-034) */
    uint8_t        ch_archived;     /* REQ-035 */
    uint8_t        ch_post_policy;  /* OCW_POST_*: who may post */
    /* CHANNEL_INFO from an UPDATE_CHANNEL fans to every member, not just the
     * actor: a rename or archive changes what everyone's sidebar should say. */
    uint8_t        ch_fanout;
    uint8_t        ch_reply_only;   /* GET_CHANNEL_INFO: to the asking connection alone */
    uint64_t       ch_peer;         /* DM (ch_kind=1): the other participant's id (0 = not a DM) */
    /* GROUP DM (REQ-056): every participant, including the actor. Empty for a
     * channel and for a 1:1 DM, whose other participant is ch_peer. Carried so a
     * client can title the conversation without a roster fetch per group. */
    uint64_t       ch_peers[9];
    uint16_t       n_ch_peers;
    uint64_t       push_user_id;    /* INVITE: also push CHANNEL_INFO to this user (0 = none) */
    /* CHANNEL_INFO: the channel is an encrypted DM. SEND_OK, REPLY, EDIT_OK: the
     * message is in one (its body is ciphertext: no previews, no transcripts). */
    uint8_t        ch_e2e;
    uint8_t        ch_call_policy;  /* OCW_CALLS_*: who may start a call from it */
    uint8_t        ch_hidden_tabs;  /* OCW_TAB_*: the tabs hidden in it */
    /* CHANNEL_INFO answering an encrypted DM's opening (PDM_OPEN); channel_id 0
     * when it could not be made. */
    uint8_t        pdm_open;
    /* CHANNEL_INFO: the channel's groups (REQ-309), sent beside it. */
    uint64_t       ch_groups[OCW_MAX_CHANNEL_GROUPS];
    uint16_t       n_ch_groups;
    /* CHANNEL_INFO: who made the channel (0 unknown) and its managers
     * (REQ-036b), heap, at most OCW_MAX_CHANNEL_MANAGERS. */
    uint64_t       ch_creator;
    /* Search channels (SEARCH-CHANNELS.md): one's query (heap), scope and
     * creator; and a list of them (heap), each with its members (heap) when a
     * message just posted matches it, or as a channel list names them. */
    char          *sc_query;
    uint8_t        sc_scope;
    uint64_t       sc_creator;
    struct ocd_sc_hit { uint64_t channel_id; char *query; uint8_t scope; uint64_t creator;
                        uint64_t *members; size_t n_members; } *sc_hits;
    size_t         n_sc_hits;
    uint64_t      *ch_managers;
    uint16_t       n_ch_managers;

    /* User groups (REQ-307-309): the groups a LIST or a change carries, and who
     * gained or lost which channel by a change (heap arrays). */
    ocd_group_row   *groups;
    size_t          n_groups;
    uint64_t        group_id;       /* GROUP_DELETED */
    ocd_chan_brief  *mchan;
    size_t          n_mchan;
    ocd_memb_change *mchg;
    size_t          n_mchg;

    /* CHANNEL_LIST */
    ocd_channel_row *chlist;         /* heap array */
    size_t          n_chlist;

    /* Admin ops (REQ-033). USER_UPDATED carries user_id (above) + role + disabled.
     * INVITE_OK reuses session_token/session_expiry/role for the minted invite. */
    /* INVITE_OK for an invite bound to an address: the id and address the
     * invitation mail report carries (ARCH-85). Empty/NULL for a bearer invite. */
    char            invite_id[33];
    char           *invite_email;   /* heap */
    /* INVITE_OK/ERR for an invitation central queued: central's id for it, and on
     * ERR why it was refused, as reported to central (a static string). */
    char            central_id[33];
    const char     *central_why;
    uint16_t        invite_uses;    /* INVITE_OK: how many may redeem it; 0 = no limit */
    uint8_t         disabled;       /* USER_UPDATED: the target's disabled flag */
    uint16_t        scim_status;    /* SCIM: the HTTP status */
    uint8_t         scim_fanout;    /* SCIM: an account's active flag changed */
    ocd_user_row    *ulist;          /* USER_LIST: heap array */
    size_t          n_ulist;
    /* Set on any result whose job created an account: `ulist` then holds that
     * one member's row, which the loop sends everyone connected as a USER_LIST
     * of one, so every roster gains them without asking (PROTOCOL.md §5.8). */
    uint8_t         joined;
    /* With `joined`: who invited them (users.invited_by), 0 for nobody; that
     * member's connections are told INVITEE_JOINED. */
    uint64_t        joined_inviter;

    /* Reactions (REQ-070/071). REACTION_OK: emoji + op + aggregate count for the
     * fan-out (message_id/channel_id/user_id above, members for the recipients).
     * REACTIONS: the full per-message reactor list. */
    char           *emoji;          /* heap; REACTION_OK */
    uint8_t         react_op;
    uint64_t        react_count;
    /* REACTION_OK: the members who have muted someone who reacted with this
     * emoji (SET_USER_MUTE), each with how many of those reactions to leave out of
     * the count they are sent, so a muted person's reactions are no part of
     * a chip they see. Parallel heap arrays. */
    uint64_t       *react_adj_user;
    uint64_t       *react_adj_minus;
    size_t          n_react_adj;
    ocd_reaction_row *rlist;         /* heap array; REACTIONS */
    size_t           n_rlist;

    /* EMOJI_LIST (REQ-072): the whole custom catalogue. Sent whole — a workspace
     * has tens of these, and a partial catalogue means a message whose emoji renders
     * on one client and not another. Named `elist` because `emoji` above is the
     * reaction's shortcode and one letter of difference is not a distinction. */
    ocd_emoji_row   *elist;
    size_t          n_elist;

    /* Pins (REQ-230). PIN_OK reuses message_id/channel_id/user_id/members above
     * for the fan-out; pin_op says which way and pinned_at when. PINS carries
     * the channel's list. */
    uint8_t          pin_op;
    uint64_t         pinned_at;
    ocd_pin_row      *plist;         /* heap array; PINS */
    size_t           n_plist;

    /* Channel details (REQ-031, REQ-143). channel_id above. */
    ocd_chanmem_row  *cmlist;        /* heap array; MEMBER_LIST */
    size_t           n_cmlist;
    ocd_file_row     *flist;         /* heap array; FILE_LIST */
    size_t           n_flist;
    uint8_t          flist_more;    /* the page filled and rows remain */

    /* Saved items + activity (REQ-231/139). */
    uint8_t          save_op;
    uint64_t         saved_at;
    uint64_t         remind_at;     /* SAVED_OK and REMINDER_DUE: the reminder, 0 for none */
    ocd_saved_row    *slist;
    size_t           n_slist;
    /* To-do items (REQ-231): with SAVED_LIST every one open and those done in
     * the last 30 days; OCD_RES_TODO the one that changed. Heap texts. */
    ocd_todo_row     *todos;
    size_t           n_todos;
    ocd_todo_row     todo_item;
    /* REMINDER_DUE for a to-do item: its id is message_id, its text here (heap). */
    uint8_t          todo_reminder;
    char            *todo_text;
    uint64_t         saved_done_at;   /* SAVED_OK: when it was checked off, 0 not */
    ocd_activity_row *alist;
    size_t           n_alist;
    uint64_t         activity_seen;

    /* Threads (REQ-060). REPLY_OK reuses message_id/channel_id/author_id/
     * server_time/body/idem/members/duplicate above, plus parent_id + reply_count.
     * THREAD carries the reply list. */
    uint64_t        parent_id;
    uint32_t        reply_count;
    uint8_t         also_channel;   /* REPLY_OK: the reply is also in the channel (REQ-062) */
    /* The parent's thread as it now stands, for the live THREAD_META a posted
     * or deleted reply sends (REQ-060). A DELETE_OK of a top-level message
     * leaves parent_id 0 and sends none. */
    uint64_t        thread_last_reply_at;
    uint8_t         n_repliers;
    uint64_t        repliers[OCW_THREAD_REPLIERS_MAX];
    ocd_replay_msg  *thread;         /* heap array; THREAD replies */
    size_t          n_thread;

    /* SEARCH results (REQ-080): each row reuses ocd_replay_msg with `body`
     * holding the FTS snippet. */
    ocd_replay_msg  *search;
    size_t          n_search;

    /* IDENTITY (load): the stored TLS cert+key PEM, or NULL if none. */
    char           *cert_pem;
    char           *key_pem;
    struct ocd_tls_state *tls_state;   /* OCD_RES_TLS_STATE */

    /* ENROLLMENT (load, ARCH-84): the persisted keypair + audience + state. */
    char           *enroll_privkey;
    char           *enroll_audience;
    int             enroll_active;
    int             enroll_present;

    /* Attachments (REQ-140/141). CREATED: attachment_id (above) + storage_key.
     * META (download): attachment_id + channel_id (above) + storage_key +
     * filename + mime + att_size + att_sha256. */
    uint64_t        attachment_id;
    char           *storage_key;  /* heap */
    char           *filename;      /* heap */
    char           *mime;          /* heap */
    uint64_t        att_size;
    uint8_t         att_sha256[32];

    /* Webhook management (REQ-170). WEBHOOK_LIST: the rows; WEBHOOK_DELETED reuses
     * message_id above to echo the removed webhook id. */
    ocd_webhook_row *whlist;        /* heap array */
    size_t          n_whlist;

    /* NOTIFY_PREFS (REQ-130/131): the user's DND window + per-channel levels. */
    ocd_notify_pref_row *nprefs;    /* heap array */
    uint8_t            np_default;  /* REQ-134: the level for channels with no row */
    size_t              n_nprefs;
    /* OCD_RES_SCHEDULE (REQ-136) — also carried on the prefs snapshot and at auth,
     * so a client learns all of its notification state in one exchange. */
    uint8_t             sc_mode;
    int16_t             sc_tz_offset_min;
    uint16_t            sc_start_min, sc_end_min;
    ocw_schedule_day     sc_days[OCW_SCHEDULE_DAYS];
    uint8_t             sc_n_days;
    /* OCD_RES_THREAD_LIST / _ONE (REQ-062): heap array of summaries with heap
     * previews, freed by ocd_dbres_free like every other list result. */
    struct ocd_thread_row *threads;
    size_t               n_threads;
    /* OCD_RES_ALERT_PREFS (REQ-135): my keywords and my priority people. */
    char              **al_terms;      /* heap array of heap strings */
    uint8_t             al_n_terms;
    uint64_t           *al_people;     /* heap */
    uint8_t             al_n_people;
    /* OCD_RES_MUTED_USERS, and with the alert preferences at sign-in: everyone
     * user_id has muted. `mu_have` once read, so an empty list is still sent. */
    uint64_t           *mu_ids;        /* heap */
    uint16_t            mu_n;
    uint8_t             mu_have;
    /* OCD_RES_SEARCH_EXCLUDED, and with the alert preferences at sign-in: the
     * conversations user_id leaves out of their search (REQ-081). */
    uint64_t           *se_ids;        /* heap */
    uint16_t            se_n;
    uint8_t             se_have;
    /* OCD_RES_BLOCKS, and with the alert preferences: whom user_id blocks and who
     * may start a DM with them. `bl_have` once read, so an empty list is sent. */
    uint64_t           *bl_ids;        /* heap */
    uint16_t            bl_n;
    uint8_t             bl_privacy, bl_have;
    /* OCD_RES_BLOCK_LIST: every block in the workspace, for an admin. */
    ocw_block_entry     *blk_entries;   /* heap */
    uint16_t            n_blk;
    /* OCD_RES_SNOOZE, and carried on AUTH_OK so the net thread can seed its
     * in-memory copy without a second round trip. Already expiry-checked. */
    uint64_t            snooze_until_ms;

    /* CLIENT_SETTINGS: the bucket's client_type + its key/value rows. */
    char                   *cs_client_type;  /* heap */
    ocd_sched_row            sched;           /* OCD_RES_SCHEDULED — heap strings */
    ocd_sched_row           *scheds;          /* heap array (OCD_RES_SCHEDULED_LIST) */
    size_t                  n_scheds;
    ocd_draft_row            draft;           /* OCD_RES_DRAFT — body is heap */
    ocd_draft_row           *drafts;          /* heap array (OCD_RES_DRAFTS) */
    size_t                  n_drafts;
    ocd_client_setting_row  *cslist;          /* heap array */
    size_t                  n_cslist;
    ocd_reclaim_row         *reclaim;         /* heap array (OCD_RES_STORAGE_MAINT) */
    /* Outstanding invites (OCD_RES_INVITE_LIST). Ids, never tokens: only a hash is
     * stored, and a list is not a place to hand credentials back. */
    ocw_invite_entry        *invites;
    size_t                  n_invites;
    /* OCD_RES_PROFILE_INFO (53). Heap strings, freed with the result. Appended
     * at the END rather than inserted mid-struct: the first attempt landed between
     * `reclaim` and `n_reclaim`, splitting a pointer from its count, which is exactly
     * the pairing a reader relies on. */
    char                   *st_emoji, *st_text, *pf_title, *pf_tz;
    char                   *pf_full_name, *pf_pronouns, *pf_phone, *pf_voice_id;
    char                   *pf_pronunciation;
    /* Out of office (REQ-122), as stored. */
    uint64_t                pf_ooo_start, pf_ooo_end;
    char                   *pf_ooo_message;
    /* The profile was just changed by its owner (SET_PROFILE, SET_EMAIL): it
     * goes to every one of their connections, not only the one that saved it,
     * so their other devices show it too (REQ-240). */
    uint8_t                 pf_fanout;
    /* OCD_RES_TTS_META (ARCH-111): `tts_cached` says the rendering is stored
     * already, in which case tts_blob_key/tts_bytes/tts_duration_ms describe it;
     * otherwise tts_text is what to render, in voice `tts_voice`. `tts_persist`
     * asks the caller to write that voice back to the author's profile. */
    char                   *tts_text, *tts_blob_key;
    uint8_t                 tts_handle[32];
    uint64_t                tts_seq;    /* the lookup's, echoed (ocd_job) */
    uint64_t                tts_bytes;
    uint32_t                tts_duration_ms;
    uint8_t                 tts_voice, tts_cached, tts_persist, tts_warm;
    uint64_t                tts_author_id;
    /* OCD_RES_EXPORT_META (ARCH-135). */
    uint64_t                exp_attachment_id;
    char                   *exp_blob_key, *exp_src_key;
    uint64_t                exp_bytes, exp_src_size;
    uint32_t                exp_width, exp_height;     /* the video's size, for its memory estimate */
    uint32_t                exp_duration_ms;
    uint8_t                 exp_cached;
    /* OCD_RES_TOKEN_LIST and OCD_RES_TOKEN_PRINCIPAL. */
    ocd_token_row           *ptokens;
    size_t                  n_ptokens;
    char                   *tok_scopes;
    char                   *tok_purpose;   /* TOKEN_PRINCIPAL: "api", "bot" or "app" */
    /* OCD_RES_APPS, OCD_RES_APP_DELEGATES, OCD_RES_APP_ERR (heap). */
    ocd_app_row            *apps;
    size_t                  n_apps;
    struct ocd_apppkg_delegate *app_delegates;
    size_t                  n_app_delegates;
    uint64_t                app_install_id;
    char                   *app_bot_token, *app_level_token, *app_signing_secret, *app_err;
    char                   *app_client_secret;   /* an external app's OAuth client secret, once (APPS.md §9.2) */
    char                   *app_code, *app_redirect, *app_json;
    char                   *app_user_scope;   /* OCD_RES_APP_CODE: what it asks of the person alone, or NULL */
    /* OCD_RES_APPS of an approval: the app's icon (heap), to be stored as its
     * bot's picture (app_bot_id), by the loop, then OCD_JOB_APP_ICON. */
    uint8_t                *app_icon;
    size_t                  app_icon_len;
    uint64_t                app_bot_id;
    /* OCD_RES_APPS: install app_install_id's Socket Mode connections end
     * (uninstalled, or its delivery no longer `socket`). */
    uint8_t                 app_sockets_end;
    ocd_app_cmd_row        *app_cmds;
    size_t                  n_app_cmds;
    char                   *app_form, *app_name;
    uint8_t                 app_socket, app_can_post, app_on;
    uint8_t                 app_inws;          /* APP_RUN: to an in-workspace app's runtime */
    ocd_apprt_row          *rt_rows;           /* OCD_RES_APP_SVC of RT_LIST */
    size_t                  n_rt_rows;
    ocd_app_link_row       *app_links;         /* OCD_RES_APP_LINKS */
    size_t                  n_app_links;
    ocd_app_grant_row      *app_grants;        /* OCD_RES_APP_GRANTS */
    size_t                  n_app_grants;
    uint64_t                app_response_id;
    /* OCD_RES_MCP_CHANNELS and OCD_RES_MCP_MESSAGES. */
    ocd_mcp_chan            *mcp_chans;
    size_t                  n_mcp_chans;
    ocd_mcp_row             *mcp_rows;
    size_t                  n_mcp_rows;
    uint8_t                 mcp_more_older, mcp_more_newer, mcp_newest_kept;
    /* OCD_RES_OAUTH_* (heap strings), and `via` on SEND_OK / REPLY_OK. On
     * OCD_RES_TOKEN_PRINCIPAL, oa_person says the token is a person's access
     * token: message_id its connection, oa_name its client. */
    char                   *oa_client_id, *oa_name, *oa_uris, *oa_request, *oa_code, *oa_redirect, *oa_state;
    char                   *oa_error, *oa_access, *oa_refresh, *via;
    /* SEND_OK, REPLY_OK, EDITED, EPHEMERAL: the message's blocks (heap), NULL
     * none; blocks_set on an EDITED that changed them. */
    char                   *blocks;
    uint8_t                 blocks_set;
    uint8_t                 oa_page, oa_person;
    uint8_t                 oa_approve_echo;   /* DECIDED: approved; LIST: everyone's */
    ocd_conn_row            *oa_conns;
    size_t                  n_oa_conns;
    /* OCD_RES_PREVIEW_META and OCD_RES_PREVIEW_STORED (ARCH-137). */
    char                   *pv_key, *pv_mime;
    uint64_t                pv_size;
    uint32_t                pv_w, pv_h;
    uint8_t                 pv_rung;
    char                   *pv_drop[2];
    uint64_t                st_expires, pf_avatar;
    /* OCD_RES_FILE_CHANNELS. */
    ocw_file_channel_entry  *fchans;
    size_t                  n_fchans;
    /* OCD_RES_SESSION_LIST (REQ-182). `session_id` also rides an AUTH_OK, to mark
     * which row is the asking connection. */
    ocw_session_entry       *sessions;
    size_t                  n_sessions;
    uint64_t                session_id;
    size_t                  n_reclaim;
    uint64_t                maint_orphans;   /* counts, for the log line */
    uint64_t                maint_expired;
    uint64_t                maint_evicted;
    uint64_t                maint_renders;   /* read-aloud renderings reclaimed (ARCH-111) */
    uint64_t maint_previews;   /* image previews reclaimed (ARCH-137) */
    /* Storage report (REQ-214). The free-space half is filled in by the net
     * thread from its cached statvfs sample; the writer supplies what only the
     * database knows. */
    uint64_t                st_attach_bytes, st_attach_count;
    uint64_t                st_rec_orphan, st_rec_expired, st_rec_evicted;
    uint64_t                st_last_reclaim_ms;
    /* Audit page (REQ-251). `audit` is a heap array of rows, newest first. */
    struct ocd_audit_row    *audit;
    size_t                  n_audit;
    struct ocd_usage_report *usage;   /* OCD_RES_USAGE; heap */

    /* PROFILE_UPDATED: the (possibly unchanged) display name to broadcast; the
     * subject user is `user_id` above. */
    char                   *profile_name;    /* heap */

    /* READ_CURSOR (REQ-090): the acker (user_id) advanced to message_id in
     * channel_id; members holds the channel members to fan it to, and rcur holds
     * the *other* members' current cursors to backfill the acker. */
    ocd_read_cursor_row     *rcur;            /* heap array */
    size_t                  n_rcur;
    /* READ_CURSOR: whether this reader's position may reach the others (the
     * workspace's OPENCHIME_READ_RECEIPTS and their own choice); `rcur` holds
     * only the others who share. READ_RECEIPTS: the choice, and whether it
     * answers an ask. */
    uint8_t                 rc_share, rc_asked;

    /* OCD_RES_STT_PREP (ARCH-112): the segment, and the conversation's members'
     * display names (heap strings) for mention normalization. */
    uint64_t                stt_req;
    char                  **stt_names;
    size_t                  n_stt_names;

    /* OCD_RES_CALL_AUTH (REQ-301/302): the question it answers, and which of the
     * users asked about may read the conversation -- the ones who may be
     * invited. `members` carries the conversation's members. */
    uint8_t                 call_op;
    uint64_t               *call_uids;       /* heap */
    size_t                  n_call_uids;
    uint8_t                 call_key[OCW_CALL_DEVICE_KEY_LEN];
    uint8_t                 call_codecs;
    uint64_t                call_id;         /* OCD_RES_CALL_STARTED, OCD_RES_CALL_EVENT */
    uint32_t                tr_from;         /* OCD_RES_TRANSCRIPT_LINES: where the told part starts */
    char                   *call_subject;    /* OCD_RES_CALL_STARTED: the subject, heap */
    uint8_t                *frame;           /* OCD_RES_CALL_FRAME: the encoded answer, heap */
    size_t                  frame_len;
    uint64_t                rec_id;          /* OCD_RES_RECORDING_STARTED */
    uint64_t               *rec_ids;         /* OCD_RES_RECORDINGS_PENDING, heap */
    char                  **rec_spools;      /* ...each heap */
    struct ocd_rec_person   *rec_people;      /* OCD_RES_REC_PEOPLE, heap */
    size_t                  n_rec_people;
    size_t                  n_recs;
    uint8_t                 call_del_what;   /* OCD_RES_CALL_DELETED */
    uint64_t                call_del_id;
    uint64_t                call_chat;       /* OCD_RES_CALL_STARTED: the call's chat */

    /* Critical failures (REQ-263). On AUTH_OK for an owner or admin, and on
     * OCD_RES_ALERTS_SUMMARY: `alerts_admin` set, and the counts. On
     * OCD_RES_ALERTS: the entries, newest first (heap). */
    int                     alerts_admin;
    uint32_t                alerts_unacked, alerts_current;
    struct ocd_alert_row {
        uint64_t id, first_ms, last_ms;
        uint32_t count;
        uint8_t  current, acked;
        char     key[OCW_MAX_ALERT_KEY + 1], message[OCW_MAX_ALERT_MESSAGE + 1];
    }                      *alert_rows;
    size_t                  n_alert_rows;
    /* SUMMARY / SUMMARY_NEED (REQ-310): the request, the span resolved for the
     * reader, and on SUMMARY the answer (heap strings). */
    uint32_t                sum_req;
    uint8_t                 sum_status;
    uint64_t                sum_id;
    int64_t                 sum_start, sum_end;
    uint64_t                sum_root;   /* OCW_SUM_THREAD: the thread's root */
    int                     sum_tz;
    char                   *sum_body, *sum_version;
    /* Every request waiting on a summary, and how many are ahead of it (0: it
     * is being made). Heap. */
    struct ocd_sum_place { uint64_t conn_id; uint32_t req_id; uint16_t position; } *sum_places;
    size_t                  n_sum_places;
    /* With sum_notice: the other connections that asked for it, each answered
     * as conn_id is (heap; their position unused). */
    struct ocd_sum_place   *sum_also;
    size_t                  n_sum_also;
    /* A finished request's notice (SUMMARY: `sum_notice` for `sum_user`, sent
     * live to conn_id if it still watches, else told as SUMMARY_READY); a
     * cancelled one's running row (`sum_row`, for the worker to stop). */
    uint64_t                sum_notice, sum_user, sum_made_at;
    /* OCD_RES_RECAP (REQ-310): the person's recap; recap_all: told to every
     * connection of theirs. OCD_RES_RECAP_QUEUED: how many requests it made. */
    ocw_recap               recap;
    uint8_t                 recap_all;
    int                     recap_queued;
    uint8_t                 sum_scope;
    uint64_t                sum_attachment;   /* SUMMARY_NEED of OCW_SUM_FILE: the file */
    int64_t                 sum_row;
    /* AUTH_OK: the person's notices not yet seen, oldest first. Heap. */
    struct ocd_sum_notice_row { uint64_t id, channel_id, start_ms, end_ms, made_at_ms; uint8_t scope, status; }
                           *sum_notices;
    size_t                  n_sum_notices;
    /* OCD_RES_PROFILE_FIELDS and AUTH_OK: the definitions, in position order. On
     * OCD_RES_PROFILE_INFO: the person's values. Heap, at most
     * OCW_MAX_PROFILE_FIELDS each. */
    struct ocd_pfd_row { uint64_t id; uint8_t kind; uint16_t position;
                        char label[OCW_PROFILE_FIELD_LABEL_MAX + 1];
                        char section[OCW_PROFILE_FIELD_SECTION_MAX + 1]; } *pfd;
    size_t                  n_pfd;
    struct ocd_pfv_row { uint64_t field_id; char value[OCW_PROFILE_FIELD_VALUE_MAX + 1]; } *pfv;
    size_t                  n_pfv;
    /* Outgoing webhooks (OCD_RES_OUTWH_*). Strings and arrays heap. */
    char                   *owh_url, *owh_events;
    uint16_t                owh_n_channels;
    uint64_t                owh_channels[OCW_OUTWH_MAX_CHANNELS];
    uint8_t                 owh_secret[OCD_OUTWH_SECRET_LEN];
    uint8_t                 owh_disabled;
    ocd_outwh_row           *owh_rows;
    size_t                  n_owh_rows;
    /* MESSAGE_VERSIONS (REQ-051): newest first. */
    struct ocd_version_row { uint64_t replaced_at; uint8_t *body; size_t len; } *mv_rows;
    size_t                  n_mv_rows;

    /* REMINDERS (REQ-283): the creator's own, soonest first. */
    struct ocd_reminder_row { uint64_t id, target_user, target_channel, message_id, next_at;
                              uint8_t repeat; char *text; } *rem_rows;
    size_t                  n_rem_rows;

    /* DELETED_FILES (REQ-052): newest deletion first. */
    struct ocd_deleted_file { uint64_t id, channel_id, size, deleted_at, deleted_by, uploader; char *name; } *df_rows;
    size_t                  n_df_rows;

    /* LINKIFIERS (MARKDOWN.md §4), in order: at sign-in, and on a change
     * (`ch_fanout`, to everyone). */
    struct ocd_linkifier_row { uint64_t id; uint16_t position; char *pattern, *address; } *lk_rows;
    size_t                  n_lk_rows;
    ocd_outwh_due           *owh_due;
    size_t                  n_owh_due;
    /* BOOKMARKS: a channel's, in order (heap, and each row's strings). */
    struct ocd_bookmark_row { uint64_t id; char *title, *address; uint8_t as_tab; } *bm_rows;
    size_t                  n_bm;

    /* CONV_CLOSED: closed (1) or open again (0). CHANNEL_INFO from an OPEN_DM:
     * the opener's conversation was closed and is open again, to tell their
     * other connections. */
    uint8_t                 conv_close, conv_reopened;

    /* A DM's conversion: who proposed it (0 none waiting), to what name (heap),
     * who has agreed; converted when it is a channel now. CHANNEL_LIST: the
     * ones waiting in this person's DMs, each so (heap). */
    struct ocd_dmconv { uint64_t channel_id, proposer; char *name; uint16_t n; uint64_t agreed[9]; }
                            dmc, *dmc_pending;
    size_t                  n_dmc_pending;
    uint8_t                 dmc_converted;   /* the channel's state goes too: it was converted, or someone left it */

    /* OCD_RES_FILE_FOLDERS: the person's folders, in order; names heap.
     * fld_push: a change, for every connection of user_id's, not the asker's alone. */
    /* OCD_RES_SIDEBAR_SUGGESTIONS: the sections their sidebar could have. */
    ocw_sidebar_suggestions suggest;
    uint32_t        email_owed;    /* OCD_RES_EMAIL_OWED, and whatever else wrote into the outbox */
    ocw_email_prefs email_prefs;   /* OCD_RES_EMAIL_PREFS, and with NOTIFY_PREFS */
    uint8_t         mail_on, mail_policy;
    char            mail_address[300];
    char           *mail_allow;
    uint64_t        mail_ticket;
    int             mail_status;

    /* OCD_RES_FILE_ACCESS: the conversation a file was posted in -- its kind
     * (OCW_CHANNEL_KIND*), its name (heap; "" for a DM) -- and its members. */
    uint8_t                 fa_kind;
    char                   *fa_name;
    uint32_t                fa_members;
    struct ocd_folder_row { uint64_t id; char *name; uint16_t position, count; uint8_t kind; } *folders;
    size_t                  n_folders;
    uint8_t                 fld_push;
    uint64_t               *starred;     /* heap; the files in their Starred */
    size_t                  n_starred;

    /* OCD_RES_CHANNEL_FEEDS: a channel's feeds (strings heap); OCD_RES_FEEDS_DUE:
     * the feeds to fetch now. */
    struct ocd_feed_row { uint64_t id, added_by, last_ok_ms; char *url, *title; uint8_t paused; } *feeds;
    size_t                  n_feeds;
    struct ocd_feed_due_row { uint64_t id; char *url, *etag, *last_modified, *last_item; } *feed_due;
    size_t                  n_feed_due;

    /* OCD_RES_WEBAPI (heap strings). */
    char                   *wa_body, *wa_target, *wa_detail;
    size_t                  wa_len;
    uint16_t                wa_status;
    uint8_t                 wa_ok;
} ocd_dbres;

typedef struct ocd_dbwriter ocd_dbwriter;

/* Open `path`, WAL + foreign_keys, migrate, start the thread. NULL on failure.
 * The identity (ARCH-66b) is kept in memory: for tests and tools. */
ocd_dbwriter *ocd_dbwriter_start(const char *path);

/* What the daemon's own start asks of the store beyond ocd_dbwriter_start, and
 * what it learns. */
typedef struct {
    const char *identity_path;   /* the identity's own file (ARCH-66b, migration 0064); NULL: in memory */
    const char *factor_key_file; /* where the factor key was kept before 0064; NULL: no factor key */
    int  too_new;                /* out: the database was written by a newer daemon */
    int  factor;                 /* out: 0 kept, 1 made, 2 taken in from the file, -1 none */
    char factor_why[256];        /* out: why there is none */
#ifdef OC_TEST_SEAMS
    int  inline_mode;            /* no threads: the caller runs the work (ocd_dbwriter_seam_run) */
#endif
} ocd_dbwriter_boot;

/* As ocd_dbwriter_start, with the identity in its own file and the factor key
 * (AUTH.md §8.6) settled before the threads start: the identity's row, or the
 * old file taken in once, or a new key -- but never a new key while second
 * steps sealed under a lost one are kept, which would leave them unopenable
 * without a word. NULL on failure; b->too_new says if that was the reason. */
ocd_dbwriter *ocd_dbwriter_start_boot(const char *path, ocd_dbwriter_boot *b);

#ifdef OC_TEST_SEAMS
/* The test builds only (OC_TEST_SEAMS): a writer with no threads, and a
 * sign-in without the page. A daemon that ships has neither. */

/* As ocd_dbwriter_start, with no threads (a test's inline mode): jobs wait
 * until ocd_dbwriter_seam_run does them on the calling thread, and the blocking
 * helpers below run them themselves rather than wait. */
ocd_dbwriter *ocd_dbwriter_seam_start_inline(const char *path);

/* In the inline mode, do every job waiting -- writes, reads and password
 * checks, and the jobs they queue in turn -- on the calling thread, until none
 * is left or what is left is held (ocd_dbwriter_hold). How many were done. */
size_t ocd_dbwriter_seam_run(ocd_dbwriter *w);
/* Whether `w` was started in the inline mode. */
int ocd_dbwriter_seam_is_inline(const ocd_dbwriter *w);
#endif

/* The issuer name this daemon's local accounts' tokens carry (AUTH.md §8.10),
 * or NULL before it is loaded. */
const char *ocd_dbwriter_local_issuer_name(ocd_dbwriter *w);
#ifdef OC_TEST_SEAMS
/* A test's shortcut past the sign-in page: the token a sign-in there would end
 * in for local account `uid`, bound to the PKCE challenge `nonce` and issued at
 * the writer's clock -- minted without the page, the password or its hash.
 * The issuer is the writer thread's alone, so call it on the thread that runs
 * the writer's work: an inline writer's caller (ocd_dbwriter_seam_start_inline).
 * malloc'd, or NULL. */
char *ocd_dbwriter_seam_mint_token(ocd_dbwriter *w, uint64_t uid, const char *nonce);
#endif
void         ocd_dbwriter_stop(ocd_dbwriter *w);
/* Ask the writer to finish, from any thread, without waiting: the transaction
 * under way commits, and nothing more is taken. ocd_dbwriter_stop asks too, then
 * joins; this alone is for the stop watch (stopwatch.h), out of time. */
void         ocd_dbwriter_ask_stop(ocd_dbwriter *w);

/* The eventfd the net thread registers in epoll; readable when results wait. */
int  ocd_dbwriter_eventfd(ocd_dbwriter *w);
/* The factor key, for the outgoing webhooks' worker, which alone opens their
 * secrets (docs/details/WEBHOOKS.md): 0 and the key, or -1 when there is none. */
int  ocd_dbwriter_factor_key(ocd_dbwriter *w, uint8_t key[OCD_FACTOR_KEY_LEN]);

/* Enable the relay source (AUTH.md §3, §8): AUTH{oidc} tokens are verified
 * against the pinned ES256 keys. Other sources are left as they are. Copies its
 * args; call once before serving traffic. `pubkey_pem` is one or more PEM
 * SubjectPublicKeyInfo blocks; `relay_origin` is where AUTH_BEGIN sends a browser
 * ("" when the box is not enrolled anywhere). Returns 0 / -1. */
/* Set the registered-user cap (AUTH.md §2, OPENCHIME_MANAGED_MAX_USERS); <=0 = unlimited. Call
 * once before serving. */
void ocd_dbwriter_set_max_users(ocd_dbwriter *w, int max_users);

#ifdef OC_TEST_SEAMS
/* Argon2id memory (KiB) for new password keys, a register job given 0, and the
 * check an unknown name gets; 0 = OCD_PW_MEM_KIB. Tests only. Call before serving. */
void ocd_dbwriter_seam_set_pw_mem(ocd_dbwriter *w, uint32_t mem_kib);
#endif
#ifdef OC_TEST_SEAMS
/* How many failed sign-ins one source may make in a minute before it is
 * refused; 0 = the daemon's own number. Tests only. Call before serving. */
void ocd_dbwriter_seam_set_source_limit(ocd_dbwriter *w, uint32_t max_failures);
#endif

int ocd_dbwriter_configure_oidc(ocd_dbwriter *w, const char *issuer,
                               const char *audience, const char *pubkey_pem,
                               const char *relay_origin);
/* The keys the relay publishes (relaykeys.h), trusted beside the pinned ones,
 * which no fetch removes; each call replaces the last. Any thread, after
 * ocd_dbwriter_configure_oidc. */
void ocd_dbwriter_set_relay_keys(ocd_dbwriter *w, const char *fetched_pem);

/* Local accounts on or off (on by default). Off, the pages refuse a password
 * and an invitation. */
void ocd_dbwriter_set_local_enabled(ocd_dbwriter *w, int on);

/* Who may join through an OIDC source (OPENCHIME_JOIN, AUTH.md §8.4).
 * NULL or "" admits nobody new. Returns -1 with a reason in `err` on a rule it
 * does not understand; call before the writer serves traffic. */
int ocd_dbwriter_configure_join_rules(ocd_dbwriter *w, const char *spec,
                                     char *err, size_t errcap);
/* Whether an emailed code may sign into a person who signs in here with a
 * provider (a constant: never); off, it is refused. Before serving. */
void ocd_dbwriter_set_email_link(ocd_dbwriter *w, int any);
/* The key a local account's TOTP secret is sealed under (AUTH.md §8.6), or NULL
 * when none could be had: an account with a second step then cannot pass it,
 * rather than passing without it. Before serving. */
void ocd_dbwriter_set_factor_key(ocd_dbwriter *w, const uint8_t *key32);
/* Whether local accounts are asked for a second step (OPENCHIME_MFA):
 * OCD_MFA_OFF never, and its page is closed; OCD_MFA_OPTIONAL when one is set
 * up; OCD_MFA_REQUIRED always -- an account with none signs in only once it has
 * set one up. Before serving. */
#define OCD_MFA_OFF      0
#define OCD_MFA_OPTIONAL 1
#define OCD_MFA_REQUIRED 2
void ocd_dbwriter_set_local_mfa(ocd_dbwriter *w, int policy);
/* How long a session lives (OCD_SESSION_TTL_MS), and how long one may go
 * unused before it is refused (OCD_SESSION_IDLE_MS; 0, never), in ms.
 * Before serving. */
void ocd_dbwriter_set_session_policy(ocd_dbwriter *w, uint64_t ttl_ms, uint64_t idle_ms);
int  ocd_dbwriter_local_mfa(ocd_dbwriter *w);
/* The issuers of this deployment's direct connections (AUTH.md §8.5): the relay
 * does not deliver their identities, and links nobody to them. Before serving. */
void ocd_dbwriter_set_direct_issuers(ocd_dbwriter *w, const char *const *issuers, int n);

/* Which sources are on (OC_AUTH_* bits), and what AUTH_BEGIN builds the relay's
 * authorize URL from. For the net loop; set before serving and never after. */
uint8_t     ocd_dbwriter_auth_methods(ocd_dbwriter *w);
/* Local accounts sign in in the browser, on the daemon's pages (AUTH.md §8.10):
 * its issuer is ready. */
int         ocd_dbwriter_local_browser(ocd_dbwriter *w);
/* The database's path, as the writer opened it: for a worker's own read-only
 * connection. */
const char *ocd_dbwriter_db_path(ocd_dbwriter *w);
const char *ocd_dbwriter_relay_origin(ocd_dbwriter *w);
const char *ocd_dbwriter_oidc_audience(ocd_dbwriter *w);

/* Override the idempotency-map retention + prune interval (ARCH-44). Production
 * defaults are 24h / 1h; tests set small values to exercise pruning. */
void ocd_dbwriter_set_idem_retention(ocd_dbwriter *w, uint64_t retention_ms,
                                    uint64_t interval_ms);

/* Allocate a zeroed job of `type` for `conn_id`. Fill in the type's fields
 * (ocd_job_set_token / ocd_job_set_body copy into heap) then submit. */
ocd_job *ocd_job_new(int type, uint64_t conn_id);
/* Free a job that was never submitted, and what it holds. */
void    ocd_job_free(ocd_job *j);
int     ocd_job_set_token(ocd_job *j, const void *tok, size_t len);
int     ocd_job_set_proof(ocd_job *j, const void *proof, size_t len);
int     ocd_job_set_email(ocd_job *j, const void *email, size_t len);
int     ocd_job_set_body(ocd_job *j, const void *body, size_t len);
/* Fill a REGISTER job (copies strings). mem_kib 0 -> the writer's Argon2id memory. */
/* REDEEM in a demo workspace: the new account's display name, which is
 * otherwise its username. */
int     ocd_job_set_display(ocd_job *j, const char *display);
int     ocd_job_set_register(ocd_job *j, const char *username, const char *password,
                            uint8_t role, uint32_t mem_kib);

/* Synchronously ensure a local account exists (bootstrap the first owner, or a
 * fixed set of accounts for tests). Runs a REGISTER job through the writer and
 * blocks for its result; returns the user id, or 0 on failure. */
uint64_t ocd_dbwriter_register_local(ocd_dbwriter *w, const char *username,
                                    const char *password, uint8_t role,
                                    uint32_t mem_kib);

/* The auth pool's hold and its count of waiting checks (authpool.h): a test's
 * knob, for putting a password change between a sign-in's fetch of the
 * credential and its check of the password. */
void   ocd_dbwriter_hold_auth(ocd_dbwriter *w, int on);
/* A test's knob: while held, the writer, the readers, or both take no job from
 * their queues, so a test can put frames between a job's submission and its
 * result. 0 releases. */
enum { OCD_DBW_HOLD_WRITER = 1, OCD_DBW_HOLD_READERS = 2, OCD_DBW_HOLD_ALL = 3 };
void   ocd_dbwriter_hold(ocd_dbwriter *w, int what);
/* How long a delete can be taken back (default two minutes); tests shorten it. */
void   ocd_dbwriter_set_restore_window_ms(ocd_dbwriter *w, uint64_t ms);
/* Test hooks (OPENCHIME_DEV_TEST_HOOKS). How many jobs of connection `conn`,
 * and of the daemon's own (conn 0), are submitted and not yet answered, plus
 * one while any result waits in the queue: 0 only once every result of them
 * has been taken by the net thread, and so sent. */
uint32_t ocd_dbwriter_outstanding(ocd_dbwriter *w, uint64_t conn);
#define OCD_DBW_EVERY UINT64_MAX   /* the jobs of every connection, and the daemon's own */
/* Run the timed sweeps now -- scheduled messages, reminders, expiring mutes --
 * as the net thread's tick would; counted as the daemon's own work, so a SYNC
 * after this is answered only once they are done. */
void   ocd_dbwriter_sweep_now(ocd_dbwriter *w);

/* A critical failure (REQ-263), from any thread: raise `key` with `message` --
 * again on the same entry while it holds -- or clear it, once it has stopped.
 * Every owner and admin connected is told the new counts. */
void   ocd_dbwriter_alert(ocd_dbwriter *w, const char *key, const char *message);
void   ocd_dbwriter_alert_clear(ocd_dbwriter *w, const char *key);
/* The jobs of `type` (OCD_JOB_*) queued for the writer or a reader, for a test
 * waiting on them. */
size_t ocd_dbwriter_jobs_waiting(ocd_dbwriter *w, int type);
size_t ocd_dbwriter_auth_waiting(ocd_dbwriter *w);

/* First-run bootstrap (REQ-024): if the tenant has no owner, mint a one-time
 * owner invite and return its raw token in `token_out` (returns 1); returns 0
 * if an owner already exists. Setup-time only (drains one result). */
int ocd_dbwriter_setup_invite(ocd_dbwriter *w, uint8_t token_out[OCW_INVITE_TOKEN_LEN]);

/* Persisted TLS identity (ARCH-66b) so the trusted certificate survives the database being
 * restored onto a new box (the cert lives in the DB, not just on local disk).
 * load returns 1 + heap cert/key PEM (caller frees) if stored, else 0; store
 * returns 1 on success. Setup-time only (each drains one result). */
int ocd_dbwriter_load_identity(ocd_dbwriter *w, char **cert_out, char **key_out);
int ocd_dbwriter_store_identity(ocd_dbwriter *w, const char *cert_pem, const char *key_pem);

/* A CA-issued certificate and the ACME account behind it (migration 0049). Any
 * member may be NULL (none kept). */
typedef struct ocd_tls_state {
    char    *acme_directory, *acme_key_pem, *acme_url;
    char    *source, *names, *chain_pem, *key_pem;
    uint64_t issued_ms, not_after_ms;
} ocd_tls_state;
void ocd_tls_state_free(ocd_tls_state *s);
/* What is kept, into `out`. Setup-time only, like ocd_dbwriter_load_identity. */
int  ocd_dbwriter_load_tls_state(ocd_dbwriter *w, ocd_tls_state *out);
/* Keep the ACME account / the certificate obtained. Any thread, while serving:
 * the job is the writer's and nothing is answered. */
void ocd_dbwriter_store_acme_account(ocd_dbwriter *w, const char *directory, const char *key_pem, const char *url);
void ocd_dbwriter_store_tls_cert(ocd_dbwriter *w, const char *source, const char *names, const char *chain_pem,
                                const char *key_pem, uint64_t issued_ms, uint64_t not_after_ms);

/* Enrollment persistence (ARCH-84), setup-time only. Load returns 1 and
 * heap-allocates privkey_pem + audience (caller frees) + *active when a row
 * exists, else 0. Store persists the keypair + audience + state; returns 1 on
 * success. */
int ocd_dbwriter_load_enrollment(ocd_dbwriter *w, char **privkey_out, char **audience_out, int *active_out);
int ocd_dbwriter_store_enrollment(ocd_dbwriter *w, const char *privkey_pem, const char *audience, int active);
/* Record the binding as active, fire and forget: no result comes back, so this
 * may run while the net loop consumes results (a managed box claims its binding
 * once it is serving). */
void ocd_dbwriter_note_enrollment_active(ocd_dbwriter *w, const char *privkey_pem, const char *audience);

/* A managed workspace's welcome: no message, no system user. With
 * `deployment_mode` OCD_DEPLOY_MANAGED (config.h), the first time #general is made
 * it is made with a welcome topic and description naming `workspace_name` (""
 * names none); a self-hosted box does nothing at all. A #general that already
 * exists is left as it is, so this runs on every boot. Returns 1 when it wrote
 * the welcome, 0 otherwise. Setup-time only. */
int ocd_dbwriter_welcome_general(ocd_dbwriter *w, int deployment_mode, const char *workspace_name);

/* A demo workspace (OPENCHIME_MODE=demo, AUTH.md §8.12): sign-up takes
 * central's signed invite as well as a token; channel topics and
 * descriptions are a moderator's; and its first start seeds sample channels
 * and messages. Call before serving. */
void ocd_dbwriter_set_demo(ocd_dbwriter *w, int on);
/* The seed, once: 1 when it was written now, 0 when it was there already. */
int ocd_dbwriter_seed_demo(ocd_dbwriter *w, const char *workspace_name);

/* Register a push device token (ARCH-85): submits + blocks for the ack; returns 1
 * on success, 0 on a bad platform/empty token. */
int ocd_dbwriter_register_device_token(ocd_dbwriter *w, uint64_t user_id, uint8_t platform, const char *token);
/* Drop a device token across all users — fire-and-forget. Called by the push
 * worker from its own thread when central reports the token stale. */
void ocd_dbwriter_prune_device_token(ocd_dbwriter *w, const char *token);

/* Whether any row names each of `n` blob keys: an attachment (avatars, emoji
 * and video posters are attachments) or a read-aloud render. The blob store's
 * sweep asks, from its own thread, on a read-only connection of its own to the
 * database at `db_path` (an ocd_blob_ref_fn, blobstore.h). 0, or -1 when the
 * database could not be read. */
int ocd_db_blob_referenced(void *db_path, const char *const *keys, size_t n, uint8_t *ref);

/* Hand a job to the writer (transfers ownership; the writer frees it). */
void       ocd_dbwriter_submit(ocd_dbwriter *w, ocd_job *j);
/* Store a summary batch through the writer and wait for it (the summary
 * worker's sink, ARCH-116): 0 stored, 1 refused because a message changed, -1.
 * The answer, when someone waits, comes back to the net loop as OCD_RES_SUMMARY. */
int        ocd_dbwriter_sum_store(ocd_dbwriter *w, const ocd_sum_answer *a, ocd_sum_new *nodes, int n);
/* Mark queued request `row` running for the worker, and wait: 1 taken, 0 when
 * it is no longer queued (its connection closed), -1. */
int        ocd_dbwriter_sum_take(ocd_dbwriter *w, int64_t row);
/* Pop the next completed result, or NULL when drained. Caller frees it. */
ocd_dbres *ocd_dbwriter_next_result(ocd_dbwriter *w);
void       ocd_dbres_free(ocd_dbres *r);

/* The daemon's transcript function (CALLS.md §1): store the transcript of call
 * `call_id`, replacing any it had -- its language (NULL for none) and `n`
 * lines, copied -- searchable by the call's people. A transcribed call's run
 * calls it as it stops (CALLS.md §8.5). Returns 0 when queued for the writer. */
int ocd_dbwriter_call_transcript(ocd_dbwriter *w, uint64_t call_id, const char *language,
                                const ocd_transcript_line *lines, size_t n);
/* The same as a job, not submitted: for the loop, which holds it for its
 * content check (DLP.md) first. NULL when out of memory. */
ocd_job *ocd_dbwriter_call_transcript_job(uint64_t call_id, const char *language,
                                         const ocd_transcript_line *lines, size_t n);

/* A call's transcript told from `from_ms` on (CALLS.md §8.5): its lines for
 * notes first when `want_notes`, else posted in the call's chat as `by` with
 * `notes` (copied; NULL for none). Any thread. 0 when queued. */
int ocd_dbwriter_transcript_post(ocd_dbwriter *w, uint64_t call_id, uint64_t by, uint32_t from_ms, int want_notes,
                                const char *notes);
/* The same as a job, not submitted (ocd_dbwriter_call_transcript_job's reason). */
ocd_job *ocd_dbwriter_transcript_post_job(uint64_t call_id, uint64_t by, uint32_t from_ms, int want_notes,
                                         const char *notes);

/* What a message's text stores beside it -- whom it mentions, and that it is an action -- for
 * one written by an import (wsimport.h) and not by the writer. On the caller's connection,
 * in its transaction. */
struct sqlite3;
void ocd_dbwriter_index_message(struct sqlite3 *db, uint64_t mid, uint64_t channel_id, const char *body, size_t len, uint64_t ts);

/* The events an outgoing webhook can be sent (WEBHOOKS.md): event `i`, or
 * NULL past the end. */
const char *ocd_dbw_owh_event_at(size_t i);

#endif /* OCD_DBWRITER_H */
