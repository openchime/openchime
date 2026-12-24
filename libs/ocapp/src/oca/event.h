/*
 * OpenChime client — the events/commands crossing the UI↔net queues (ARCH-62).
 * net→UI events report connection + protocol state; UI→net commands carry user
 * actions. Variable-length bodies are heap-owned by the struct.
 */

#ifndef OCA_EVENT_H
#define OCA_EVENT_H

#include <stdint.h>

/* For the schedule and alert-list shapes carried on events and commands: they
 * are wire types, and re-declaring them here would be a second definition to
 * keep in step (REQ-135/136). */
#include "ocw/protocol.h"
#include "oct/richtext.h"

/* Storage usage, policy, and what maintenance has reclaimed (REQ-214/215),
 * carried on OCA_EV_STORAGE and folded into the model for the frontend to
 * render. Owner/admin only — the daemon refuses the request otherwise. */
/* The largest certificate (DER) a frontend is handed to show; a larger one is
 * judged by its fingerprint alone. */
#define OCA_CERT_DER_MAX 8192

/* What an OCA_EV_ERROR is about, beside its sentence: the stable kind a frontend
 * (or a test) acts on, since the words are for a person and may change. A
 * refusal from the daemon also carries its OCW_ERR_* code. */
/* What the client says when the daemon refuses an export (EXPORT_UNAVAILABLE,
 * ARCH-135): the notice on OCA_EV_XFER that ends an OCA_CMD_EXPORT. */
#define OCA_EXPORT_UNAVAILABLE_TEXT "Export is not available right now"
/* An export's transfer tag: its attachment id with the top bit set, so it is
 * never taken for a download or fetch of the same video, whose tag is the id. */
#define OCA_EXPORT_TAG(attachment_id) ((uint64_t)(attachment_id) | (1ull << 63))

/* One of a channel's bookmarks: its standing links, in order under its header. */
typedef struct {
    uint64_t id;
    char     title[OCW_MAX_BOOKMARK_TITLE + 1];
    char    *address;   /* heap */
    uint8_t  as_tab;    /* shown as a tab, not among the chips */
} oca_bookmark;

/* One of the RSS or Atom feeds a channel follows (REQ-403). */
typedef struct {
    uint64_t id;
    char    *url;       /* heap */
    char     title[OCW_FEED_TITLE_MAX + 1];   /* "" until it has been fetched */
    uint64_t added_by;
    uint8_t  paused;    /* after failing ten times in a row */
    uint64_t last_ok_ms;
} oca_feed;

/* An app installed, or an upload waiting for approval (docs/details/APPS.md §9),
 * as Admin > Apps lists it: never a secret. `words` is what it asks for, as
 * an owner or admin reads it before approving (oca_app_describe). */
typedef struct {
    uint64_t id;             /* the install's, or the upload's while `pending` */
    uint64_t bot_user_id, by, at_ms, quarantined_at_ms;
    uint8_t  pending, update, runtime_on, in_workspace;
    uint8_t  hook_set;       /* an in-workspace app's inbound webhook address exists */
    char     app_key[64], name[64], version[32], installed_version[32], signer[100];
    char     secrets_set[512];   /* the secrets it declares that have a value, space-separated */
    char     words[2048];
} oca_app_view;

/* An account a person connected to an app (APP_LINKS). */
typedef struct {
    uint64_t install_id, user_id, at_ms;
    char     provider[64], app_name[96], user_name[96];
} oca_app_link_view;

/* An app acting as me by a user token (APP_GRANTS, APPS.md §4): the scopes
 * I approved, space-separated, when, and when it last used them (0: never). */
typedef struct {
    uint64_t install_id, granted_ms, used_ms;
    char     app_name[96], scopes[1024];
} oca_app_grant_view;

/* A slash command or shortcut of an app (APP_COMMANDS, docs/details/APPS.md
 * §6): `kind` OCW_APP_RUN_*; `alias` 1 when "/name" is this one here. */
typedef struct {
    uint64_t install_id, bot_user_id;
    uint8_t  kind, alias, channel_scoped;
    char     app_key[64], app_name[96], name[64], callback_id[64], description[256], usage_hint[256];
} oca_app_cmd;


/* A delegate key trusted for app packages: trusted now, or from the next start. */
typedef struct { char fingerprint[100]; uint64_t added_ms; uint8_t trusted; } oca_app_delegate_view;

typedef enum {
    OCA_CERR_OTHER = 0,          /* anything not named below */
    OCA_CERR_REFUSED,            /* the daemon refused a request (err_code says which) */
    OCA_CERR_AUTH,               /* the daemon refused a sign-in (err_code says which) */
    OCA_CERR_SIGNIN_CANCELLED,   /* the person stopped a sign-in */
    OCA_CERR_SIGNIN_TIMEOUT,     /* a browser sign-in was not finished in time */
    OCA_CERR_SIGNIN_UNFINISHED,  /* the browser came back without a sign-in */
    OCA_CERR_LOCAL,              /* this computer could not start what was asked */
    OCA_CERR_UNREACHABLE,        /* the server could not be reached */
    OCA_CERR_CERT,               /* the server's certificate is not the one expected */
    OCA_CERR_RECONNECTING,       /* the connection was lost; a reconnect is due */
    OCA_CERR_PROTOCOL,           /* the server spoke a protocol this client does not */
    OCA_CERR_PDM_CLOSED          /* an encrypted conversation is not open here: nothing was sent */
} oca_client_err;

/* An edited message's earlier versions (REQ-051): what each edit replaced,
 * newest first, opened for an encrypted DM; each body on the heap. */
#define OCA_MAX_VERSIONS 20
typedef struct oca_versions {
    uint64_t channel_id, message_id;
    uint16_t n;
    uint64_t replaced_at[OCA_MAX_VERSIONS];
    char    *body[OCA_MAX_VERSIONS];
} oca_versions;
void oca_versions_free(oca_versions *v);

/* A reminder I made (REQ-283): for me or another person (`target_user`) or a
 * channel (`target_channel`), next at `next_at`, repeating by OCW_REPEAT_*. */
typedef struct oca_reminder {
    uint64_t id, target_user, target_channel, message_id, next_at;
    uint8_t  repeat;
    char     text[OCW_REMINDER_TEXT_MAX + 1];
} oca_reminder;

/* A file a delete detached that I may restore (REQ-052). */
typedef struct oca_deleted_file {
    uint64_t id, channel_id, size, deleted_at, deleted_by, uploader;
    char     name[256];
} oca_deleted_file;

/* A workspace linkifier (MARKDOWN.md §4), as told. */
typedef struct oca_linkifier {
    uint64_t id;
    uint16_t position;
    char     pattern[OCT_RE_PATTERN_MAX + 1];
    char     address[OCT_LINKIFY_TEMPLATE_MAX + 1];
} oca_linkifier;

typedef struct {
    uint64_t total_bytes, avail_bytes, attach_bytes, attach_count;
    uint64_t rec_orphan, rec_expired, rec_evicted, last_reclaim_ms;
    uint64_t max_age_days, reserve_bytes;
    uint8_t  evict_enabled, under_pressure;
} oca_storage_view;

/* The workspace's usage (REQ-043), carried on OCA_EV_USAGE and kept in the model
 * for the console's Usage tab. Owner/admin only. A channel with an empty name is
 * a private one the reader is not in: shown as "private channel". */
typedef struct {
    uint16_t       days, n_days, n_weeks, n_channels;
    /* The daemon's memory for heavy work (MiB), what it holds, and how many jobs
     * wait per stream: voice input, read-aloud, exports, recordings, summaries. */
    uint32_t       heavy_budget_mb, heavy_held_mb;
    uint16_t       heavy_waiting[OCW_HEAVY_STREAMS];
    ocw_usage_day   day[OCW_USAGE_MAX_DAYS];     /* oldest first */
    ocw_usage_week  week[OCW_USAGE_MAX_WEEKS];   /* oldest first */
    struct {
        uint64_t id;
        uint32_t messages;
        uint8_t  is_private;
        char     name[128];
    } channel[OCW_USAGE_TOP_CHANNELS];          /* busiest first */
} oca_usage_view;

/* One audit entry as the frontend sees it (REQ-251). Fixed-size strings: a page
 * is bounded and short-lived, so this avoids per-entry heap churn. */
typedef struct {
    uint64_t at_ms;
    uint64_t actor_id;
    uint64_t target_id;
    char     actor_name[64];
    char     action[48];
    char     target[64];
    char     detail[96];
    uint8_t  family;    /* 1 admin, 2 account, 3 security, 4 moderation */
    uint8_t  outcome;   /* 1 ok, 0 denied/failed */
    uint64_t channel_id; /* the channel it happened in; 0 none */
} oca_audit_view;

/* One of the daemon's critical failures as an owner or admin sees it (REQ-263). */
typedef struct {
    uint64_t id, first_ms, last_ms;
    uint32_t count;
    uint8_t  current, acked;
    char     key[OCW_MAX_ALERT_KEY + 1];
    char     message[OCW_MAX_ALERT_MESSAGE + 1];
} oca_srvalert_view;

/* A call as the model holds it (REQ-150, REQ-301-305, CALLS.md §1): what
 * CALL_STATE says of a call in Calls home, or -- on CALL_JOINED / CALL_ROSTER --
 * of the call this client is in, with each participant's slot. `from_channel`
 * is the conversation it was started from, 0 for none. Heap-owned by the event
 * and handed to the model, which keeps its own copy. */
typedef struct {
    uint64_t from_channel, call_id, starter, started_at;
    uint64_t chat_channel;   /* the call's own chat: a conversation in no list */
    uint8_t  recording;      /* it is being recorded (CALLS.md §8) */
    uint64_t rec_by;         /* ...started by this user; 0 when not recorded */
    char     subject[OCW_CALL_SUBJECT_MAX + 1];
    uint32_t epoch;
    uint8_t  ended;
    uint8_t  my_slot;
    uint16_t n_parts, n_invited;
    uint64_t parts[OCW_MAX_CALL_PARTICIPANTS];
    uint8_t  slots[OCW_MAX_CALL_PARTICIPANTS];
    uint8_t  away[OCW_MAX_CALL_PARTICIPANTS];   /* connection gone, seat held (OCW_CALL_PART_AWAY) */
    uint8_t  camera[OCW_MAX_CALL_PARTICIPANTS]; /* camera on (OCW_CALL_PART_CAMERA, REQ-160) */
    uint8_t  recorder[OCW_MAX_CALL_PARTICIPANTS]; /* the Recorder (OCW_CALL_PART_RECORDER, CALLS.md §8) */
    uint64_t invited[OCW_MAX_CALL_INVITES];
    uint64_t sharer;      /* who began sharing a screen last, 0 for nobody (REQ-161) */
    uint8_t  n_sharers;   /* everyone sharing, in the order they began */
    uint64_t sharers[OCW_MAX_CALL_SHARERS];
    /* Its transcript (REQ-306, CALLS.md §8.5), for the call this client is in:
     * on, who started it, and whose speech is taken. */
    uint8_t  tr_on;
    uint64_t tr_by;
    uint16_t n_tr_consent;
    uint64_t tr_consent[OCW_MAX_CALL_PARTICIPANTS];
} oca_call_view;

/* A call as the history lists it (CALLS.md §1), as this user saw it: one row
 * of CALL_HISTORY_PAGE. `flags` OCW_CALL_HIST_*; `end_reason` OCW_CALL_ENDED_*. */
typedef struct {
    uint64_t call_id, starter, started_at, ended_at, from_channel, chat_channel;
    uint8_t  end_reason, flags;
    uint16_t n_people;
    uint8_t  n_faces;                           /* who took part, first joined first */
    uint64_t faces[OCW_CALL_HIST_FACES];
    char     subject[OCW_CALL_SUBJECT_MAX + 1];
} oca_call_hist_view;
/* One page of the history: `before_ms` what was asked for (0 the newest). */
typedef struct {
    uint64_t          before_ms;
    uint16_t          count;
    uint8_t           more;
    oca_call_hist_view rows[OCW_CALL_HISTORY_PAGE];
} oca_call_history_view;

/* A call's page (CALLS.md §1): its people's stays, who was asked, the
 * timeline, its recordings and its transcript's lines from `line_from`.
 * Heap-owned with its lines (oca_call_page_view_free). */
typedef struct { uint64_t at, user_id; uint8_t kind; char detail[OCW_CALL_SUBJECT_MAX + 1]; } oca_call_event_view;
typedef struct { uint64_t id, speaker; uint32_t start_ms, end_ms; char *text; } oca_call_line_view;
typedef struct {
    uint64_t           call_id, starter, started_at, ended_at, from_channel, chat_channel;
    uint8_t            end_reason;
    char               subject[OCW_CALL_SUBJECT_MAX + 1];
    uint16_t           n_stays, n_invitees, n_events, n_recordings;
    ocw_call_stay       stays[OCW_CALL_PAGE_STAYS];
    ocw_call_invitee    invitees[OCW_CALL_PAGE_INVITEES];
    oca_call_event_view events[OCW_CALL_PAGE_EVENTS];
    ocw_call_recording  recordings[OCW_CALL_PAGE_RECORDINGS];
    uint8_t            has_transcript;
    char               transcript_lang[16];
    uint32_t           n_lines_total, line_from;
    uint32_t           n_lines;          /* held: the model's copy gathers pages of them */
    oca_call_line_view *lines;
} oca_call_page_view;
void oca_call_page_view_free(oca_call_page_view *p);

/* One user group (REQ-307), whole, as a GROUP_INFO says it. */
typedef struct {
    uint64_t  id, created_by;
    char      handle[OCW_GROUP_HANDLE_MAX + 1];
    char      name[OCW_GROUP_NAME_MAX + 1];
    char      description[OCW_GROUP_DESC_MAX + 1];
    uint16_t  n_members;
    uint64_t  members[OCW_MAX_GROUP_MEMBERS];
} oca_group_view;
/* A poll (REQ-225, ARCH-119) as the daemon last told it: its definition and
 * tallies, and this user's own selection, a bit per option, in `mine`. The
 * question is the message body. OCW_POLL_* in `flags`; on an event,
 * OCW_POLL_HAS_MINE says whether `mine` is known -- a tally sent to the whole
 * conversation leaves the selection the model already holds alone. */
typedef struct {
    uint8_t  flags, n_options;
    uint64_t close_at_ms;      /* 0: never closes */
    uint32_t voters;           /* people, not picks */
    uint16_t mine;
    char     labels[OCW_POLL_MAX_OPTIONS][OCW_POLL_OPTION_MAX + 1];
    uint32_t counts[OCW_POLL_MAX_OPTIONS];
} oca_poll_view;
/* A to-do list as the daemon last told it: its author, title and every task,
 * in order. Strings heap; oca_todo_view_free releases it all. On an event it is
 * one TODO frame's range: tasks[0, todo_n) are tasks [todo_first, ...) of
 * `total`. */
typedef struct { char *name, *desc; uint8_t done; uint64_t done_by, done_at_ms; } oca_todo_task_view;
typedef struct {
    uint64_t author_id;
    char    *title;
    uint16_t total;
    uint16_t cap;                /* entries in `tasks` */
    oca_todo_task_view *tasks;
} oca_todo_view;

/* One of a person's own file folders (REQ-143), as FILE_FOLDERS says it. */
typedef struct {
    uint64_t id;
    char     name[OCW_FOLDER_NAME_MAX + 1];
    uint16_t position;
    uint16_t count;        /* the files in it they can read now */
    uint8_t  kind;         /* OCW_FOLDER_KIND_* */
} oca_file_folder;
void oca_todo_view_free(oca_todo_view *t);

/* net thread -> UI thread */
enum {
    OCA_EV_CONNECTED = 1,   /* TLS + handshake up */
    OCA_EV_AUTH_OK,         /* authenticated; user_id set */
    OCA_EV_AUTH_BROWSER,    /* a browser sign-in is waiting: body = the URL to open */
    OCA_EV_AUTH_DEVICE,     /* a device code is waiting (AUTH.md §8.11): body = the URL, topic =
                            * the code to enter, preview = the daemon's fingerprint in hex where
                            * no authority vouches for it (else ""), count = seconds it lasts */
    OCA_EV_CERT_UNTRUSTED,  /* the server's certificate is not one to trust: body = its
                            * SHA-256 in hex; der = the certificate; status = 1 if it
                            * replaced one trusted before */
    OCA_EV_SIGNED_OUT,      /* the session was refused and there is nothing to fall back on:
                            * the person has to sign in again, and the thread has stopped */
    OCA_EV_WORKSPACE_INFO,  /* a WORKSPACE_INFO: status=deployment_mode, count=max_users, body=name, ws_mode, size=max_video_size, ws_audience */
    OCA_EV_MESSAGE,         /* a BROADCAST: channel/author/message_id/time + body */
    OCA_EV_CHANNEL,         /* a CHANNEL_LIST entry / CHANNEL_INFO: channel_id + name(body)
                              + status, plus topic (author_name) and archived (REQ-034/035) */
    OCA_EV_PRESENCE,        /* a PRESENCE_UPDATE: user_id + status */
    OCA_EV_REACTION,        /* a REACTION_UPDATED: channel/message/user + emoji/op/count */
    OCA_EV_EDIT,            /* a MSG_EDITED: channel/message + new body */
    OCA_EV_DELETE,          /* a MSG_DELETED: channel/message tombstone */
    OCA_EV_RESTORE,         /* a MSG_RESTORED: channel/message back, `body`; its files follow as ATTACH */
    OCA_EV_TYPING,          /* a TYPING_UPDATE: user_id is typing in channel_id */
    OCA_EV_THREAD_REPLY,    /* a THREAD_REPLY: parent_id/message + body + count */
    OCA_EV_THREAD_END,      /* a THREAD: the LIST_THREAD replay is complete (parent_id) */
    OCA_EV_THREAD_META,     /* a THREAD_META: message_id + reply count (backfill) */
    OCA_EV_SEARCH_RESULT,   /* a SEARCH_RESULTS entry: channel/message/author + snippet(body) */
    OCA_EV_REACTIONS,       /* a REACTIONS entry: message_id + one reactor (user_id + emoji) */
    OCA_EV_DND,             /* a NOTIFY_PREFS header (frame start): status=enabled, count=(start<<16|end) */
    OCA_EV_SNOOZE,          /* a SNOOZE: server_time = when the pause ends, 0 = not paused (REQ-278) */
    OCA_EV_READ_RECEIPTS,   /* READ_RECEIPTS: status = 1 if I share my read receipts (REQ-090) */
    OCA_EV_SCHEDULE,        /* a SCHEDULE frame: the recurring allowed-hours schedule (REQ-136) */
    OCA_EV_ALERT_PREFS,     /* an ALERT_PREFS frame: my keywords + priority people (REQ-135) */
    OCA_EV_MUTED_USERS,     /* a MUTED_USERS frame: everyone I have muted, in `ids`/`n_ids` */
    OCA_EV_SEARCH_EXCLUDED, /* a SEARCH_EXCLUDED frame: what I leave out of search, in `ids`/`n_ids` */
    OCA_EV_BLOCKS,          /* a BLOCKS frame: whom I block (`ids`/`n_ids`), my DM privacy in `status` */
    OCA_EV_FILE_FOLDERS,    /* a FILE_FOLDERS frame: all my folders, in `folders`/`n_folders` (REQ-143) */
    OCA_EV_INVITEE_JOINED,  /* INVITEE_JOINED: user_id, someone this person's invitation brought in */
    OCA_EV_SIDEBAR_SUGGESTIONS, /* the sections my sidebar could have, in `suggest` (heap) */
    OCA_EV_FILE_ACCESS,     /* FILE_ACCESS_INFO: message_id the file, channel_id where it was posted, op its kind, body its name, fa_members */
    OCA_EV_BLOCK_LIST,      /* a BLOCK_LIST: per block, blocker, blocked and since, three to an entry in `ids` */
    OCA_EV_THREAD_SUMMARY,  /* one aggregated thread (REQ-062): a list entry AND the push */
    OCA_EV_THREADS_END,     /* the thread list's terminator */
    OCA_EV_NOTIFY_PREF,     /* a NOTIFY_PREFS entry: channel_id + level(op) */
    OCA_EV_USER_UPDATED,    /* a USER_UPDATED: user_id + role(status) + disabled(op) */
    OCA_EV_INVITE,          /* an INVITE_CREATED: body=token, op=role, server_time=expires_at */
    OCA_EV_CREDENTIAL_RESET,/* a CREDENTIAL_RESET: user_id, body=the reset's token */
    /* One outstanding invite (message_id=invite_id, op=role,
     * server_time=expires_at, user_id=created_by); END terminates a list; REVOKED is
     * the ack. No token: only its hash is stored, so a list cannot carry one. */
    OCA_EV_INVITE_ROW,
    OCA_EV_INVITE_END,
    OCA_EV_INVITE_REVOKED,
    /* A PROFILE_INFO (53): user_id + the fields, carried in the ev's slices. */
    OCA_EV_PROFILE_INFO,
    /* one census row (channel_id + count in `count`); BEGIN clears. */
    /* REQ-182: one live session (message_id=id, server_time=created, pinned_at=last
     * seen, channel_id=expiry, op=is-current, body=device label); END terminates. */
    OCA_EV_SESSION_ROW,
    OCA_EV_SESSIONS_END,
    OCA_EV_FILE_CHANNELS_BEGIN,
    OCA_EV_FILE_CHANNEL,
    OCA_EV_USER,            /* a USER_LIST entry: user_id + name(body) + role(status) + disabled(op) */
    OCA_EV_WEBHOOK_INFO,    /* a WEBHOOK_INFO: message_id=webhook_id + channel_id + body=token (shown once) */
    OCA_EV_WEBHOOK,         /* a WEBHOOK_LIST entry: message_id=webhook_id + channel_id + body=label + op=disabled */
    OCA_EV_WEBHOOK_DELETED, /* a WEBHOOK_DELETED: message_id=webhook_id */
    OCA_EV_ATTACHMENT,      /* a message's attachment: channel_id + message_id + parent_id=attachment_id + server_time=size + body=filename + author_name=mime */
    OCA_EV_SNIPPET_EDITED,  /* a snippet replaced on its message: the attachment's fields, attach_id the old one (REQ-226) */
    OCA_EV_ATTACHMENT_DATA, /* in-memory download finished: message_id=attachment_id, count=bytes, body=the bytes (NOT a C string), op=the preview rung asked for (0: the original was) */
    OCA_EV_XFER,            /* a transfer notice: op=phase (0 progress, 1 done, 2 error), body=status text
                            * (NULL on a bare progress tick), xfer_tag/xfer_done/xfer_total */
    OCA_EV_MEDIA_POSTED,    /* the daemon has a video message, audio clip or snippet: xfer_tag, attach_id = the video, channel_id */
    OCA_EV_READ_STATE,      /* channel_id: mark its currently-loaded messages read (replayed cache is not "unread") */
    /* Custom emoji (REQ-072): BEGIN clears the catalogue, then one per entry —
     * the same shape as the settings snapshot below, and for the same reason: the
     * server's list is the whole truth. */
    OCA_EV_EMOJI_BEGIN,
    OCA_EV_EMOJI,
    OCA_EV_SETTINGS_BEGIN,  /* a CLIENT_SETTINGS frame start: clears the synced bucket before its entries */
    OCA_EV_SETTING,         /* one synced setting: author_name=key, body=value */
    OCA_EV_PROFILE,         /* a PROFILE_UPDATED: user_id + body=display_name (own = the change ack) */
    OCA_EV_READ_CURSOR,     /* a READ_CURSOR: user_id read up to message_id in channel_id (seen-by) */
    OCA_EV_STORAGE,         /* a STORAGE_STATUS: usage + policy report (REQ-214) */
    OCA_EV_USAGE,
    OCA_EV_HEAVY_QUEUED,    /* HEAVY_QUEUED: status the kind (OCW_HEAVY_KIND_*), message_id the id */           /* a USAGE: the workspace's usage figures (REQ-043): `usage` */
    OCA_EV_AUDIT_BEGIN,     /* an AUDIT_PAGE starts: clears the model's page */
    OCA_EV_AUDIT,           /* one audit entry (REQ-251) */
    OCA_EV_SRVALERTS,       /* an ALERTS_SUMMARY (REQ-263): count = unacknowledged, srvalert_current */
    OCA_EV_SRVALERT_BEGIN,  /* an ALERTS answer starts: clears the model's list */
    OCA_EV_SRVALERT,        /* one entry of it: `srvalert` */
    OCA_EV_PIN,             /* a PIN_UPDATED: channel/message + user_id=pinner, op=add/remove,
                              server_time=when it was pinned (REQ-230) */
    OCA_EV_PINNED_MSG,      /* one entry of a pins list: message/author/body + pinner in user_id */
    OCA_EV_PINS_END,        /* the pins list is complete: channel_id + count */
    OCA_EV_CHAN_MEMBER,     /* one channel member: channel_id + user_id + status=role,
                              server_time=joined_at (REQ-031) */
    OCA_EV_CHAN_MEMBERS_END,/* the member list is complete: channel_id + count */
    OCA_EV_FILE,            /* one shared file (REQ-143): attach_id + its own channel_id +
                              message_id it was posted with + author_id=uploader +
                              size/reclaimed + body=filename, emoji=mime */
    OCA_EV_FILES_END,       /* the files list is complete: channel_id + count */
    OCA_EV_SAVED_UPDATED,   /* a message was saved/unsaved: message_id + op (REQ-231) */
    OCA_EV_COLLAPSED,       /* a message folded away (op 1) or opened (op 0) for me: message_id + op */
    OCA_EV_FOUND_AT_TIME,   /* the message at a time (jump to a date): channel_id, parent_id,
                              message_id (0 none), server_time, op = 1 at or after the time */
    OCA_EV_MESSAGE_MOVED,   /* a MESSAGE_MOVED (REQ-053): message_id, channel_id = where it was,
                              to_channel, parent_id = the thread it went into (0 a top
                              level), count = how many moved */
    OCA_EV_SAVED_MSG,       /* one saved item (streamed) */
    OCA_EV_SAVED_END,       /* the saved list is complete: count */
    OCA_EV_TODO_ITEM,       /* one to-do (REQ-231): message_id its id, body its text, due_at, remind_at, done_at,
                             * server_time when made, op 1 when deleted */
    /* Drafts (REQ-223). One draft — a list entry AND the device-sync push, which
     * the model folds identically: channel_id, message_id = thread root,
     * server_time = updated_ms, body (empty means it is gone). END completes a
     * LIST and lets the model drop anything the server did not mention. */
    OCA_EV_DRAFT,
    OCA_EV_DRAFTS_END,
    /* One scheduled message — a list entry AND the push, folded identically:
     * message_id = its id, channel_id, server_time = send_at_ms, op = state,
     * body, author_name = the failure reason when there is one. */
    OCA_EV_SCHEDULED,
    OCA_EV_SCHEDULED_END,
    OCA_EV_ACTIVITY,        /* one activity item: status=kind, user_id=actor (REQ-139) */
    OCA_EV_ACTIVITY_END,    /* the feed is complete: count + pinned_at = seen watermark */
    OCA_EV_FOUND,           /* a workspace started by its name was looked up: status = oca_resolve_status,
                             * body = its server's host, count = the port */
    OCA_EV_DISCONNECTED,    /* connection dropped/closed */
    OCA_EV_BACKOFF,         /* next reconnect attempt: server_time = deadline (ms), 0 = clear */
    OCA_EV_ERROR,           /* protocol/transport error; body = human message,
                            * err_kind = OCA_CERR_*, err_code = the daemon's OCW_ERR_* */
    /* REQ-287: people you named who are not in this channel. body = their names,
     * comma-joined for display; `peers`/`n_peers` carry their ids so the client
     * can offer to add them; status packs can_add|is_private. */
    OCA_EV_MENTION_UNRESOLVED,
    /* A link preview (REQ-222, ARCH-105): channel_id + message_id, body = the
     * url, topic = the fetched title, preview = the description — reusing the
     * three heap slots the way ATTACHMENT reuses author_name for a mime type.
     * Arrives after the BROADCAST it belongs to (or on replay), and again for
     * the same url if the daemon re-fetched: the fold is an upsert. */
    OCA_EV_UNFURL,
    OCA_EV_FORWARD,
    OCA_EV_ACTION,     /* a message's action (REQ-058): its own frame, or a replay's */
    /* A poll's definition and tallies (REQ-225): channel_id + message_id, the
     * poll in `poll`. After the message it belongs to, live or replayed. */
    OCA_EV_POLL,
    OCA_EV_TODO,            /* a to-do list's state: channel_id, message_id, todo (one range) */
    /* One row of a who-voted answer: message_id, user_id, `poll_option`. */
    OCA_EV_POLL_VOTERS,
    /* Read-aloud (REQ-291-295, ARCH-111). TTS_INFO replaces what the client knows
     * about the daemon's speech: a BEGIN, then one VOICE per voice, as the emoji
     * and settings lists do. body on BEGIN is the model version, topic the
     * preview sentence; on VOICE, body is the id, topic the label and preview
     * the BCP 47 language it speaks -- the third slot, borrowed the way
     * OCA_EV_UNFURL borrows its own. */
    /* The features this daemon offers, by name (CAPABILITIES): body is the names
     * joined by commas, and replaces what was known -- sent on every connection. */
    OCA_EV_CAPABILITIES,
    OCA_EV_WORKSPACE_SETTINGS,  /* body: "key\x1fvalue\x1e..." -- all of them, replacing what was held */
    OCA_EV_TTS_BEGIN,
    OCA_EV_TTS_VOICE,
    /* One message's speech has arrived, ready to play: message_id, count=bytes,
     * body=the MP4 (NOT a C string). The model owns it from here. */
    OCA_EV_LISTEN_AUDIO,
    /* A voice's audition has arrived, ready to play: body = the MP4 (owned by the
     * event until the model takes it), count = its length. */
    OCA_EV_VOICE_PREVIEW,
    /* ...or it will not: message_id, status = the reason code (0 = nothing to
     * say). Talking mode moves on rather than stopping. */
    OCA_EV_LISTEN_SKIP,
    /* Voice input (ARCH-112). STT_INFO: body = model version, topic = language,
     * count = the longest segment in ms (0 = not offered). */
    OCA_EV_STT_INFO,
    /* A segment answered: count = segment id, op = mode, channel_id and
     * parent_id (the thread root) = where it was spoken, message_id = the
     * message free talk posted (0 in push to talk or when nothing was heard),
     * body = the words. */
    OCA_EV_STT_TEXT,
    /* A segment refused: count = segment id, op = mode, status = the reason
     * code (it does not fit a uint8_t, so it rides `size`). */
    OCA_EV_STT_ERROR,
    /* The keyring refused to keep this workspace's sign-in or the certificate
     * the person trusted: they will be asked again at the next launch. Raised
     * once a run per workspace. */
    OCA_EV_KEYRING_REFUSED,
    /* Calls (REQ-150, REQ-301-305, CALLS.md §1). STATE: a call for Calls
     * home, in `call` (ended set when it is over). JOINED: this client is in
     * the call in `call`. ROSTER: that call's participants changed. LEFT: this
     * client is in no call any more (left, ended, moved to another device);
     * call_id says which. ERROR: a call request refused, the reason code in
     * `size`. REJOINING: put out of the call call_id by something other than
     * its own act -- the connection, a sweep, a moved media path -- and getting
     * back in; a JOINED ends it, or LOST, which says it could not be done
     * (PROTOCOL.md §5.17). */
    /* SEARCH_CHANNEL_INFO: channel_id's query (body), scope (op), creator (user_id). */
    OCA_EV_SEARCH_CHANNEL_INFO,
    OCA_EV_CALL_STATE,
    OCA_EV_CALL_JOINED,
    OCA_EV_CALL_ROSTER,
    OCA_EV_CALL_LEFT,
    OCA_EV_CALL_ERROR,
    OCA_EV_CALL_REJOINING,
    OCA_EV_CALL_LOST,
    /* CALL_TRANSCRIPTION: the call's transcript on or off, and who consents
     * (`call`'s tr_* fields; call_id). */
    OCA_EV_CALL_TRANSCRIPTION,
    /* CALL_CAPTION: a line heard: call_id, user_id who said it, body the words. */
    OCA_EV_CALL_CAPTION,
    /* CALL_HISTORY: a page of this user's calls (`call_hist`), newest first.
     * CALL_PAGE: one call's page (`call_page`). CALL_DELETED: an admin deleted
     * call_id's transcript (op OCW_CALL_DEL_TRANSCRIPT) or its recording
     * `message_id` (op OCW_CALL_DEL_RECORDING). CALLS.md §1, §8. */
    OCA_EV_CALL_HISTORY,
    OCA_EV_CALL_PAGE,
    OCA_EV_CALL_DELETED,
    /* CHANNEL_DESCRIPTION (REQ-034): channel_id + description in body ("" = none).
     * The answer to a fetch and the announcement of a change are one frame. */
    OCA_EV_CHANNEL_DESCRIPTION,
    OCA_EV_MESSAGE_VERSIONS,  /* `versions`: an edited message's earlier versions (REQ-051) */
    OCA_EV_REMINDERS,         /* `rems`: the reminders I made (REQ-283), whole */
    OCA_EV_DELETED_FILES,     /* `dfiles`: the files I may restore (REQ-052) */
    OCA_EV_LINKIFIERS,        /* `lks`: the workspace's linkifiers, whole */
    /* User groups (REQ-307-309). GROUP carries `group` whole; GROUP_DELETED names
     * message_id; GROUPS_END closes a list (count); CHANNEL_GROUPS gives a
     * channel's groups in `groups`/`n_groups`. */
    OCA_EV_GROUP,
    OCA_EV_GROUP_DELETED,
    OCA_EV_GROUPS_END,
    OCA_EV_CHANNEL_GROUPS,
    /* After a member list: who is in the channel only through a group
     * (REQ-309), in `ids`/`n_ids`. */
    OCA_EV_CHANNEL_VIA_GROUP,
    /* After MENTION_UNRESOLVED: how many the message could not reach in all
     * (count), beyond the names it listed (REQ-308). */
    OCA_EV_MENTION_UNRESOLVED_MORE,
    /* How this workspace signs people in, from the AUTH_CHALLENGE of every
     * connection: `count` holds one bit per source kind, 1u << OCW_SOURCE_*, and
     * body the ids of its browser sources, each ended by "\n". */
    OCA_EV_SIGNIN_SOURCES,
    /* The workspace moved (WORKSPACE_ADDRESS): what was kept is filed under the
     * new key, in `body`, and the next connection dials it. A frontend showing the
     * workspace by its old key relabels it. */
    OCA_EV_WORKSPACE_MOVED,
    /* SERVER_BUILD: the daemon's build id, in `body`. */
    OCA_EV_SERVER_BUILD,
    /* SUMMARY (REQ-310): the answer to one SUMMARIZE, named by `req_id`.
     * `status` is OCW_SUM_*; `body` the summary as JSON when OK, otherwise a
     * sentence saying why. `channel_id`, `span_start`/`span_end` and
     * `summary_id` as the daemon sent them. */
    OCA_EV_SUMMARY,
    /* SUMMARY_QUEUED: where the SUMMARIZE named by `req_id` stands; `count` is
     * how many requests are ahead of it, 0 once it is being made. */
    OCA_EV_SUMMARY_QUEUED,
    /* SUMMARY_READY: a summary made while its asker was not watching.
     * `summary_id` is the notice, `channel_id`, `sum_scope`, `span_start`/
     * `span_end` what was asked, `status` whether it was made, `made_at` when. */
    OCA_EV_SUMMARY_READY,
    /* PDM: an encrypted DM's session (PRIVATE-DM.md, libs/ocapp/src/oca/pdm.h).
     * `channel_id` is the DM's channel, `user_id` the other person, `pdm_kind`
     * what happened, `pdm_safety` the safety words, `pdm_reason` why it ended.
     * What is said in it comes as in any DM (OCA_EV_MESSAGE and the rest). */
    OCA_EV_PDM,
    /* PROFILE_FIELDS: the workspace's own profile fields, `pfs[0..n_pfs)`
     * with `text` the label, in position order. */
    OCA_EV_PROFILE_FIELDS,
    /* Agents and their tokens (docs/details/MCP.md §3.1). AGENT_TOKEN: a token
     * minted, the only time it is sent -- `user_id` the agent, `message_id` the
     * token's id, `body` the token, `topic` its scopes. AGENT_TOKENS_BEGIN:
     * `user_id`'s list follows, replacing what was held. AGENT_TOKEN_ROW: one
     * token of it, never the token -- `message_id` its id, `body` its name,
     * `topic` its scopes, `author_id` who minted it, `created_at`, `server_time`
     * its last use (0 never), `preview` where from. */
    OCA_EV_AGENT_TOKEN,
    OCA_EV_AGENT_TOKENS_BEGIN,
    OCA_EV_AGENT_TOKEN_ROW,
    /* A build's release notes (PROTOCOL.md §5.16r): `size` central's status
     * (200, 404), or 0 when they could not be fetched; `body` its body. */
    OCA_EV_RELEASE_NOTES,
    /* A test harness's barrier answered (SYNC_DONE): `message_id` the token. */
    OCA_EV_SYNC_DONE,
    /* A person's AI clients (AUTH.md §8.13). CONNECTION_REQUEST: what a code
     * names -- `preview` the code, `body` the client's name, `topic` where it
     * returns. CONNECTION_DECIDED: `status` 1 approved, 0 declined, `body` the
     * client's name. CONNECTIONS_BEGIN: a list follows, `status` 1 everyone's,
     * replacing what was held. CONNECTION_ROW: one -- `message_id` its id,
     * `user_id` whose, `topic` their name, `body` the client's, `created_at`,
     * `server_time` its last use (0 never), `parent_id` its end (0 none),
     * `count` its lifetime in days (0 never). */
    OCA_EV_CONNECTION_REQUEST,
    OCA_EV_CONNECTION_DECIDED,
    OCA_EV_CONNECTIONS_BEGIN,
    OCA_EV_CONNECTION_ROW,
    /* Outgoing webhooks (docs/details/WEBHOOKS.md). OUTWH_SECRET: a webhook
     * saved, the only time its secret is sent -- `message_id` its id, `body`
     * the secret. OUTWH_BEGIN: the list follows, replacing what was held.
     * OUTWH_ROW: one webhook, never its secret -- `message_id` its id, `body`
     * its address, `topic` its events, `preview` why it was turned off,
     * `status` 1 on, `author_id` who made it, `created_at`, `ids` its
     * channels. */
    OCA_EV_OUTWH_SECRET,
    OCA_EV_OUTWH_BEGIN,
    OCA_EV_OUTWH_ROW,
    /* Apps (docs/details/APPS.md §9): APP_ROW one of the list (`app`, heap, the
     * model takes it), APPS_END the list whole; APP_SECRETS an install's,
     * once: `message_id` it, `body` the bot token, `topic` the app-level token,
     * `preview` the signing secret; APP_REFUSED why, in `body`; APP_DELEGATES
     * the delegate keys (`dels`, heap, the model takes it); APP_CODE the app
     * an install by OAuth names (`app`, heap, the model takes it), `body` the
     * code, `topic` where the app returns. */
    OCA_EV_APP_ROW,
    OCA_EV_APPS_END,
    OCA_EV_APP_SECRETS,
    OCA_EV_APP_REFUSED,
    OCA_EV_APP_DELEGATES,
    OCA_EV_APP_CODE,
    /* APP_HOOK an inbound webhook's address, once: `message_id` the install,
     * `body` it; APP_LINKS the connected accounts (`links`, heap, the model
     * takes it), `status` 1 everyone's; APP_GRANTS the apps acting as me
     * (`grants`, heap, the model takes it). */
    OCA_EV_APP_HOOK,
    OCA_EV_APP_LINKS,
    OCA_EV_APP_GRANTS,
    /* EPHEMERAL: a message only this person sees, never stored: message_id its
     * id, channel_id, author_id, server_time, parent_id its thread, body. */
    OCA_EV_EPHEMERAL,
    OCA_EV_APP_COMMANDS,    /* APP_COMMANDS: channel_id, app_cmds/n_app_cmds the whole list (heap, taken by the model) */
    OCA_EV_MESSAGE_BLOCKS,  /* MESSAGE_BLOCKS: channel_id, message_id, blocks its JSON ("" none) */
    OCA_EV_APP_VIEW,        /* APP_VIEW: a modal or the Home tab (app_op, message_id, app_install, app_bot, body, blocks, app_errors) */
    OCA_EV_APP_OPTIONS,     /* APP_OPTIONS: req_id the request, blocks the options' JSON ("" none), body why none */
    OCA_EV_ALT_TEXT,        /* ALT_TEXT: channel/message, parent_id the attachment, body the description */
    OCA_EV_BOOKMARKS,       /* BOOKMARKS: channel_id, bms/n_bms the whole list (heap, taken by the model) */
    OCA_EV_CHANNEL_FEEDS,   /* CHANNEL_FEEDS: channel_id, feeds/n_feeds the whole list (heap, taken by the model) */
    OCA_EV_CONV_CLOSED,     /* CONVERSATION_CLOSED: channel_id, op 1 closed / 0 open */
    OCA_EV_DMCONV,          /* DM_CONVERSION: channel_id, user_id the proposer (0 none), body the name, ids/n_ids who agreed */
    OCA_EV_EMAIL_PREFS,     /* EMAIL_PREFS (REQ-367): email */
    OCA_EV_MAIL_ADDRESS,    /* MAIL_ADDRESS_INFO: channel_id (0 my own), mail_*; body the address, name who may write */
    OCA_EV_RECAP,           /* RECAP (REQ-310): ids/n_ids the channels, recap_time, recap_days, tz_offset_min */
    OCA_EV_WELCOMED,        /* the workspace answered the HELLO: signing in now */
    OCA_EV_DM_EXISTS,       /* ADD_TO_DM refused: those people have channel_id already */
    OCA_EV_CHANNEL_MADE,    /* what came of a channel asked for (CREATE_CHANNEL): body its name, channel_id it, or 0
                             * with err_code why not, 0 the connection lost first */
    OCA_EV_SEND_REFUSED     /* a message refused for good: channel_id and parent_id (its thread, or 0), body the
                             * text as written (heap, to put back in the composer; NULL when unknown),
                             * preview the sentence to show (heap), err_code why */
};

/* A workspace profile field (OCA_EV_PROFILE_FIELDS: `text` the label), or a
 * person's value for one (OCA_EV_PROFILE_INFO: `id` the field, `text` the value). */
typedef struct { uint64_t id; uint8_t kind; uint16_t position;
                 char text[OCW_PROFILE_FIELD_VALUE_MAX + 1];
                 char section[OCW_PROFILE_FIELD_SECTION_MAX + 1]; } oca_ev_pf;   /* section: a field's */

/* What OCA_EV_PDM reports, in its pdm_kind. The DM's id is `channel_id`, the other
 * person `user_id`. */
enum {
    OCA_PDM_EV_INVITED = 1,   /* someone asks for one; accept or decline */
    OCA_PDM_EV_OPENING,       /* this device asked; waiting for the other device */
    OCA_PDM_EV_OPEN,          /* the handshake is done: `pdm_safety` is the safety words */
    OCA_PDM_EV_KEY_CHANGED,   /* done, but the other device's key is not the one remembered;
                                nothing is sent until the person trusts it (OCA_CMD_PDM_TRUST) */
    OCA_PDM_EV_ENDED = 7,     /* ended, `pdm_reason` an OCW_PDM_END_* */
};

typedef struct {
    int      type;
    uint64_t user_id;
    uint64_t channel_id;
    uint64_t author_id;
    uint64_t message_id;
    uint64_t parent_id;    /* THREAD_REPLY: the parent message this replies to */
    uint64_t to_channel;   /* MESSAGE_MOVED: the channel it went to */
    uint64_t remind_at;    /* SAVED_UPDATED, SAVED_MSG: the reminder (REQ-283), 0 for none */
    uint64_t done_at;      /* SAVED_UPDATED, SAVED_MSG, TODO_ITEM: checked off (REQ-231), 0 not */
    uint64_t due_at;       /* TODO_ITEM: its due time, 0 none */
    uint64_t server_time;
    uint8_t  status;       /* PRESENCE: online/away/offline; CHANNEL: joined flag */
    uint8_t  is_public;    /* CHANNEL: 1 public, 0 private/DM */
    oca_storage_view storage;  /* OCA_EV_STORAGE */
    oca_audit_view   audit;    /* OCA_EV_AUDIT */
    oca_srvalert_view *srvalert; /* heap; OCA_EV_SRVALERT */
    oca_usage_view   *usage;     /* heap; OCA_EV_USAGE */
    uint32_t        srvalert_current; /* OCA_EV_SRVALERTS: how many still hold */
    uint8_t  op;           /* REACTION: add/remove */
    uint32_t count;        /* REACTION: running aggregate count for the emoji */
    /* THREAD_META: the thread's last reply time (in server_time) and its most
     * recent distinct repliers, newest first (REQ-060). */
    uint8_t  n_repliers;
    uint64_t repliers[OCW_THREAD_REPLIERS_MAX];
    uint16_t uses, used;   /* INVITE / INVITE_ROW: how many may redeem it (0 = no limit), how many have */
    uint64_t pinned_at;    /* PINNED_MSG: when it was pinned (REQ-230). Its own field
                              because a ms timestamp does not fit in `count`. */
    char    *topic;        /* heap; CHANNEL: the channel topic, NULL = none (REQ-034).
                              Its own field because a topic is up to 250 bytes and
                              every fixed buffer here is smaller. */
    uint64_t muted_until_ms; /* NOTIFY_PREF: when a timed mute ends, 0 for none (REQ-137) */
    uint8_t  also_channel; /* THREAD_REPLY: the reply is in the channel's main
                              scroll too (REQ-062); MESSAGE carries such a reply's
                              thread in `parent_id` */
    uint8_t  participant;  /* THREAD_REPLY: this user is in the thread (REQ-061).
                              Derived server-side (ARCH-104) because the client
                              holds a thread's replies only while it is open. */
    uint8_t  broadcast_stored; /* MESSAGE, RESTORE, THREAD_REPLY: the daemon
                              stored a broadcast mention row for the message, so
                              an @here, @channel or @everyone in it notifies
                              (REQ-221) */
    uint8_t  archived;     /* CHANNEL: the channel is archived (REQ-035) */
    uint8_t  e2e;          /* CHANNEL: an encrypted DM (PRIVATE-DM.md) */
    /* CHANNEL from CHANNEL_LIST (visit_known): when I last opened it, or
     * joined it, and whether I could leave it (not only through a group). */
    uint8_t  visit_known, may_leave;
    uint64_t last_visit;
    uint8_t  ch_call_policy; /* CHANNEL: who may start a call from it (OCW_CALLS_*) */
    uint8_t  ch_hidden_tabs; /* CHANNEL: the tabs hidden in it (OCW_TAB_*) */
    uint8_t  ch_members_known; /* CHANNEL from a CHANNEL_LIST: ch_members is its member count */
    uint32_t ch_members;
    uint8_t  ws_mode;      /* WORKSPACE_INFO: OCW_WS_MODE_* (a public demo, AUTH.md §8.12) */
    uint64_t created_at;   /* CHANNEL (from CHANNEL_INFO): when it was created */
    char    *preview;      /* heap; CHANNEL: newest message text (REQ-050 sidebar) */
    uint64_t preview_author;
    /* CHANNEL: a GROUP DM's participants (REQ-056). Empty for everything else; the
     * single peer of a 1:1 DM stays in `user_id`. */
    uint64_t peers[9];
    uint16_t n_peers;
    uint64_t size;         /* FILE: byte size (REQ-143) */
    uint64_t attach_id;    /* FILE: the attachment's own id; SNIPPET_EDITED: the one replaced */
    uint64_t edited_at;    /* ATTACHMENT, SNIPPET_EDITED: a snippet's last edit, 0 none */
    uint8_t  reclaimed;    /* FILE: bytes reclaimed; the row is a tombstone */
    char     emoji[40];    /* REACTION: the emoji */
    char     author_name[64]; /* MESSAGE: author display name ("" = fall back to id) */
    char     author_icon[64]; /* MESSAGE / THREAD_REPLY / EPHEMERAL: the icon an app posted under, "" none */
    char     via[104];     /* MESSAGE / THREAD_REPLY: the AI client it came through, "" for none */
    char    *body;         /* heap; MESSAGE/ERROR/CHANNEL(name) only, else NULL */
    char     ws_audience[132]; /* WORKSPACE_INFO: the workspace's audience id, "" when not enrolled */
    /* One aggregated thread (REQ-062). `count`/`op` carry the reply and unread
     * counts, `pinned_at` the last reply's time — reusing the generic fields the
     * way every other list event here does. */
    /* FORWARD (REQ-057): the reference the daemon resolved for a forwarded
     * message. `message_id`/`channel_id` above name the forward itself;
     * `author_id` is the SOURCE's author. The excerpt rides `body`, which is
     * already the heap-string field every text-bearing event uses. */
    uint64_t src_channel, src_message;
    uint16_t src_n_attach;
    char     src_attach_name[128];   /* the first file's name; "" = none */
    char     mime[128];    /* FILE: the file's type, whole (an Office type runs past 70 bytes) */
    /* An action (REQ-058, ARCH-115). On ACTION: the record itself. On MESSAGE,
     * EDIT, RESTORE and THREAD_REPLY: the action the daemon paired with the
     * message, set by the net thread before the event is handed over, so the
     * model never holds a live message without it (`action_known` 1). On an
     * excerpt event (CHANNEL, SEARCH, ACTIVITY, THREAD, PINNED, SAVED,
     * FORWARD): 1 in `action` when the excerpt is an action's text. */
    uint8_t  action, action_known;
    uint32_t action_start, action_len;
    char     actor_name[64];
    uint32_t reply_count, unread_count;
    uint8_t  following;
    /* REQ-289: the profile fields carried on a USER entry. `emoji` and
     * `author_name` already exist and carry the custom status's two halves. */
    char     pf_title[64];
    char     pf_tz[48];
    char     pf_full_name[64];
    char     pf_pronouns[32];
    char     pf_voice[32];   /* the voice this person is read aloud in (REQ-292) */
    char     pf_pronunciation[104];   /* how their name is said (REQ-240), at most 100 bytes */
    /* PROFILE_INFO only — a phone number is not on the roster. */
    char     pf_phone[40];
    /* The recurring schedule (REQ-136) and the two alert lists (REQ-135). Inline
     * arrays: both are wire-capped and small, and a fixed array needs no
     * ownership rules — the same reasoning `peers` and `gids` already use. */
    ocw_schedule_day sched_days[OCW_SCHEDULE_DAYS];
    uint8_t  n_sched_days;
    uint8_t  sched_mode;
    int16_t  tz_offset_min;
    uint16_t sched_start_min, sched_end_min;
    char     kw_terms[OCW_MAX_KEYWORDS][OCW_KEYWORD_MAX];
    uint8_t  n_kw_terms;
    uint64_t pri_people[OCW_MAX_PRIORITY];
    uint8_t  n_pri_people;
    /* ATTACHMENT / FILE: a video message's media row (REQ-165); media_kind 0 for
     * an ordinary file. */
    uint8_t  media_kind;
    uint32_t duration_ms;
    uint16_t media_w, media_h;
    uint64_t poster_id;
    uint64_t transcript_id;   /* a video message's transcript upload, or 0 */
    /* XFER / MEDIA_POSTED: which queued transfer (the tag its command carried),
     * and bytes moved of the total. */
    uint64_t xfer_tag, xfer_done, xfer_total;
    uint8_t  xfer_file;   /* XFER: which file of a post is moving, or how many it has once its message is written */
    oca_call_view *call;   /* heap; the CALL_* events */
    oca_call_history_view *call_hist;   /* heap; OCA_EV_CALL_HISTORY */
    oca_call_page_view    *call_page;   /* heap; OCA_EV_CALL_PAGE */
    uint64_t call_id;     /* CALL_LEFT / CALL_REJOINING / CALL_LOST: which call */
    oca_group_view *group; /* heap; OCA_EV_GROUP */
    oca_poll_view *poll;   /* heap; OCA_EV_POLL */
    oca_todo_view *todo;   /* heap; OCA_EV_TODO: one frame's range of a list */
    uint16_t todo_first;
    uint8_t  todo_n;
    uint8_t  poll_option; /* POLL_VOTERS */
    uint64_t groups[OCW_MAX_CHANNEL_GROUPS];   /* CHANNEL_GROUPS */
    uint16_t n_groups;
    uint64_t *ids;        /* heap; CHANNEL_VIA_GROUP */
    size_t    n_ids;
    uint64_t        *starred;   /* heap; FILE_FOLDERS: the files in Starred */
    uint16_t         n_starred;
    oca_file_folder *folders;   /* heap; FILE_FOLDERS */
    uint32_t         fa_members; /* FILE_ACCESS: the members of the conversation a file was posted in */
    ocw_sidebar_suggestions *suggest;   /* heap; SIDEBAR_SUGGESTIONS */
    uint16_t  n_folders;
    uint8_t  user_system; /* USER: the workspace's own sender (OCW_USER_SYSTEM), not a person */
    uint8_t  user_agent;  /* USER: an agent (OCW_USER_AGENT), not a person */
    uint8_t  user_bot;    /* USER: an app's bot (OCW_USER_BOT) */
    uint8_t  msg_kind;    /* MESSAGE: OCW_MSG_KIND_* (a call event, REQ-304) */
    uint8_t *der;         /* heap; CERT_UNTRUSTED: the certificate (DER) */
    size_t    der_len;
    uint32_t req_id;      /* SUMMARY: the request it answers */
    uint64_t summary_id, span_start, span_end;   /* SUMMARY */
    uint8_t  sum_scope;   /* SUMMARY_READY */
    uint64_t made_at;     /* SUMMARY_READY */
    uint8_t  pdm_kind, pdm_reason;   /* PDM */
    char     pdm_safety[72];         /* PDM: OPEN, KEY_CHANGED */
    uint8_t  err_kind;               /* ERROR: OCA_CERR_* */
    uint16_t err_code;               /* ERROR: the daemon's OCW_ERR_* it answers, 0 if none */
    int64_t  rank;                   /* SEARCH_RESULT: the row's relevance (protocol.h, ocw_search) */
    oca_ev_pf *pfs;                   /* heap; PROFILE_FIELDS, and PROFILE_INFO's values */
    struct oca_versions *versions;    /* heap; MESSAGE_VERSIONS (REQ-051) */
    struct oca_reminder *rems;        /* heap; REMINDERS (REQ-283), `n_rems` of them */
    uint16_t  n_rems;
    struct oca_deleted_file *dfiles;  /* heap; DELETED_FILES (REQ-052), `n_dfiles` of them */
    uint16_t  n_dfiles;
    struct oca_linkifier *lks;        /* heap; LINKIFIERS (MARKDOWN.md §4), `n_lks` of them */
    uint16_t  n_lks;
    uint8_t   n_pfs;
    /* USER and PROFILE_INFO: out of office (REQ-122), as stored. */
    uint64_t ooo_start, ooo_end;
    char     ooo_message[OCW_OOO_MESSAGE_MAX + 1];
    /* CHANNEL from CHANNEL_INFO (REQ-036b): the creator, and the managers in
     * `ids`/`n_ids`; `ch_managers_known` says this event carries them, since a
     * CHANNEL_LIST entry does not. */
    uint8_t  ch_managers_known;
    uint64_t ch_creator;
    /* SETTINGS_BEGIN: how many SETTING events follow it, so the model knows
     * when the snapshot is whole. */
    uint16_t n_settings;
    /* BOOKMARKS: the list (heap; the model takes it). */
    oca_bookmark *bms;
    uint16_t      n_bms;
    /* CHANNEL_FEEDS: the list (heap; the model takes it). */
    oca_feed     *feeds;
    uint16_t      n_feeds;
    /* APP_ROW and APP_DELEGATES (heap; the model takes them). */
    oca_app_view          *app;
    oca_app_delegate_view *dels;
    uint16_t               n_dels;
    oca_app_link_view     *links;
    uint16_t               n_links;
    oca_app_grant_view    *grants;
    uint16_t               n_grants;

    /* USER (USER_LIST): their address, and when last seen (0 unless an admin's). */
    char     ul_email[255];
    uint64_t ul_last_seen;

    /* CHANNEL: who may post there (OCW_POST_*). */
    uint8_t  ch_post_policy;

    /* CHANNEL from CHANNEL_LIST: closed by this person (1), open (0), unsaid (2). */
    uint8_t  ch_closed;

    ocw_email_prefs email;   /* EMAIL_PREFS */
    uint8_t  mail_sources, mail_on, mail_policy;
    char    *mail_allow;     /* heap */

    /* RECAP (REQ-310): the minute of the day and the days (bit 0 Sunday). */
    uint16_t recap_time;
    uint8_t  recap_days;

    /* DRAFT: a named draft's id and name (REQ-223); 0 and NULL for the
     * composer's. */
    uint64_t draft_id;
    char    *draft_name;   /* heap */
    oca_app_cmd *app_cmds;  /* APP_COMMANDS (heap) */
    size_t   n_app_cmds;
    char    *blocks;        /* MESSAGE_BLOCKS, EPHEMERAL: Block Kit JSON (heap); APP_VIEW: the view's */
    /* APP_VIEW: `op` OCW_APP_VIEW_*, message_id the view, app_install and
     * app_bot whose (body its name), app_errors the errors' JSON (heap). */
    uint8_t  app_op;
    uint64_t app_install, app_bot;
    char    *app_errors;
} oca_ev;

oca_ev *oca_ev_new(int type);
void   oca_ev_free(oca_ev *e);

/* UI thread -> net thread */
enum {
    OCA_CMD_SEND = 1,       /* send `body` to `channel_id` */
    OCA_CMD_BACKFILL,       /* request history for `channel_id` (from id 0) */
    OCA_CMD_REACT,          /* react to `message_id` in `channel_id`: body=emoji, op */
    OCA_CMD_EDIT,           /* edit `message_id` in `channel_id`: body=new text */
    OCA_CMD_DELETE,         /* delete `message_id` in `channel_id` */
    OCA_CMD_TYPING,         /* signal "I am typing" in `channel_id` */
    OCA_CMD_OPEN_THREAD,    /* request a thread's replies: `message_id` = parent */
    OCA_CMD_REPLY,          /* reply in a thread: `message_id` = parent, body=text */
    OCA_CMD_SEARCH,         /* full-text search: body = query */
    OCA_CMD_CREATE_CHANNEL,  /* create a public channel: body = name */
    /* A search channel (SEARCH-CHANNELS.md): made, body = name, body2 =
     * query, op = OCW_SEARCH_SCOPE_*; its query changed, channel_id, body. */
    OCA_CMD_CREATE_SEARCH_CHANNEL,
    OCA_CMD_SET_SEARCH_QUERY,
    OCA_CMD_JOIN_CHANNEL,    /* join `channel_id` */
    OCA_CMD_LEAVE_CHANNEL,   /* leave `channel_id` */
    OCA_CMD_CHANNEL_VISITED, /* I opened `channel_id` (CHANNEL_VISITED) */
    OCA_CMD_LIST_CHANNELS,   /* refresh the channel list (discover new channels) */
    OCA_CMD_MESSAGE_VERSIONS, /* `channel_id`'s `message_id`: its earlier versions (REQ-051) */
    OCA_CMD_SET_REMINDER,    /* SET_REMINDER: message_id = its id, op, body = text (REQ-283) */
    OCA_CMD_LIST_DELETED_FILES, /* the files I may restore (REQ-052) */
    OCA_CMD_RESTORE_FILE,    /* `message_id` = the attachment to post again */
    OCA_CMD_SET_LINKIFIER,   /* SET_LINKIFIER: message_id its id, op, count the position, body/body2 */
    OCA_CMD_LIST_USERS,      /* request the tenant roster */
    OCA_CMD_SET_PRESENCE,    /* set own presence: op = OCW_PRESENCE_ONLINE / _AWAY */
    OCA_CMD_OPEN_DM,         /* open/get a 1:1 DM with `channel_id` (reused as target user id) */
    OCA_CMD_PIN,            /* pin/unpin `message_id` in `channel_id`: op = add/remove */
    OCA_CMD_LIST_PINS,      /* list `channel_id`'s pinned messages */
    OCA_CMD_UPDATE_CHANNEL, /* set topic / rename / archive / unarchive `channel_id`:
                              op = OCW_CHUP_*, body = the new topic or name (REQ-034/035/036) */
    OCA_CMD_SAVE_ITEM,      /* save/unsave `message_id`: op = add/remove (REQ-231) */
    OCA_CMD_SET_TODO,       /* one of my to-dos: op OCW_TODO_*, message_id its id, body its text, server_time due, remind_at */
    OCA_CMD_SET_COLLAPSED,  /* fold `message_id` away for me (op 1) or open it (op 0) */
    OCA_CMD_FIND_AT_TIME,   /* the message at `server_time` (ms) in `channel_id`, in the thread
                              `message_id` or its main scroll (0) */
    OCA_CMD_MOVE_MESSAGE,   /* move `message_id` to `channel_id`, into thread `parent_id`
                              (0 its top level); op 1 leaves a line where it was (REQ-053) */
    OCA_CMD_LIST_SAVED,     /* my saved items */
    OCA_CMD_LIST_ACTIVITY,  /* what involved me — or what I have not read: op = OCW_ACTF_* (REQ-139) */
    OCA_CMD_HISTORY_AROUND, /* the messages around `message_id` in `channel_id` (REQ-232) */
    OCA_CMD_LIST_MEMBERS,   /* list `channel_id`'s members (REQ-031) */
    OCA_CMD_LIST_FILES,     /* list files in `channel_id` (0 = everywhere I can read) */
    OCA_CMD_LIST_REACTIONS,  /* inspect who reacted to `message_id` in `channel_id` */
    OCA_CMD_SET_NOTIFY_PREF, /* set `channel_id`'s notification level (op = level) */
    OCA_CMD_SET_DND,         /* set the DND window: op = enabled, channel_id = start_min, message_id = end_min */
    OCA_CMD_SET_SNOOZE,      /* pause notifications: message_id = minutes from now, 0 ends it (REQ-278) */
    OCA_CMD_SET_READ_RECEIPTS, /* share my read receipts: message_id = 1, or 0 to stop (REQ-090) */
    OCA_CMD_SET_SCHEDULE,    /* the recurring schedule (REQ-136), carried in cmd->sched */
    OCA_CMD_SET_KEYWORDS,    /* replace my keyword list (REQ-135), carried in cmd->list */
    OCA_CMD_SET_PRIORITY,    /* replace my priority-people list (REQ-135) */
    OCA_CMD_SET_USER_MUTE,   /* mute or unmute one person, for me (mute_user_id, op) */
    OCA_CMD_SET_SEARCH_EXCLUDE, /* leave channel_id out of my search (op 1) or put it back */
    OCA_CMD_SET_BLOCK,       /* block or unblock one person (block_user_id, op) */
    OCA_CMD_SET_DM_PRIVACY,  /* who may start a new DM with me (op) */
    OCA_CMD_LIST_BLOCKS,     /* owner/admin: every block in the workspace */
    OCA_CMD_LIST_THREADS,    /* threads I am in (REQ-062): op = filter */
    OCA_CMD_THREAD_FOLLOW,   /* follow/unfollow: channel_id + message_id = root, op = on */
    OCA_CMD_CHANNEL_THREAD_FOLLOW,   /* every thread in channel_id: op = on (REQ-282) */
    OCA_CMD_MARK_THREAD_READ,/* its replies are read: message_id = root, server_time = up to */
    OCA_CMD_LIST_NOTIFY_PREFS, /* request all notification settings (DND + per-channel) */
    OCA_CMD_SET_SETTING,     /* upsert a synced client setting: body=key, body2=value (empty value deletes) */
    OCA_CMD_LIST_SETTINGS,   /* request the synced client-settings bucket */
    /* Drafts (REQ-223, ARCH-101). SET carries channel_id + message_id as the
     * THREAD ROOT (0 = the channel itself) + body; an empty body deletes, which
     * is the same command rather than a second one. */
    OCA_CMD_SET_DRAFT,
    OCA_CMD_LIST_DRAFTS,
    /* Scheduled messages (REQ-224). SCHEDULE: channel_id + message_id as the
     * thread root + server_time as the send time + body. CANCEL/UPDATE use
     * message_id as the scheduled row's id. */
    OCA_CMD_SCHEDULE,
    OCA_CMD_LIST_SCHEDULED,
    OCA_CMD_CANCEL_SCHEDULED,
    OCA_CMD_UPDATE_SCHEDULED,
    OCA_CMD_SET_DISPLAY_NAME, /* change your own display name: body=name */
    OCA_CMD_SET_EMAIL,        /* a local account's own address: body=address ("" clears) */
    OCA_CMD_MARK_READ,       /* CLIENT_ACK: read `channel_id` up to `message_id` (drives seen-by) */
    OCA_CMD_MARK_ALL_READ,   /* MARK_ALL_READ: every membership, in one frame; no fields */
    OCA_CMD_GET_CHANNEL_DESCRIPTION, /* ask for `channel_id`'s description (REQ-034) */
    OCA_CMD_GET_CHANNEL_INFO,        /* ask for `channel_id`'s CHANNEL_INFO: creator and managers */
    OCA_CMD_STORAGE_STATUS,  /* ask for the storage usage report (owner/admin) */
    OCA_CMD_USAGE,           /* ask for the usage figures over `usage_days` days (owner/admin) */
    OCA_CMD_SRVALERTS_LIST,  /* ask for the daemon's critical failures (owner/admin) */
    OCA_CMD_RESTORE,         /* take a delete back: channel_id, message_id (REQ-052) */
    OCA_CMD_SRVALERT_ACK,    /* acknowledge one: message_id = its id, 0 = every one */
    OCA_CMD_AUDIT_QUERY,     /* page the audit log (owner/admin): message_id = before_ms */
    OCA_CMD_SET_ROLE,        /* set a user's tenant role: channel_id = user_id, op = role */
    OCA_CMD_INVITE_USER,     /* invite: op = role, body = the address it is bound to (NULL = a token) */
    OCA_CMD_REMOVE_USER,     /* remove/disable a user: channel_id = user_id */
    OCA_CMD_DEACTIVATE_SELF, /* deactivate my own account (REQ-033) */
    OCA_CMD_RESET_CREDENTIAL,/* a reset link for a local account: channel_id = user_id, op = clear its step */
    OCA_CMD_ENABLE_USER,     /* bring a removed member back: channel_id = user_id */
    OCA_CMD_SET_VOICE,       /* my read-aloud voice, every other field kept: body = voice id */
    OCA_CMD_CREATE_WEBHOOK,  /* mint an incoming webhook for `channel_id`: body = label */
    OCA_CMD_LIST_WEBHOOKS,   /* list `channel_id`'s webhooks */
    OCA_CMD_DELETE_WEBHOOK,  /* delete a webhook: message_id = webhook_id */
    /* / message_id carries the invite or webhook id; `flag` the
     * desired disabled state for SET_WEBHOOK_STATE. */
    OCA_CMD_LIST_INVITES,
    OCA_CMD_REVOKE_INVITE,
    OCA_CMD_SET_WEBHOOK_STATE,
    OCA_CMD_ROTATE_WEBHOOK,
    /* / channel_id + op (muted), and channel_id + message_id. */
    OCA_CMD_SET_MUTE,
    OCA_CMD_SET_READ_CURSOR,
    /* / body=emoji, body2=text, server_time=expiry / body=title,
     * body2=timezone. */
    OCA_CMD_SET_STATUS,
    OCA_CMD_SET_PROFILE,
    OCA_CMD_GET_PROFILE,          /* a member's whole profile: channel_id = user_id, 0 for mine */
    OCA_CMD_LIST_FILE_CHANNELS,   /* */
    OCA_CMD_LIST_SESSIONS,        /* REQ-182 */
    OCA_CMD_REVOKE_SESSION,       /* sign one of your sessions out: message_id = its id */
    OCA_CMD_SET_NOTIFY_DEFAULT,   /* REQ-134: op = level */
    OCA_CMD_SET_AVATAR,           /* message_id = attachment id, 0 clears */
    OCA_CMD_SET_FILE_FOLDER,      /* REQ-143: folder_op on folder_id, name in body, folder_position */
    OCA_CMD_FILE_FOLDER_ITEM,     /* REQ-143: folder_op, folder_id, the file in message_id */
    OCA_CMD_SIDEBAR_SUGGESTIONS,  /* what sections my sidebar could have */
    OCA_CMD_FILE_ACCESS,          /* REQ-143: who can see the file in message_id */
    OCA_CMD_OPEN_GROUP_DM,        /* REQ-056: gids[0..n_gids) */
    OCA_CMD_ADD_TO_DM,            /* REQ-056: gids[0..n_gids) into channel_id, op the history they see */
    OCA_CMD_ADD_EMOJI,            /* REQ-072: body = name, message_id = attachment */
    OCA_CMD_DELETE_EMOJI,         /* REQ-072: body = name */
    OCA_CMD_RENAME_EMOJI,         /* REQ-072: body = name, body2 = the new name */
    OCA_CMD_LIST_EMOJI,
    OCA_CMD_UPLOAD,          /* upload+post a file to `channel_id`: body = local path */
    OCA_CMD_DOWNLOAD,        /* download an attachment: message_id = attachment_id, body = dest path */
    OCA_CMD_LOGOUT,          /* revoke this session (op = scope) and close the connection */
    OCA_CMD_CHANNEL_INVITE,  /* add a user to a channel: channel_id + message_id = user id */
    OCA_CMD_CHANNEL_KICK,    /* remove a user from a channel: same fields */
    OCA_CMD_FETCH,           /* download an attachment INTO MEMORY: message_id = attachment_id */
    OCA_CMD_HISTORY,         /* page backwards: channel_id, message_id = before-id (0 = newest) */
    /* Post a video message (REQ-162): channel_id, message_id = thread root (0 = the
     * channel), body = caption, body2 = the file name without extension, blob = the
     * MP4, blob2 = the poster JPEG, media_*.
     * Uploads both, sends ATTACH_MEDIA_SET, then SEND or SEND_REPLY. */
    OCA_CMD_POST_VIDEO,
    /* Post a snippet (REQ-226): blob = its text (owned), body2 = title, body3 =
     * language, channel_id, message_id = a thread root or 0. Uploaded as
     * text/plain, marked OCW_MEDIA_SNIPPET, then posted, as a video message. */
    OCA_CMD_POST_SNIPPET,
    OCA_CMD_POST_AUDIO_CLIP,   /* an audio clip (REQ-273): blob the MP4, duration_ms, body the caption */
    /* Post files as ONE message (REQ-140): paths = the local files (or, with
     * mem, the names of in-memory items), body = the
     * text (may be empty), message_id = a thread root or 0. Uploads each in
     * turn, then one SEND or SEND_REPLY carrying the text and every file. */
    OCA_CMD_POST_FILES,
    OCA_CMD_CANCEL_TRANSFER, /* xfer_tag: drop it from the queue, or abort it if running */
    /* Fetch one message's speech (ARCH-111): message_id. Queued with the other
     * transfers, so it never overlaps a download. */
    OCA_CMD_LISTEN_FETCH,
    /* Hear a voice say the audition sentence (REQ-292): body = voice id. */
    OCA_CMD_VOICE_PREVIEW,
    /* One segment of speech (ARCH-112): xfer_tag = segment id, op = mode,
     * channel_id and message_id (the thread root) = the target, blob = the
     * 16 kHz mono PCM as little-endian 16-bit samples. Sent at once, beside and
     * never behind the transfer queue. */
    OCA_CMD_STT_SEGMENT,
    /* Calls (REQ-150, REQ-301-305, CALLS.md §1), all on `call_id` but START.
     * START begins a call with subject `body`, asking `uids`, from the
     * conversation `channel_id` (0 for none); JOIN joins one; INVITE asks
     * `uids`; LEAVE, DECLINE and END (the starter's) carry nothing else; SHARE
     * starts (op 1) or stops (op 0) sharing a screen (REQ-161); CAMERA turns
     * the camera on (op 1) or off (op 0), and VIDEO_SUB says whose cameras to
     * receive -- every one (op 1), or uids[0..n_uids) (REQ-160); SUBJECT
     * renames the call to `body`; RECORD starts (op 1) or stops (op 0)
     * recording it (CALLS.md §8). HISTORY asks for a page of this user's calls
     * started before `start_ms` (0 the newest); DETAIL for call_id's page, its
     * transcript from line `req_id`; DELETE (an admin's) deletes its
     * transcript (op OCW_CALL_DEL_TRANSCRIPT) or its recording `message_id`
     * (op OCW_CALL_DEL_RECORDING). JOIN to DELETE are one range. */
    OCA_CMD_CALL_JOIN,
    OCA_CMD_CALL_INVITE,
    OCA_CMD_CALL_LEAVE,
    OCA_CMD_CALL_DECLINE,
    OCA_CMD_CALL_END,
    OCA_CMD_CALL_SHARE,
    OCA_CMD_CALL_CAMERA,
    OCA_CMD_CALL_VIDEO_SUB,
    OCA_CMD_CALL_SHARE_WATCH,   /* call_id; uids[0] the share to show, 0 the newest (REQ-161) */
    OCA_CMD_CALL_START,
    OCA_CMD_CALL_SUBJECT,
    OCA_CMD_CALL_RECORD,
    OCA_CMD_CALL_TRANSCRIBE,  /* call_id, op OCW_TRANSCRIBE_* (REQ-306) */
    OCA_CMD_CALL_HISTORY,
    OCA_CMD_CALL_DETAIL,
    OCA_CMD_CALL_DELETE,
    /* User groups (REQ-307-309). CREATE/UPDATE: body = handle, body2 = name,
     * body3 = description, message_id = the group (UPDATE); DELETE: message_id;
     * ADD/REMOVE_MEMBERS: message_id + uids; CHANNEL_ADD/REMOVE_GROUP:
     * channel_id + message_id = the group. */
    OCA_CMD_LIST_GROUPS,
    OCA_CMD_CREATE_GROUP,
    OCA_CMD_UPDATE_GROUP,
    OCA_CMD_DELETE_GROUP,
    OCA_CMD_GROUP_ADD_MEMBERS,
    OCA_CMD_GROUP_REMOVE_MEMBERS,
    OCA_CMD_CHANNEL_ADD_GROUP,
    OCA_CMD_CHANNEL_REMOVE_GROUP,
    OCA_CMD_SUMMARIZE,      /* summarize `channel_id` over `scope` (REQ-310), as `req_id` */
    OCA_CMD_SUMMARY_DETACH, /* stop watching request `req_id`: be told when it is made */
    OCA_CMD_SUMMARY_CANCEL, /* cancel request `req_id` */
    OCA_CMD_SUMMARY_OPEN,   /* open notice `message_id`, answered as SUMMARY to `req_id` */
    OCA_CMD_SUMMARY_DISMISS, /* notice `message_id` seen, unopened */
    /* Polls (REQ-225). POST_POLL: body = the question, message_id the thread
     * parent (0 = the channel), poll_* the rest. VOTE: poll_picks, none to
     * withdraw. LIST_POLL_VOTERS: who picked what on `message_id`. */
    OCA_CMD_POST_POLL,
    OCA_CMD_VOTE,
    /* To-do lists, each about `message_id` in `channel_id`: a task added
     * (body = name, body2 = description), marked (uses = the task, op = done),
     * or the list renamed (body = the title). */
    OCA_CMD_TODO_ADD, OCA_CMD_TODO_MARK, OCA_CMD_TODO_RENAME,
    OCA_CMD_LIST_POLL_VOTERS,
    OCA_CMD_EDIT_POLL,      /* the author's poll `message_id`: poll_opts/poll_flags/poll_close_at_ms, all of it */
    /* Encrypted DMs (libs/ocapp/src/oca/pdm.h), a range of their own; what is said in
     * one goes as in any DM (OCA_CMD_SEND and the rest). */
    OCA_CMD_PDM_OPEN,       /* to the person `channel_id` */
    OCA_CMD_PDM_ACCEPT,     /* the invitation `channel_id`, on this device */
    OCA_CMD_PDM_DECLINE,
    OCA_CMD_PDM_CLOSE,
    OCA_CMD_PDM_TRUST,      /* go on with the other device's changed key */
    /* The workspace's own profile fields. SET_PROFILE_FIELD: message_id = the
     * field (0 adds), op = OCW_PROFILE_FIELD_SET/DELETE, scope = kind, uses =
     * position, body = label. SET_PROFILE_FIELD_VALUE: message_id = the
     * field, body = my value ("" clears it). */
    OCA_CMD_SET_PROFILE_FIELD,
    OCA_CMD_SET_PROFILE_FIELD_VALUE,
    /* Out of office (REQ-122): start_ms/end_ms, body = the message; an end of
     * 0 clears it. */
    OCA_CMD_SET_OUT_OF_OFFICE,
    /* The playable copy of a video message (ARCH-135), saved to a file the
     * person chose: message_id = the video's attachment id, body = dest path.
     * A queued transfer, as OCA_CMD_DOWNLOAD is. */
    OCA_CMD_EXPORT,
    /* An image attachment's preview INTO MEMORY (ARCH-137): message_id = the
     * attachment, op = the rung (OCW_PREVIEW_RUNG_INLINE_WIRE or _EXPANDED_WIRE).
     * Its bytes arrive as OCA_EV_ATTACHMENT_DATA with op = that rung; where the
     * daemon has no preview, the original's bytes do, with the same op. Queued
     * as OCA_CMD_FETCH is. */
    OCA_CMD_FETCH_PREVIEW,
    /* One page of a PDF into memory (REQ-416): message_id = the attachment, page = which,
     * 0 the first. Answered by OCA_EV_ATTACHMENT_DATA at op OCW_PREVIEW_RUNG_PAGE_WIRE,
     * parent_id the page and size how many there are; with no body when it cannot be shown. */
    OCA_CMD_FETCH_PAGE,
    OCA_CMD_DROP_PAGES,         /* message_id: the PDF whose pages are no longer wanted */
    /* Agents and their tokens: CREATE_AGENT body = the name, body2 = its first
     * token's name, body3 = the scopes; MINT_AGENT_TOKEN message_id = the
     * agent, body = the token's name, body3 = the scopes; REMOVE_AGENT and
     * LIST_AGENT_TOKENS message_id = the agent; REVOKE_AGENT_TOKEN message_id =
     * the agent, channel_id = the token's id. */
    OCA_CMD_CREATE_AGENT,
    OCA_CMD_MINT_AGENT_TOKEN,
    OCA_CMD_REMOVE_AGENT,
    OCA_CMD_LIST_AGENT_TOKENS,
    OCA_CMD_REVOKE_AGENT_TOKEN,
    /* RELEASE_NOTES: body = the build id (PROTOCOL.md §5.16r). */
    OCA_CMD_RELEASE_NOTES,
    /* SYNC, a test harness's barrier: message_id = the token. */
    OCA_CMD_SYNC,
    /* A person's AI clients: CONNECTION_CODE body = the code; CONNECTION_DECIDE
     * body = the code, op = approve, message_id = the lifetime in days;
     * LIST_CONNECTIONS op = everyone's; REVOKE_CONNECTION message_id = the
     * connection, op = from everyone's. */
    OCA_CMD_CONNECTION_CODE,
    OCA_CMD_CONNECTION_DECIDE,
    OCA_CMD_LIST_CONNECTIONS,
    OCA_CMD_REVOKE_CONNECTION,
    /* Outgoing webhooks: CREATE_OUTWH body = the address, body2 = the events,
     * body3 = the channels' ids, in decimal, separated by spaces; LIST_OUTWH;
     * SET_OUTWH message_id = the webhook, channel_id = 1 on, 0 off;
     * DELETE_OUTWH message_id = the webhook. */
    OCA_CMD_CREATE_OUTWH,
    OCA_CMD_LIST_OUTWH,
    OCA_CMD_SET_OUTWH,
    OCA_CMD_DELETE_OUTWH,
    /* Apps: LIST_APPS; UPLOAD_APP `blob` the package; DECIDE_APP `message_id`
     * the upload, `channel_id` 1 to approve; UNINSTALL_APP and APP_RUNTIME
     * `message_id` the install, `channel_id` 1 on; APP_DELEGATE `channel_id`
     * the op (OCW_APP_DELEGATE_*), `body` the key or fingerprint. */
    OCA_CMD_LIST_APPS,
    OCA_CMD_UPLOAD_APP,
    OCA_CMD_DECIDE_APP,
    OCA_CMD_UNINSTALL_APP,
    OCA_CMD_APP_RUNTIME,
    OCA_CMD_APP_DELEGATE,
    OCA_CMD_APP_CODE,       /* channel_id the op (OCW_APP_CODE_*), body the code */
    OCA_CMD_APP_COMMANDS,
    OCA_CMD_APP_RUN,
    OCA_CMD_APP_ACTION,     /* app_kind the surface, channel_id, message_id, app_install the view, app_block, app_el, body the value */
    OCA_CMD_APP_VIEW_SUBMIT, /* app_install the view, app_kind 1 closed, body the values */
    OCA_CMD_APP_HOME,       /* app_install the bot */
    OCA_CMD_SET_APP_SECRET, /* message_id the install, body the name, body2 the value ("" removes it) */
    OCA_CMD_ROTATE_APP_HOOK, /* message_id the install */
    OCA_CMD_ROTATE_APP_CLIENT_SECRET, /* message_id the install */
    OCA_CMD_APP_OPTIONS,    /* as APP_ACTION, body what was typed, req_id the request */
    OCA_CMD_APP_LINKS,      /* channel_id 1: everyone's */
    OCA_CMD_APP_LINK_REVOKE, /* message_id the install, channel_id the person, body the provider */
    OCA_CMD_APP_GRANTS,     /* the apps acting as me */
    OCA_CMD_APP_GRANT_REVOKE, /* message_id the install: its user token ended */
    OCA_CMD_SET_ALT_TEXT,   /* an image's description: `message_id` the attachment, `body` it */
    OCA_CMD_BOOKMARK,       /* a channel's bookmarks: `op` 0 list, 1 set, 2 remove, 3 move; message_id the bookmark */
    OCA_CMD_CHANNEL_FEED,   /* a channel's feeds: `op` 0 list, 1 add (body the address), 2 remove (message_id the feed) */
    OCA_CMD_SET_CLOSED,     /* a DM out of my sidebar (op 1) or back (0) */
    OCA_CMD_DMCONV,         /* a DM's conversion: op 0 propose (body the name), 1 agree, 2 decline, 3 withdraw */
    OCA_CMD_SET_EMAIL_PREFS, /* my email settings, whole: email */
    OCA_CMD_MAIL_ADDRESS,   /* op, channel_id (0 my own), mail_policy, body who may write */
    OCA_CMD_OPEN_EMAIL,     /* write to an address outside: body */
    OCA_CMD_RECAP_SET,      /* the daily recap, whole: recap_ch/recap_n, recap_time, recap_days, tz_offset_min */
    OCA_CMD_QUIT
};

typedef struct {
    int      type;
    uint64_t channel_id;
    uint64_t message_id;   /* REACT */
    uint8_t  op;           /* REACT: add/remove */
    uint16_t uses;         /* INVITE_USER: how many may redeem it; 0 = no limit */
    uint64_t server_time;  /* SCHEDULE: when to send (ms) */
    char    *body;         /* heap; SEND body / REACT emoji / SET_SETTING key */
    char    *body2;        /* heap; SET_SETTING value, else NULL */
    char    *body3;        /* heap; CREATE/UPDATE_GROUP description, else NULL */
    /* SEND: what this message forwards (REQ-057), 0/0 when it forwards nothing. */
    uint64_t src_channel, src_message;
    /* OPEN_GROUP_DM (REQ-056): the other participants. Inline, because the wire
     * caps the count and a fixed array needs no ownership rules. */
    uint64_t gids[8];
    int      n_gids;
    /* SET_SCHEDULE / SET_KEYWORDS / SET_PRIORITY (REQ-135/136), all inline and
     * all wholesale — each command carries the whole setting, because that is
     * what the ops are. */
    ocw_schedule_day sched_days[OCW_SCHEDULE_DAYS];
    uint8_t  n_sched_days;
    uint8_t  sched_mode;
    int16_t  tz_offset_min;
    uint16_t sched_start_min, sched_end_min;
    char     kw_terms[OCW_MAX_KEYWORDS][OCW_KEYWORD_MAX];
    uint8_t  n_kw_terms;
    uint64_t pri_people[OCW_MAX_PRIORITY];
    uint8_t  n_pri_people;
    /* UPLOAD / DOWNLOAD / FETCH / POST_VIDEO: the tag progress and completion
     * events carry, so a frontend can tell its transfers apart. */
    uint64_t xfer_tag;
    /* POST_VIDEO: owned buffers, and the facts ATTACH_MEDIA_SET reports. */
    uint8_t *blob, *blob2;
    size_t   blob_len, blob2_len;
    uint32_t duration_ms;
    uint16_t media_w, media_h;
    /* POST_FILES: one entry per file, capped by the wire's attachment list. An
     * entry is a local file's heap path, or -- where mem[i] is set -- the name an
     * in-memory item uploads under, with mem[i]/mem_len[i] its owned bytes (a
     * pasted image: nothing written to disk, ARCH-88). */
    char    *paths[OCW_MAX_ATTACH];
    uint8_t *mem[OCW_MAX_ATTACH];
    size_t   mem_len[OCW_MAX_ATTACH];
    uint8_t  n_paths;
    /* CALL_START / CALL_INVITE: the people asked. Inline, capped by the wire. */
    uint64_t call_id;     /* the CALL_* commands but START */
    uint64_t uids[OCW_MAX_CALL_INVITES];
    uint16_t n_uids;
    /* SUMMARIZE: the request's id, and its span (OCW_SUM_UNREAD...; start and
     * end only for a range). */
    uint32_t req_id;
    uint8_t  scope;
    uint64_t start_ms, end_ms;
    /* POST_POLL / VOTE (REQ-225), inline like the alert lists. */
    char     poll_opts[OCW_POLL_MAX_OPTIONS][OCW_POLL_OPTION_MAX + 1];
    uint8_t  n_poll_opts, poll_flags;
    uint64_t poll_close_at_ms;
    uint8_t  poll_picks[OCW_POLL_MAX_OPTIONS];
    uint8_t  n_poll_picks;
    /* SEARCH: the order is `op` (OCW_SEARCH_*), the cursor `message_id` and, by
     * relevance, this rank beside it. */
    int64_t  rank;
    uint64_t parent_id;    /* MOVE_MESSAGE: the destination thread, 0 its top level */
    /* REPLY, and POST_FILES / POST_VIDEO into a thread: the reply is posted to
     * the channel's main scroll too (SEND_REPLY's `also_channel`, REQ-062). */
    uint8_t  also_channel;
    /* USAGE: over how many UTC days (1..OCW_USAGE_MAX_DAYS). */
    uint16_t usage_days;
    /* SET_USER_MUTE: the person; `op` 1 mutes, 0 unmutes. */
    uint64_t mute_user_id;
    /* SET_BLOCK: the person, `op` 1 blocks and 0 unblocks; SET_DM_PRIVACY: `op`
     * is the value (OCW_DM_PRIVACY_*). */
    uint64_t block_user_id;
    /* POST_FILES: each file's description (heap), NULL for none. */
    char    *alts[OCW_MAX_ATTACH];

    /* BOOKMARK (move): where to. */
    uint16_t bm_position;
    uint8_t  bm_as_tab;
    uint64_t remind_at;            /* SET_TODO: the reminder, 0 none */

    ocw_email_prefs email;   /* SET_EMAIL_PREFS */
    uint8_t  mail_policy;    /* MAIL_ADDRESS */

    /* RECAP_SET (REQ-310): the channels, the minute, the days. */
    uint64_t recap_ch[OCW_RECAP_MAX];
    uint8_t  recap_n, recap_days;
    uint16_t recap_time;

    /* LIST_FILES: a folder of mine in place of the channel (REQ-143). SET_FILE_FOLDER,
     * FILE_FOLDER_ITEM: the op, the folder, the place; the name in `body`, the
     * file in `message_id`. */
    uint64_t folder_id;
    uint8_t  folder_op;
    uint16_t folder_position;
    uint64_t files_uploader;    /* LIST_FILES: one person's files only, 0 anyone's */

    /* SET_DRAFT: a named draft's id, 0 a new one; its name rides in body3
     * (REQ-223). */
    uint64_t draft_id;
    /* POST_SNIPPET as an edit (REQ-226): the message and the snippet it replaces. */
    uint64_t edit_message_id, edit_attachment_id;
    uint32_t page;          /* FETCH_PAGE: which, 0 the first */
    uint8_t  pin;           /* SEND: pinned once the daemon has it */
    uint8_t  pdf;           /* FETCH_PREVIEW: a PDF's, whose original is never fetched in its place */
    uint8_t  sealed;         /* SEND, REPLY: `body` is an encrypted DM's, sealed */
    /* A message or a queued post (REQ-093): its token, the same each time it goes; and, once that is
     * written and not answered, what the answer is told with: the last file's index, size and id. */
    uint8_t  idem[OCW_IDEM_SIZE];
    uint8_t  sent_file;
    uint64_t sent_size, sent_attach;
    /* APP_COMMANDS: channel_id. APP_RUN: channel_id, app_thread, message_id
     * a message shortcut's message, app_install a shortcut's app, app_kind
     * OCW_APP_RUN_*, body the command line or the shortcut's callback_id. */
    uint64_t app_thread, app_install;
    uint8_t  app_kind;
    uint16_t app_block;
    int16_t  app_el;
} oca_cmd;

oca_cmd *oca_cmd_new(int type);
void    oca_cmd_free(oca_cmd *c);

#endif /* OCA_EVENT_H */
