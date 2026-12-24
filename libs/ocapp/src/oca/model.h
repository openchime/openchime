/*
 * OpenChime client — the view-model + reducers (ARCH-74). Frontend-agnostic C:
 * a frontend owns an oca_model, folds net→UI events into it each tick with
 * oca_model_apply, and renders it. All logic/state lives here so a frontend is
 * pure view + input. Single-threaded on the frontend, so no locking.
 */

#ifndef OCA_MODEL_H
#define OCA_MODEL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "oca/event.h"
#include "ocw/manifest.h"
#include "oct/richtext.h"
#include "oca/summary.h"

/* One emoji's aggregate on a message: the running count and whether we reacted. */
/* One of the daemon's voices (ARCH-111): the id a profile stores, and the name a
 * person picks from. */
#define OCA_VOICE_MAX 16
typedef struct { char id[32]; char label[32]; char lang[16]; } oca_voice;

/* How many messages may wait to be spoken before the oldest is dropped. A
 * listener who has fallen this far behind a busy channel is not going to catch
 * up by hearing every one. */
#define OCA_STT_WORDS_MAX 16
#define OCA_VM_SEGMENTS_MAX 128
#define OCA_LISTEN_QUEUE_MAX 64

typedef struct { char emoji[40]; uint32_t count; uint8_t mine; } oca_reaction;

/* One synced client setting (the daemon-side config bucket). key/value sizes
 * mirror OCW_SETTING_KEY_MAX / OCW_SETTING_VALUE_MAX (+1 for NUL). */
typedef struct { char key[65]; char value[513]; uint32_t gen; } oca_setting;
/* Custom emoji (REQ-072): the workspace catalogue, replaced wholesale by each
 * EMOJI_LIST — a partial catalogue means a shortcode that renders on one client and
 * not another. The image is an attachment id, which is what a frontend fetches. */
typedef struct { char name[OCW_EMOJI_NAME_MAX + 1]; uint64_t attachment_id; uint64_t created_by;
                 /* When it was added, and the old names a rename kept: each
                  * still shows this image (REQ-072). */
                 uint64_t created_at;
                 char aliases[OCW_MAX_EMOJI_ALIASES][OCW_EMOJI_NAME_MAX + 1]; uint8_t n_aliases; } oca_custom_emoji;

/* One member's read cursor in a channel (REQ-090 seen-by). */
typedef struct { uint64_t user_id; uint64_t message_id; } oca_read_cursor_view;

/* One attachment hanging off a message (REQ-140): the server id (used to
 * download it), its filename + mime, and the byte size. */
/* `reclaimed` means the server removed the bytes by age or storage pressure
 * (REQ-215/217) while keeping the row, so the message still reads sensibly. A
 * frontend should show it as unavailable rather than offer a download. */
typedef struct {
    uint64_t id;
    char     filename[128];
    char     mime[64];
    uint64_t size;
    uint8_t  reclaimed;
    /* A video message (REQ-165): media_kind OCW_MEDIA_VIDEO_MESSAGE with its
     * length, size and poster attachment; 0 for an ordinary file. */
    uint8_t  media_kind;
    uint32_t duration_ms;
    uint16_t width, height;
    uint64_t poster_id;
    uint64_t transcript_id;   /* its transcript, a text upload (VIDEO-MESSAGES.md §10b), or 0 */
    /* A snippet (REQ-226): media_kind OCW_MEDIA_SNIPPET, its title and its
     * language (lexer.h's name, "" for plain); its text is the download. */
    char     title[OCW_SNIPPET_TITLE_MAX + 1];
    char     language[OCW_SNIPPET_LANG_MAX + 1];
    /* An image's description, for a reader who cannot see it; "" for none. */
    char     alt[OCW_ALT_TEXT_MAX + 1];
    uint64_t edited_at;            /* a snippet edited by its uploader: when; 0 never */

    /* An audio clip (REQ-273): media_kind OCW_MEDIA_AUDIO_CLIP with its length
     * alone; its bytes are an audio-only MP4. */
} oca_attachment;

/* One link preview under a message (REQ-222, ARCH-105): the daemon's fetched
 * title + description for a URL the body carries. All heap. */
typedef struct { char *url, *title, *descr; } oca_msg_unfurl;

/* What a forwarded message points at (REQ-057). Resolved by the daemon and
 * carried on its own frame, so it survives a reload the way a reaction does.
 * The files stay on the source message, so `n_attach` counts them and
 * `attach_name` is the first one's name: the card NAMES them and the permalink
 * reaches them, rather than offering a download the recipient may not be
 * allowed to make. */
typedef struct {
    uint64_t src_channel, src_message, src_author;
    char    *excerpt;      /* heap; a snapshot taken when the forward was sent */
    char    *attach_name;  /* heap; the first file's name, "" = none */
    uint16_t n_attach;
    uint8_t  src_action;   /* the source was an action: excerpt is its text (REQ-058) */
} oca_msg_forward;

/* A message's action (REQ-058, ARCH-115), as the daemon recorded it: the body
 * stays what was typed, and `start`/`len` are the BYTES of it that are the
 * action text. `actor_name` is a webhook's label, "" for the author's own name.
 * A client never decides this for itself; it is set and cleared only by what
 * the daemon sends. */
typedef struct {
    uint8_t  present;
    uint32_t start, len;
    char     actor_name[64];
} oca_msg_action;

typedef struct {
    char    *body;         /* heap */
    char     author_name[64]; /* author display name ("" = fall back to id) */
    /* The icon an app posted it under (docs/details/APPS.md §7.3): an emoji's
     * `:name:` or an address, cut to fit; "" for its own. oca_msg_face says
     * what it stands for. */
    char     author_icon[64];
    char     via[104];        /* the AI client it was posted through, "" for none (AUTH.md §8.13) */
    uint64_t author_id;
    uint64_t message_id;
    uint64_t server_time;
    oca_reaction *reactions;   /* heap, NULL until the message gets a reaction */
    uint8_t      n_reactions, cap_reactions;
    oca_attachment *attach;    /* heap, NULL until the message carries an attachment */
    uint8_t      n_attach, cap_attach;
    uint8_t      edited;      /* body was edited (REQ-051) */
    uint8_t      deleted;     /* tombstoned (REQ-052) */
    uint32_t     reply_count; /* thread replies to this message (REQ-060) */
    /* Its thread's last reply and most recent distinct repliers, newest first,
     * from THREAD_META (REQ-060). */
    uint64_t     last_reply_at;
    uint8_t      n_repliers;
    uint64_t     repliers[OCW_THREAD_REPLIERS_MAX];
    uint8_t      pinned;      /* pinned to its channel (REQ-230) */
    uint64_t     pinned_by;   /* who pinned it (0 = unknown) */
    uint64_t     pinned_at;
    /* Saved for later by THIS user (REQ-231). Private, unlike a pin: it arrives
     * only on this connection, from SAVED_UPDATED — live when you save, and
     * replayed after a reconnect so a bookmark survives a reload. */
    uint8_t      saved;
    uint64_t     saved_at;
    uint64_t     remind_at;   /* its reminder (REQ-283), 0 for none; with saved */
    /* Folded away by THIS user (SET_COLLAPSED): theirs on every device, from
     * COLLAPSED_UPDATED, live and replayed. Shows its author, time and first
     * line until it is opened again. */
    uint8_t      collapsed;
    /* OCW_MSG_KIND_*: a call event (a missed call, REQ-304) is drawn as a line of
     * history rather than as something its author said. */
    uint8_t      kind;
    /* Its send stored a broadcast mention row (REQ-221): the daemon's answer,
     * carried on BROADCAST and THREAD_REPLY, which oca_model_mentions_me_in
     * takes instead of judging the channel's size. Fixed at send: an edit
     * changes the body and leaves this as it was. */
    uint8_t      broadcast_stored;
    /* Link previews (REQ-222): fanned after the BROADCAST, replayed on
     * backfill, cleared on edit (the daemon drops and re-fetches). */
    oca_msg_unfurl *unfurls;   /* heap, NULL until one arrives */
    uint8_t        n_unfurls, cap_unfurls;
    /* The forward reference (REQ-057), NULL unless this message is a forward. */
    oca_msg_forward *forward;
    oca_msg_action   action;   /* REQ-058 */
    /* The poll (REQ-225), NULL unless this message is one: its body is the
     * question. Set and updated only by what the daemon sends. */
    oca_poll_view   *poll;
    /* The to-do list, NULL unless this message is one: its title, tasks and
     * who marked each done, as the daemon last said. A frontend shows it in
     * place of the "/todo" body. */
    oca_todo_view   *todo;
    /* A call's message in the conversation it was started from (CALLS.md §1):
     * the call. 0 for any other, and for a missed call stored before. */
    uint64_t        call_id;
    /* A thread reply also posted to the main scroll (REQ-062): its thread's
     * parent. 0 for a top-level message. */
    uint64_t        parent_id;
    /* Such a reply already queued as a thread notice (notice_push): the
     * channel's notification scan leaves it alone, so it notifies once. */
    uint8_t         thread_noticed;
    /* An app's Block Kit (MESSAGE_BLOCKS, APPS.md §7): its JSON, heap, NULL
     * for none. Drawn in place of the body, which holds its text form. */
    char           *blocks;
} oca_msg;

/* How many live thread replies can be waiting for the toast pass at once. The
 * pass runs every tick, so this only has to survive a burst between two of
 * them; a deeper queue would only mean toasting something older. */
#define OCA_MAX_THREAD_NOTICES 32

/* A live thread reply that may deserve a toast (REQ-061). `mentioned` and
 * `keyword_hit` are resolved WHEN THE REPLY ARRIVES, against the full body,
 * because the body itself is not kept — the excerpt below is for the toast, and
 * scanning a truncated body would silently lose a mention past the cut. Whether
 * it actually notifies is decided later, from state that can change in between:
 * the channel's mute and level, the author's priority, the schedule and the
 * pause. */
typedef struct {
    uint64_t channel_id;
    uint64_t message_id;
    uint64_t parent_id;
    uint64_t author_id;
    uint8_t  mentioned;
    uint8_t  keyword_hit;
    uint8_t  action;       /* the reply is an action: body is its text (REQ-058) */
    char     body[256];    /* NUL-terminated excerpt, for the toast */
} oca_thread_notice;

/* Calls (REQ-150, REQ-301-305). The Calls section lists at most this many; a
 * workspace with more calls going at once than a sidebar can show has a
 * different problem. */
#define OCA_MAX_CALLS_LISTED 32
#define OCA_MAX_CALL_NOTICES 8

/* An invitation that may deserve a toast (REQ-302), decided when it is taken,
 * like a thread reply: mute, the schedule and the pause can change between. */
typedef struct {
    uint64_t channel_id;
    uint64_t call_id;
    uint64_t starter;
} oca_call_notice;

/* An encrypted DM's session on this device, as the UI shows it (PRIVATE-DM.md).
 * `id` is its channel, whose messages are the conversation; `state` is the last
 * OCA_PDM_EV_* that changed it (INVITED, OPENING, OPEN, KEY_CHANGED or ENDED). An
 * invitation has a view and no channel until it is accepted. */
#define OCA_PDM_VIEW_MAX   16
typedef struct {
    uint64_t     id, peer;
    uint8_t      state, reason;
    char         safety[72];
} oca_pdm_view;

/* A summary made while its asker was not watching (REQ-310, SUMMARY_READY):
 * made (`status` OCW_SUM_OK) or not, over the span asked for. */
typedef struct {
    uint64_t id, channel_id, start_ms, end_ms, made_at_ms;
    uint8_t  scope, status, toasted;
} oca_summary_notice;

typedef struct {
    uint64_t channel_id;
    char    *name;         /* heap; NULL until a CHANNEL_LIST entry names it */
    oca_msg  *msgs;
    size_t   n_msgs, cap_msgs;
    char    *topic;        /* heap; NULL = none (REQ-034) */
    /* The long-form description (REQ-034). Not on the channel list, so it is
     * unknown until asked for: `description_known` is what tells "none" apart
     * from "never fetched", which a NULL alone cannot. */
    char    *description;  /* heap; NULL = none, or not yet known */
    uint8_t  description_known;
    uint8_t  archived;     /* read-only; hidden from the default list (REQ-035) */
    /* An encrypted DM (PRIVATE-DM.md): its session is oca_model_pdm(id). Its
     * texts are wiped from memory when it is forgotten, which also takes it out
     * of the sidebar. */
    uint8_t  e2e, forgotten;   /* forgotten: also a private channel or a group message this person is out of */
    /* A call's own chat (CALLS.md §1): the call's id. In no conversation list;
     * reached from the call's view and its page. */
    uint64_t call_id;
    uint32_t info_seq;     /* bumped by every CHANNEL_INFO for it: a roster on screen
                            * asks again when it moves, since an invite or a removal
                            * is answered with one and nothing else says so */
    uint64_t created_at;   /* from CHANNEL_INFO; shown in the About surface */
    /* The newest message, for a scannable list. Seeded by CHANNEL_LIST and kept
     * live by BROADCAST — otherwise it would be right only at connect. */
    char     preview[128];
    uint64_t preview_author;
    uint8_t  preview_action;   /* preview is an action's text (REQ-058) */
    uint64_t high_water;   /* dedup mark: ignore message_id <= this (ARCH-45) */
    uint64_t read_marker;  /* high_water as of the last mark-read; drives unread */
    int      unread;       /* messages from others since the last mark-read */
    /* Of those, the ones that are about YOU -- a mention, a keyword, a priority
     * person -- which the badge counts; the rest are a dot (oca_model_badge). */
    int      priority_unread;
    /* Server-reported, from CHANNEL_LIST — the only activity a cache-less client
     * (ARCH-88) knows about a channel it has not opened. `srv_unread` seeds the
     * badge before any backfill; `last_message_at` drives Recency sorting. */
    uint64_t last_message_at;
    uint32_t srv_unread;
    uint8_t  joined;
    /* When I last opened it, or joined it when never (CHANNEL_LIST); 0 not
     * known. may_leave: 0 when I am in only through a group. */
    uint64_t last_visit;
    uint8_t  may_leave;
    uint8_t  history_requested; /* a backfill has been asked for (once per open) */
    uint8_t  kind;             /* OCW_CHANNEL_KIND / _DM / _SEARCH */
    /* A search channel (SEARCH-CHANNELS.md): its query, its scope
     * (OCW_SEARCH_SCOPE_*) and who made it, as SEARCH_CHANNEL_INFO said. */
    char     sc_query[OCW_SEARCH_QUERY_MAX + 1];
    uint8_t  sc_scope;
    uint64_t sc_creator;
    uint8_t  is_public;        /* 1 public, 0 private/DM (REQ-031) */
    uint64_t peer_id;          /* DM: the other participant (for the title) */
    /* GROUP DM (REQ-056): every participant, including you. n_peers is 0 for a
     * channel and for a 1:1 DM — a DM IS a group when it has more than two people
     * in it, which is what a DM's identity has always been on the server. Carried on
     * the channel so the sidebar can title it on first paint. */
    uint64_t peers[9];
    uint16_t n_peers;
    uint8_t  notify_level;     /* OCW_NOTIFY_ALL/_MENTIONS/_NONE (REQ-130) */
    /* Muted (REQ-137) — NOT the same as level=NONE. Level decides whether
     * the daemon notifies; muted also de-emphasises the row and suppresses its
     * unread badge, so a conversation can be quiet but still countable, or
     * countable but silent. */
    uint8_t  muted;
    /* When a timed mute ends (REQ-137), as the last NOTIFY_PREFS said; 0 for a
     * mute with no end, or none. The daemon ends it; the client keeps no clock. */
    uint64_t muted_until_ms;
    /* Every thread in it followed (REQ-282): a reply anywhere in it counts as a
     * reply in a thread this reader is in, unless that thread is unfollowed. */
    uint8_t  follow_threads;
    /* Per-member read cursors (REQ-090 seen-by): the highest message id each
     * member has read in this channel. Advance-only; drives "seen by …". */
    oca_read_cursor_view *readers;
    size_t   n_readers, cap_readers;
    /* The groups this channel has (REQ-309): their members are in it through
     * them. From CHANNEL_GROUPS; a deleted group is taken out here too. */
    uint64_t groups[OCW_MAX_CHANNEL_GROUPS];
    uint16_t n_groups;
    /* Who made it (0 unknown) and who runs it (REQ-036b), from CHANNEL_INFO;
     * `managers_known` once one has said. */
    uint64_t creator_id;
    uint64_t managers[OCW_MAX_CHANNEL_MANAGERS];
    uint16_t n_managers;
    uint8_t  managers_known;
    /* Its bookmarks, in order (heap; NULL with none), from BOOKMARKS, which
     * carries the whole list each time; `bookmarks_known` once one has come. */
    oca_bookmark *bookmarks;
    uint16_t      n_bookmarks;
    uint8_t       bookmarks_known;
    /* The RSS and Atom feeds it follows (REQ-403; heap, NULL with none), from
     * CHANNEL_FEEDS, the whole list each time; `feeds_known` once one has come. */
    oca_feed     *feeds;
    uint16_t      n_feeds;
    uint8_t       feeds_known;

    /* Who may post here (OCW_POST_*), from CHANNEL_INFO and CHANNEL_LIST. */
    uint8_t  post_policy;

    /* A DM this person closed: out of the sidebar until a message comes or
     * they open it (CHANNEL_LIST, CONVERSATION_CLOSED). */
    uint8_t  closed;

    /* A DM proposed to become a private channel (DM_CONVERSION): who proposed
     * it (0 when none waits), the name, and who has agreed. */
    uint64_t dmc_proposer;
    char     dmc_name[OCW_MAX_CHANNEL_NAME + 1];
    uint64_t dmc_agreed[OCW_MAX_GROUP_DM + 1];
    uint8_t  dmc_n;

    /* Who may start a call from it (OCW_CALLS_*, REQ-301), from CHANNEL_INFO
     * and CHANNEL_LIST. */
    uint8_t  call_policy;
    uint8_t  hidden_tabs;          /* the tabs hidden in it, OCW_TAB_* */
    /* How many members it has, from CHANNEL_LIST (protocol 92); 0 until a
     * list has said. */
    uint32_t member_count;
} oca_channel;

/* `dnd` is a SECOND AXIS beside status, not a status value (REQ-122): a person
 * can be online and not to be disturbed, and one field could not say both. */
typedef struct { uint64_t user_id; uint8_t status; uint8_t dnd; } oca_presence_row;

/* A tenant roster entry (from LIST_USERS): id, display name, role, disabled. */
typedef struct {
    uint64_t user_id;
    char     name[64];
    /* What a client shows for them: the name, with " (deactivated)" once they
     * have been removed (REQ-033). oca_model_user_name returns it. */
    char     label[80];
    uint8_t  role;
    uint8_t  disabled;
    /* Custom status (REQ-241) and profile fields (REQ-240). Kept on
     * the roster entry rather than in a side table so a member list can render a
     * status without a second lookup — the roster is small and already in memory.
     * An EXPIRED status arrives empty: the daemon applies that rule, so no client
     * needs its own clock to decide. */
    /* Sized to the event field it is copied from (oca_ev.emoji), not to what a
     * status emoji "should" need: a shorter buffer truncated the copy, and
     * truncating UTF-8 at a byte offset splits a codepoint and produces a
     * status nothing can render. Matching the source makes the copy total. */
    char     status_emoji[40];
    char     status_text[80];
    uint64_t status_expires;
    char     title[64];
    char     timezone[48];
    uint64_t avatar_id;
    /* Read beside the name, so they ride USER_LIST with the fields above
     * (REQ-240/289). A phone number does not: it reaches the card through
     * PROFILE_INFO, and is not held for every member of the roster. */
    char     full_name[64];
    char     pronouns[32];
    char     voice_id[32];   /* read aloud in this voice (REQ-292); "" = not chosen yet */
    char     pronunciation[104];   /* how their name is said (REQ-240): "DAH-na LEE"; "" = not given */
    /* Filled by PROFILE_INFO only, never by USER_LIST: a phone number reaches
     * the person who opened the card, not every roster fan-out. Empty until a
     * card is fetched, which is what "not on the roster" means here. */
    char     phone[40];
    /* Out of office (REQ-122), as stored: in force while start <= now < end
     * (oca_model_ooo_active), so it goes at its end with nothing sent. */
    uint64_t ooo_start, ooo_end;
    char     ooo_message[OCW_OOO_MESSAGE_MAX + 1];
    /* An agent (USER_LIST's OCW_USER_AGENT): not a person; every surface that
     * names it tags it, and none shows its presence, status or local time. */
    uint8_t  agent;
    /* An app's bot (USER_LIST's OCW_USER_BOT): posts as its app, and every
     * surface that names it marks it "App" (docs/details/APPS.md §4). */
    uint8_t  bot;
    /* Their address and when they were last around (USER_LIST): the last for
     * an owner or an admin alone, 0 otherwise (the admin console's Members). */
    char     email[255];
    uint64_t last_seen;
} oca_member;

/* A message only this person sees (EPHEMERAL), never stored. */
#define OCA_EPHEMERAL_MAX 16
typedef struct {
    uint64_t id, channel_id, author_id, at, thread_root;
    char    *body;   /* heap */
    char    *blocks; /* heap, its Block Kit JSON, NULL none */
    char     author_name[64], author_icon[64];   /* the name and icon an app posted it under, "" its own */
} oca_ephemeral;

/* A view an app shows: a modal, or a Home tab. `json` the view as the app
 * sent it, `errors` the app's or the daemon's errors by block_id ("" the key
 * for the whole), NULL for none. Heap both. */
#define OCA_MODALS_MAX 3
#define OCA_HOMES_MAX  8
typedef struct {
    uint64_t id, install, bot;
    char     app_name[96];
    char    *json, *errors;
} oca_appview;

/* One token of an agent, as member administration lists it: never the token. */
typedef struct {
    uint64_t id, created_by, created_at, last_used_at;
    char     name[64];
    char     scopes[1024];
    char     last_from[64];
} oca_agent_token_row;

/* One AI-client connection (AUTH.md §8.13), as a list shows it: never a token. */
typedef struct {
    uint64_t id, user_id, created_at, last_used_at, expires_at;   /* expires 0: never */
    uint32_t lifetime_days;
    char     user_name[64];
    char     client_name[104];
} oca_conn_view;
/* One outgoing webhook, as Admin lists it: never its secret. */
typedef struct {
    uint64_t id, created_by, created_at;
    char     url[512];
    char     events[256];
    char     reason[160];     /* why it was turned off, when the daemon did */
    uint8_t  enabled;
    uint16_t n_channels;
    uint64_t channels[OCW_OUTWH_MAX_CHANNELS];
} oca_outwh_view;

/* A workspace's own profile field, and one person's value for one. */
typedef struct { uint64_t id; uint8_t kind; uint16_t position;
                 char label[OCW_PROFILE_FIELD_LABEL_MAX + 1];
                 char section[OCW_PROFILE_FIELD_SECTION_MAX + 1]; } oca_pfield;   /* section: "" none (REQ-240) */
typedef struct { uint64_t user_id, field_id; char value[OCW_PROFILE_FIELD_VALUE_MAX + 1]; } oca_pfvalue;

/* An ephemeral "user is typing in channel" mark, expiring on a timeout. */
/* `thread_root`: the thread they type in, 0 for the main scroll (REQ-121). */
typedef struct { uint64_t channel_id; uint64_t user_id; long long seen; uint64_t thread_root; } oca_typing_row;

/* One full-text search hit (REQ-080). */
typedef struct { uint64_t message_id, channel_id, author_id, server_time; char *snippet;
                 uint8_t action; /* the snippet is an action's text (REQ-058) */
                 int64_t rank;   /* relevance, the next page's cursor beside the id */ } oca_search_result;

/* One reactor entry (from LIST_REACTIONS -> REACTIONS, REQ-071): who reacted
 * with which emoji on the inspected message. */
typedef struct { uint64_t user_id; char emoji[40]; } oca_reactor_row;
typedef struct { uint64_t user_id; uint8_t option; } oca_voter_row;   /* REQ-225 */

/* One entry of a channel's pins list (REQ-230). The body travels with it, so a
 * frontend can render the list without the message being in loaded history. */
typedef struct {
    uint64_t message_id, author_id, server_time, pinned_by, pinned_at;
    char    *body;                /* heap */
    char     attach_name[128];    /* first attachment, "" if none */
    uint8_t  action;              /* body is an action's text (REQ-058) */
} oca_pinned_row;

/* One member of a CHANNEL (REQ-031) — distinct from oca_member, which is the
 * tenant roster. Keeping both is the point: showing the tenant's people beside a
 * channel name was the bug this replaces. */
typedef struct { uint64_t user_id, joined_at; uint8_t role; } oca_chan_member;

/* One live session (REQ-182). No token: only its hash exists server-side. */
typedef struct {
    uint64_t session_id, created_at, last_seen, expires_at;
    uint8_t  current;
    char     device[64];
} oca_session_row;

/* (channel, count) — the shape of a census row. */
typedef struct { uint64_t channel_id; uint32_t count; } oca_chan_count;

/* One file shared in a channel (REQ-143, ARCH-91). */
typedef struct {
    uint64_t id, channel_id, message_id, uploader_id, size, created_at;
    uint8_t  reclaimed;
    char     filename[128], mime[128];
    uint8_t  media_kind;         /* a video message lists as video (REQ-165) */
    uint32_t duration_ms;
} oca_file_view;

/* One outstanding invite (REQ-026). No token: only its SHA-256 is stored
 * server-side, so there is nothing to carry. */
#define OCA_INVITE_BATCH_MAX 50   /* Invite people: at most this many at once */
typedef struct { uint64_t invite_id, expires_at, created_by; uint8_t role;
                 uint16_t uses, used; } oca_invite_row;   /* uses 0 = no limit */

/* One saved item (REQ-231) — private to this user. */
typedef struct {
    uint64_t message_id, channel_id, author_id, server_time, saved_at;
    char    *body;                 /* heap */
    char     attach_name[128];
    uint8_t  action;               /* body is an action's text (REQ-058) */
    uint64_t remind_at;            /* its reminder (REQ-283), 0 for none */
    uint64_t done_at;              /* checked off (REQ-231), 0 not */
} oca_saved_view;

/* One of my to-do items (REQ-231): not a message, and not one of a message's
 * to-do lists (oca_todo_view): a task of my own. */
typedef struct {
    uint64_t id, due_at, remind_at, done_at, created_at;
    char     text[OCW_TODO_TEXT_MAX + 1];
} oca_task_view;

/* One draft (REQ-223, ARCH-101). Keyed by the conversation, not by time: there
 * is exactly one per (channel, thread root), which is why a write replaces
 * rather than appends. `gen` is the sync generation — see oca_model_drafts_begin. */
typedef struct {
    uint64_t channel_id;
    uint64_t thread_root;
    uint64_t updated_ms;
    char    *body;        /* heap, never NULL for a stored draft */
    char    *recipients;  /* heap or NULL; the unaddressed draft's ids (REQ-229) */
    uint32_t gen;
    /* Written here while signed out: the server has not had it, so the list a
     * sign-in brings cannot know it. Kept through that one list (the save
     * queued behind it reaches the server after), and the next decides. */
    uint8_t  offline;
    /* A NAMED draft (REQ-223): the server's id and its name; 0 and NULL for
     * the composer's own, which is the one a conversation shows in its box. */
    uint64_t id;
    char    *name;
} oca_draft_view;

/* One thread in the aggregated view (REQ-062). `gen` is the sync generation, as
 * drafts use it: a list replaces what the server did not mention. */
typedef struct {
    uint64_t root_id, channel_id, root_author;
    uint64_t root_at, last_reply_at;
    uint32_t reply_count, unread;
    uint8_t  following;
    char    *preview;     /* heap */
    uint8_t  action;      /* the root is an action; preview is its text (REQ-058) */
    uint32_t gen;
} oca_thread_view;

/* One scheduled message (REQ-224). `state` is OCW_SCHED_*; a FAILED one keeps its
 * reason, because that is the whole of what its author needs to see. */
typedef struct {
    uint64_t id;
    uint64_t channel_id;
    uint64_t send_at_ms;
    uint8_t  state;
    char    *body;        /* heap */
    char     fail[96];
    uint32_t gen;
} oca_sched_view;

/* One activity item (REQ-139): `text` is the message for a mention or reply and
 * the emoji for a reaction. */
typedef struct {
    uint8_t  kind;
    uint64_t message_id, channel_id, actor_id, at;
    char    *text;                 /* heap */
    uint8_t  action;               /* text is an action's text (REQ-058) */
} oca_activity_view;

/* One incoming-webhook entry (from LIST_WEBHOOKS -> WEBHOOK_LIST, REQ-170): the
 * webhook's id + label + disabled flag. Tokens are never listed (shown once at
 * creation, in webhook_token). */
typedef struct { uint64_t webhook_id; char label[64]; uint8_t disabled; } oca_webhook_view;

/* One transfer's latest notice (0 tag = an empty slot): bytes moved of the
 * total, the phase (0 running, 1 done, 2 failed) and, for a job that posts
 * several files, which file is moving: one past the last once the message is
 * written and the daemon's answer is waited for. */
#define OCA_MODEL_XFERS 32
typedef struct { uint64_t tag, done, total; uint8_t phase, file; } oca_xfer_state;

#define OCA_CAPTIONS    3     /* how many are kept */
#define OCA_CAPTION_MAX 400   /* bytes of one, cut at a whole character */

typedef struct {
    bool     connected;
    bool     authed;
    bool     greeted;                 /* the workspace answered this connection's HELLO */
    uint64_t user_id;                 /* our own id, from AUTH_OK */
    /* Workspace facts from WORKSPACE_INFO (infra config the daemon serves). */
    uint8_t  deployment_mode;         /* 0 self-hosted · 1 managed */
    uint8_t  workspace_mode;          /* OCW_WS_MODE_*: a public demo says so (AUTH.md §8.12) */
    uint32_t max_users;               /* 0 = unlimited */
    char     workspace_name[64];      /* "" ⇒ frontend derives from the host subdomain */
    char     workspace_audience[132]; /* its audience id with OpenChime's services; "" ⇒ not enrolled */
    char     server_build[48];        /* the daemon's build id (SERVER_BUILD); "" from a daemon that does not say */

    /* Read-aloud (REQ-291-295, ARCH-111), from TTS_INFO after auth and replaced
     * on every reconnect. Without it a frontend shows nothing of the feature. */
    char     capabilities[256];         /* the daemon's feature names, comma separated */
    /* The workspace's settings (WORKSPACE_SETTINGS), read-only: what the
     * daemon's configuration tells clients, replaced whole at each sign-in.
     * Read with oca_model_workspace_setting. */
    char    *ws_settings;               /* heap: "key\x1fvalue\x1e..." as it came */
    uint8_t  n_voices;
    /* Wide enough for the whole string. It was 64 while the daemon sent 71
     * characters, so this silently held a truncated version -- harmless only
     * because nothing compares it, which is exactly how it would go wrong. */
    char     tts_model_version[96];
    char     tts_preview[160];        /* the sentence that auditions a voice */
    oca_voice voices[OCA_VOICE_MAX];

    /* Talking mode (one conversation at a time): 0 = off. Messages that arrive
     * from the moment it is turned on are queued and spoken in order; the queue
     * running dry is not the end, it waits for the next message. It belongs to
     * the conversation on screen -- a frontend turns it off when the user leaves,
     * and turning it on for another conversation replaces it. */
    uint64_t listen_channel;
    uint64_t listen_queue[OCA_LISTEN_QUEUE_MAX];
    uint8_t  n_listen_queue;
    uint64_t listen_fetching;         /* the message whose speech is on its way */
    uint64_t listen_ready_id;         /* speech in hand, waiting for the frontend */
    uint8_t *listen_ready;            /* the MP4; owned here until taken */
    size_t   listen_ready_len;
    uint8_t *preview_ready;           /* a voice's audition MP4 (REQ-292), owned until taken */
    size_t   preview_ready_len;
    uint64_t listen_playing;          /* what the frontend says it is playing now */
    uint32_t listen_skipped;          /* messages passed over, for the notice line */

    /* Voice input (REQ-296-300, ARCH-112), from STT_INFO after auth. */
    char     stt_model_version[96];
    char     stt_lang[16];
    uint32_t stt_max_ms;              /* the longest segment the daemon accepts */
    /* Push-to-talk words waiting for the composer they were spoken into, in the
     * order spoken. Owned here until the frontend takes them. */
    struct { char *text; uint64_t channel_id, thread_root; } stt_words[OCA_STT_WORDS_MAX];
    uint8_t  n_stt_words;
    /* A video message's transcript in the making (VIDEO-MESSAGES.md §10b): the
     * recognizer's answer to each segment sent in OCW_STT_MODE_TRANSCRIPT. */
    struct { uint32_t segment_id; char *text; } vm_stt[OCA_VM_SEGMENTS_MAX];
    uint8_t  n_vm_stt;
    /* Segments answered, and the last one refused and why, for the frontend to
     * say so once. */
    uint32_t stt_answered;
    uint32_t stt_error_seq;
    uint16_t stt_error_code;
    /* How many times the keyring refused to keep a sign-in or a trusted
     * certificate (OCA_EV_KEYRING_REFUSED), for the frontend to say so once each. */
    uint32_t keyring_refused_seq;
    oca_channel      *channels;
    size_t           n_channels, cap_channels;
    oca_presence_row *presence;
    size_t           n_presence, cap_presence;
    oca_typing_row   *typing;
    size_t           n_typing, cap_typing;
    /* The open thread (REQ-060): the parent's channel + id, and its replies. A
     * frontend opens a thread, gets replies streamed in, and renders parent +
     * replies in place of the channel; thread_open is 0 when no thread is open. */
    uint8_t   thread_open;
    uint64_t  thread_channel, thread_parent;
    oca_msg   *thread_msgs;
    size_t    n_thread_msgs, cap_thread_msgs;
    /* A LIST_THREAD replay is in flight: set when the thread is opened, cleared
     * by its THREAD terminator. History and a live reply arrive as the same
     * frame, and only the second is worth interrupting anyone for. */
    uint8_t   thread_replay;
    /* Replies that arrived live and may be worth a toast (REQ-061). A thread
     * reply never enters a channel's scroll (REQ-060) and so never moves the
     * high-water mark the toast pass watches, and its body is dropped entirely
     * unless its thread happens to be open — so what a toast needs is kept here
     * as it arrives, and nowhere else. Bounded and oldest-dropping: a burst
     * costs the oldest notice, never memory. */
    oca_thread_notice notices[OCA_MAX_THREAD_NOTICES];
    size_t    n_notices;
    /* The open search view (REQ-080): the query and its hits. */
    uint8_t   search_open;
    char      search_query[128];
    /* The last SYNC_DONE token a test harness's barrier was answered with. */
    uint64_t  sync_done;
    uint8_t   search_sort;       /* OCW_SEARCH_*: the order the hits are in */
    uint64_t  search_scope;      /* one conversation by id, 0 for none (REQ-080) */
    oca_search_result *search_results;
    size_t    n_search, cap_search;
    /* The server said it had more hits than it sent. The wire gained a keyset
     * cursor, so this now drives a "Load more" affordance rather than only an
     * apology; it still exists to be honest about the cap
     * rather than to drive a load-more. */
    uint8_t   search_truncated;
    /* The server has answered the open query (any page, an empty one
     * included): what tells "Loading…" from "nothing matched". */
    uint8_t   search_answered;
    /* The open "who reacted" view (REQ-071): the inspected message + its full
     * reactor list. reactlist_open is 0 when no such overlay is open. */
    uint8_t   reactlist_open;
    uint64_t  reactlist_message;
    /* A reaction to that message arrived after the list was asked for: the
     * list may have been read before it was stored, so it is asked for again
     * (oca_client_tick), in the channel the reaction named. */
    uint8_t   reactlist_resend;
    uint64_t  reactlist_resend_channel;
    /* The last answer to a jump to a date (oca_client_find_at_time): found_seq
     * moves on each one, so a frontend acts on it once. found_mid 0 means the
     * conversation has no messages; found_exact 0 that it is the last before
     * the time asked, none being later. */
    uint32_t  found_seq;
    uint64_t  found_channel, found_parent, found_mid, found_time;
    uint8_t   found_exact;
    /* A message moved into a conversation this client holds (REQ-053): the
     * rows are read back there (oca_client_tick) as any others are -- around
     * the message at a top level, or the open thread again. */
    uint64_t  moved_fetch_channel, moved_fetch_message;
    uint8_t   moved_fetch_thread;
    /* A reminder come due while connected (REQ-283): reminder_seq moves on with
     * each, so a frontend tells the person once; the message and its
     * conversation. Reminders known on saved items are on each message
     * (oca_msg.remind_at) and saved row; oca_model_reminder finds one. */
    uint32_t  reminder_seq;
    uint64_t  reminder_mid, reminder_channel;
    /* A reminder on one of my to-do items, come due: it and its text; the
     * same sequence moves (reminder_mid 0 then). */
    uint64_t  reminder_todo;
    char      reminder_todo_text[OCW_TODO_TEXT_MAX + 1];
    /* My to-do items (REQ-231), listed with saved items and kept up to date
     * by every change on any device: open ones and those done in 30 days. */
    oca_task_view *tasks;
    size_t    n_tasks, cap_tasks;
    oca_reactor_row *reactors;
    size_t    n_reactors, cap_reactors;
    /* The open "who voted" view (REQ-225), on the who-reacted pattern: the
     * poll and the answer, row by row. 0 when none is open. */
    uint8_t   voterlist_open;
    uint64_t  voterlist_message;
    oca_voter_row *voters;
    size_t    n_voters, cap_voters;
    /* The open pins view (REQ-230): a channel's pinned messages. pinlist_open
     * is 0 when no such overlay is open. Distinct from the per-message `pinned`
     * flag, which is what marks a pin inline in the transcript. */
    uint8_t   pinlist_open;
    uint64_t  pinlist_channel;
    uint8_t   pinlist_loading;   /* asked, terminator not yet seen */
    oca_pinned_row *pins;
    size_t    n_pins, cap_pins;
    /* The open summary (REQ-310): one conversation over one span, asked as
     * `summary_req`. Shown to the person who asked and kept nowhere: closing it
     * forgets it, and an answer to anything but the open request is dropped.
     * While `summary_loading`, nothing has come back; then `summary_status` is
     * OCW_SUM_*, with `summary` when OK and `summary_error` (heap) otherwise. */
    uint8_t   summary_open;
    uint8_t   summary_loading;
    uint8_t   summary_scope;     /* OCW_SUM_UNREAD... */
    uint8_t   summary_status;
    uint32_t  summary_req;
    int32_t   summary_position;  /* requests ahead of it while loading; -1 until told */
    uint8_t   summary_resend;    /* the connection dropped while loading: ask again once signed in */
    uint64_t  summary_notice;    /* opened from this notice (SUMMARY_OPEN), 0 when asked */
    uint64_t  summary_channel;
    uint64_t  summary_start, summary_end;   /* the span: asked for, then as covered */
    uint64_t  summary_root;      /* OCW_SUM_THREAD: the thread's root */

    /* OCW_SUM_FILE: the file summarized, and its name, for the pane's title. */
    uint64_t  summary_attachment;
    char      summary_file_name[256];
    char     *summary_error;
    oca_summary_view summary;
    /* Summaries made while their asker was not watching, not yet opened or
     * dismissed (SUMMARY_READY), oldest first. `toasted`: given to the
     * frontend once (oca_model_summary_notice_take). */
    oca_summary_notice *sum_notices;
    size_t    n_sum_notices, cap_sum_notices;
    /* The selected channel's own member roster (REQ-031) and shared files
     * (REQ-143). Both are per-channel views, refreshed on open rather than
     * cached: a client stores nothing (ARCH-88) and a stale roster is worse
     * than a moment's load. */
    uint64_t  chanmem_channel;
    uint8_t   chanmem_loading;
    oca_chan_member *chanmem;
    size_t    n_chanmem, cap_chanmem;
    /* Of those, who is in only through a group (REQ-309): CHANNEL_VIA_GROUP,
     * after the list. Owned; replaced whole. */
    uint64_t *chanmem_via;
    size_t    n_chanmem_via;
    uint8_t   filelist_open, filelist_loading;
    uint64_t  filelist_channel;      /* 0 = the workspace-wide view */
    uint64_t  filelist_folder;       /* a folder of mine listed in its place; 0 none (REQ-143) */
    uint64_t  filelist_uploader;     /* one person's files only (a profile's View files), 0 anyone's */
    oca_file_view *files;
    size_t    n_files, cap_files;
    /* The daemon stopped at a page boundary and more remain (REQ-143): what a
     * "load more" affordance is drawn from, and what oca_client_list_files_more
     * refuses without. */
    uint8_t   files_more;
    /* Search's files (its Files tab): files by name or type, across every
     * channel the person reads, kept apart from the Files view's list. */
    oca_file_view *sfiles;
    size_t    n_sfiles, cap_sfiles;
    uint8_t   sfiles_loading, sfiles_more;
    char      sfiles_query[OCW_MAX_FILE_SEARCH + 1];
    /* The files lists asked for and not yet answered, oldest first: which list
     * each is for (1 search's) and the channel asked about. Replies come in
     * order, so a row goes to the oldest; a refused one, answered with a bare
     * error, is passed over when a reply for another channel comes. */
    struct { uint8_t search; uint64_t ch; } freq[16];
    uint8_t   n_freq;
    /* The caller's own live sessions (REQ-182). Refreshed on open like every other
     * report; a client caches nothing (ARCH-88). */
    uint8_t   sessions_open, sessions_loading;
    oca_session_row *sessions;
    size_t    n_sessions, cap_sessions;
    /* Which channels hold files, with counts. Server-computed, so the Files
     * column is complete rather than "whatever was in the newest 200". */
    oca_chan_count *fchans;
    size_t    n_fchans, cap_fchans;
    /* Saved items (REQ-231) and the activity feed (REQ-139). Both are per-user
     * lists refreshed on open — a client caches nothing (ARCH-88). */
    uint8_t   saved_open, saved_loading;
    oca_saved_view *saved;
    /* The reminders I made (REQ-283), soonest first; `reminders_seq` moves
     * with each list. */
    oca_reminder *reminders;
    uint16_t  n_reminders;
    uint32_t  reminders_seq;

    /* Files I may restore (REQ-052), newest deletion first; `dfiles_seq`
     * moves with each list. */
    oca_deleted_file *dfiles;
    uint16_t  n_dfiles;
    uint32_t  dfiles_seq;
    size_t    n_saved, cap_saved;
    /* Drafts (REQ-223). Always loaded — the sidebar marks conversations that
     * hold one — so unlike `saved` this has no open/close, only a generation
     * that a full LIST bumps so stale entries can be swept when it completes. */
    /* Threads I am in (REQ-062), newest activity first as the server ordered them. */
    oca_thread_view *threads;
    size_t    n_threads, cap_threads;
    uint32_t  thread_gen;
    uint8_t   threads_loading;
    oca_draft_view *drafts;
    size_t    n_drafts, cap_drafts;
    uint32_t  draft_gen;
    oca_sched_view *scheds;
    size_t    n_scheds, cap_scheds;
    uint32_t  sched_gen;
    uint8_t   activity_open, activity_loading;
    /* Requests for the list whose end has not come back: the rows that arrive
     * while more than one is out belong to one superseded by a newer filter. */
    uint8_t   activity_pending;
    oca_activity_view *activity;
    size_t    n_activity, cap_activity;
    uint64_t  activity_seen;      /* watermark from the last feed read */
    /* The tenant roster (REQ, LIST_USERS) + whether the roster view is open. */
    uint8_t   roster_open;
    oca_member *users;
    /* The workspace's own sender (USER_LIST `flags`, OCW_USER_SYSTEM), which
     * posts what the workspace says, such as its welcome. Kept out of `users`,
     * so no list of people can offer it; 0 until the daemon names one. */
    uint64_t   ws_sender;
    size_t    n_users, cap_users;
    /* Notification preferences (REQ-130/131): the DND window (minutes since
     * midnight, local) + whether the prefs overlay is open. Per-channel levels
     * live on each oca_channel.notify_level. A NOTIFY_PREFS frame is a full sync. */
    /* The custom-emoji catalogue (REQ-072). */
    oca_custom_emoji *cemoji;
    size_t    n_cemoji, cap_cemoji;
    /* The workspace's user groups (REQ-307), each owned here. A list answer is
     * the whole truth: what it did not mention by its end is gone. */
    oca_group_view **groups;
    uint64_t *group_gen;           /* per group: the list it was last seen in */
    size_t    n_groups, cap_groups;
    uint64_t  groups_gen;
    uint8_t   prefs_open;
    /* The recurring SCHEDULE (REQ-136): `dnd_mode` is OCW_DND_*, and the window
     * is the hours notifications are ALLOWED — the opposite sense from the quiet
     * window it replaced, which is why the fields are named for it. */
    uint8_t   dnd_mode;
    /* The schedule above is the workspace's default (OPENCHIME_DEFAULT_QUIET_HOURS),
     * followed because this person never set their own (OCW_DND_FROM_DEFAULT). */
    uint8_t   dnd_default;
    int16_t   tz_offset_min;
    /* The reader's clock for time tokens (MARKDOWN.md §1c): 12-hour when set.
     * A frontend preference, told to the model (oca_model_set_clock12) so the
     * excerpts it builds read as the frontend does. */
    uint8_t   clock12;
    /* How many times my own whole profile (PROFILE_INFO for me) has arrived: a
     * form that asked for it (oca_client_get_profile) waits for this to move
     * before it shows the fields, the phone among them. */
    uint32_t  self_profile_seq;
    /* The workspace's own profile fields (PROFILE_FIELDS), in position order;
     * `pfields_seq` moves on every change. Each person's values, from the
     * PROFILE_INFO that carried them (heap, one row per person and field). */
    oca_pfield pfields[OCW_MAX_PROFILE_FIELDS];
    /* The workspace's linkifiers (MARKDOWN.md §4), in order, and each compiled
     * once as it is told, for oct_rt_linkifiers_set. */
    oca_linkifier lks[OCW_MAX_LINKIFIERS];
    oct_linkifier lk_compiled[OCW_MAX_LINKIFIERS];
    uint16_t  n_lks;
    uint32_t  lks_seq;
    uint8_t   n_pfields;
    uint32_t  pfields_seq;
    oca_pfvalue *pfvals;
    size_t    n_pfvals, cap_pfvals;
    uint16_t  allow_start_min, allow_end_min;
    ocw_schedule_day sched_days[OCW_SCHEDULE_DAYS];
    uint8_t   n_sched_days;
    /* Keyword alerts and priority people (REQ-135). Held so the client can
     * HIGHLIGHT what the server notified on — the same list, matched by the same
     * scanner, which is the whole point of ARCH-103. */
    char      kw_terms[OCW_MAX_KEYWORDS][OCW_KEYWORD_MAX];
    uint8_t   n_kw_terms;
    uint64_t  pri_people[OCW_MAX_PRIORITY];
    uint8_t   n_pri_people;
    /* The people I have muted (MUTED_USERS), as the daemon last said: their
     * messages notify me nowhere, count as unread for nobody here, and show
     * folded away until revealed, which is each frontend's own view state. */
    uint64_t  muted_users[OCW_MAX_MUTED_USERS];
    uint16_t  n_muted_users;
    /* The conversations I leave out of my search (REQ-081), as the daemon holds them. */
    uint64_t  search_excluded[OCW_MAX_SEARCH_EXCLUDED];
    uint16_t  n_search_excluded;
    uint32_t  muted_seq;          /* moves with every change */
    /* Whom I block and who may start a DM with me (BLOCKS), as the daemon last
     * said; `blocks_seq` moves with every change. `block_list` is the
     * workspace's blocks, an admin's, once asked (BLOCK_LIST). */
    uint64_t  blocks[OCW_MAX_BLOCKS];
    uint16_t  n_blocks;
    uint8_t   dm_privacy;
    uint32_t  blocks_seq;
    ocw_block_entry block_list[OCW_BLOCK_LIST_MAX];
    uint16_t  n_block_list;
    uint8_t   block_list_have;
    /* REQ-278: when the manual PAUSE ends, 0 for none. Distinct from the window
     * above in type as well as in name — one instant against a daily range. */
    uint64_t  snooze_until_ms;
    /* Whether I share my read receipts (REQ-090), as the daemon last said;
     * 1 until it says. */
    uint8_t   share_receipts;
    /* REQ-134: the level a channel takes when it has NO per-channel row. Server
     * state, not a client guess — the daemon is what decides whether to push. */
    uint8_t   notify_default;
    /* The last invite token minted this session (REQ-033, shown once): the
     * token is empty until an INVITE_CREATED arrives. */
    char      invite_token[96];
    uint8_t   invite_role;
    uint64_t  invite_expires;
    uint16_t  invite_uses;     /* how many may redeem it; 0 = no limit (REQ-026) */
    /* The address the last invite is bound to ("" for a bearer token), and the
     * one asked for but not answered yet: INVITE_CREATED does not repeat it. */
    char      invite_email[256];
    char      invite_asked_email[256];
    /* Several invited at once (Invite people): the addresses in the order
     * asked, and each answer paired with the next one unanswered -- a
     * connection's requests are answered in order. */
    int       invite_batch_n, invite_batch_asked, invite_batch_answered;
    char      invite_batch_addr[OCA_INVITE_BATCH_MAX][256];
    uint8_t   invite_batch_ok[OCA_INVITE_BATCH_MAX];
    char      invite_batch_why[OCA_INVITE_BATCH_MAX][96];
    /* How the workspace signs people in, from AUTH_CHALLENGE: one bit per
     * source kind, 1u << OCW_SOURCE_*. 0 until a connection has said. */
    uint32_t  signin_kinds;
    /* The provider its browser sources name, for people ("Google", "Google or
     * Microsoft"); "" where any of them names none a client knows. */
    char      signin_provider[64];
    /* The incoming-webhook overlay (REQ-170): the channel it lists, its webhooks,
     * and the last-minted token (shown once, empty until a WEBHOOK_INFO arrives).
     * weblist_open is 0 when no such overlay is open. */
    uint8_t   weblist_open;
    uint64_t  weblist_channel;
    oca_webhook_view *webhooks;
    size_t    n_webhooks, cap_webhooks;
    char      webhook_token[80];
    /* Agents (docs/details/MCP.md §3.1): the token just minted, held until a
     * frontend takes it (oca_model_take_agent_token), and the agent whose token
     * list is held. */
    /* A build's release notes as they came (PROTOCOL.md §5.16r), held until
     * a frontend takes them (oca_model_take_release_notes): central's status, 0
     * when they could not be fetched, and its body (heap). */
    int       rn_ready, rn_status;
    char     *rn_body;
    char      agent_token[96];
    char      agent_token_scopes[1024];
    uint64_t  agent_token_agent, agent_token_id;
    uint64_t  atokens_agent;
    oca_agent_token_row atokens[OCW_AGENT_TOKEN_LIST_MAX];
    uint8_t   n_atokens;
    /* A person's AI clients (AUTH.md §8.13): what the code they entered names
     * (conn_req_open until they approve or decline, and the code, client and
     * return address); the last decision (conn_decided, 1 approved, 2
     * declined, 0 none yet) and its client; and the connections listed, one's
     * own and, for an owner or admin, everyone's. Heap. */
    uint8_t   conn_req_open;
    char      conn_req_code[16];
    char      conn_req_client[104];
    char      conn_req_return[520];
    uint8_t   conn_decided;
    char      conn_decided_client[104];
    oca_conn_view *my_conns, *all_conns;
    size_t    n_my_conns, n_all_conns;
    uint8_t   all_conns_known;
    /* Outgoing webhooks (docs/details/WEBHOOKS.md): the list, once asked for
     * (`outwhs_have`), and a new one's secret, held until a frontend takes it
     * (oca_model_take_outwh_secret). */
    oca_outwh_view outwhs[OCW_OUTWH_LIST_MAX];
    uint8_t   n_outwhs, outwhs_have;
    char      outwh_secret[64];
    uint64_t  outwh_secret_id;
    /* Apps (docs/details/APPS.md §9): the list, uploads waiting first, once
     * asked for (`apps_have`; heap); the one arriving; an install's secrets,
     * held until a frontend takes them (oca_model_take_app_secrets); the last
     * refusal's reason (oca_model_take_app_refusal); the delegate keys, once
     * asked for (`app_dels_have`; heap). */
    oca_app_view *apps, *apps_next;
    size_t    n_apps, n_apps_next;
    uint8_t   apps_have;
    char      app_bot_token[96], app_level_token[96], app_signing_secret[72], app_client_secret[72];
    /* An external select's options, the last answer: its request, the
     * options' JSON (heap, or NULL) or why none (APPS.md §7.4). */
    uint32_t  app_options_req;
    char     *app_options;
    char      app_options_err[200];
    uint64_t  app_secrets_install;
    char      app_refusal[OCW_MANIFEST_ERR_MAX + 96];
    oca_app_delegate_view *app_dels;
    uint16_t  n_app_dels;
    uint8_t   app_dels_have;
    /* An inbound webhook's address, held until a frontend takes it
     * (oca_model_take_app_hook); the accounts connected to apps, once asked
     * for (`app_links_have`; heap), everyone's when `app_links_all`. */
    char      app_hook_url[300];
    uint64_t  app_hook_install;
    oca_app_link_view *app_links;
    uint16_t  n_app_links;
    uint8_t   app_links_have, app_links_all;
    /* The apps acting as me by a user token, once asked for (`app_grants_have`; heap). */
    oca_app_grant_view *app_grants;
    uint16_t  n_app_grants;
    uint8_t   app_grants_have;
    /* An install by OAuth an owner or admin entered the code of: the app and
     * what it asks for, the code, and where it returns, until approved,
     * declined or put away (oca_model_clear_app_code). */
    oca_app_view app_code_app;
    char      app_code[16], app_code_redirect[300];
    uint8_t   app_code_have;
    uint8_t   app_code_as_me;   /* it asks only to act as me, an installed app: mine to approve */
    /* Messages only this person sees (EPHEMERAL), never stored: the newest
     * OCA_EPHEMERAL_MAX, oldest first, each shown in its conversation after
     * what is stored there, and gone on reload. */
    oca_ephemeral ephemerals[OCA_EPHEMERAL_MAX];
    size_t    n_ephemerals;
    /* The commands and shortcuts usable in app_cmds_channel, as last told
     * (oca_client_app_commands); app_cmds_have once they have come. */
    oca_app_cmd *app_cmds;    /* heap */
    size_t    n_app_cmds;
    uint64_t  app_cmds_channel;
    uint8_t   app_cmds_have;
    /* An app's modal (APPS.md §7.2): its stack, the top last, at most
     * OCA_MODALS_MAX; and the Home tabs opened, the newest OCA_HOMES_MAX, one
     * an app. `views_seq` moves with every change. */
    oca_appview modals[OCA_MODALS_MAX];
    size_t    n_modals;
    oca_appview homes[OCA_HOMES_MAX];
    size_t    n_homes;
    uint32_t  views_seq;
    /* The last reset link made (AUTH.md §2): whose, and its token -- shown once. */
    uint64_t  reset_user_id;
    char      reset_token[80];
    /* Outstanding invites (REQ-026). Refreshed on open, like every other
     * admin report — a client caches nothing (ARCH-88). */
    uint8_t   invites_open, invites_loading;
    oca_invite_row *invites;
    size_t    n_invites, cap_invites;
    uint64_t  webhook_new_id;
    /* The synced client-settings bucket (the daemon-side config layer). A
     * CLIENT_SETTINGS frame — solicited or a device-sync push — replaces it
     * wholesale (OCA_EV_SETTINGS_BEGIN, then an OCA_EV_SETTING each), what it had
     * before being there until the new one is whole. The
     * frontend reads values with oca_model_setting and layers them over its
     * machine-local file defaults. */
    oca_setting *settings;
    size_t    n_settings, cap_settings;
    uint8_t   settings_synced;        /* a whole snapshot has arrived at least once */
    uint8_t   visits_known;           /* a CHANNEL_LIST has said when channels were last visited */

    /* The earlier versions last asked for (REQ-051); `versions_seq` moves
     * with each answer. */
    oca_versions *versions;
    uint32_t  versions_seq;
    uint16_t  settings_due;           /* the entries of the snapshot still to come */
    uint32_t  settings_gen;           /* which snapshot it is */

    /* Storage report (REQ-214). Owner/admin only, so it stays zeroed for a
     * member — the daemon refuses the request rather than sending zeros.
     * `storage_open` is frontend view state for the overlay. */
    oca_storage_view storage;
    uint8_t   storage_have;
    uint8_t   storage_open;

    /* Usage figures (REQ-043), owner/admin only: the last USAGE answered, kept
     * for the console's Usage tab; `usage_have` once one has come. */
    oca_usage_view usage;
    uint8_t   usage_have;
    /* The last HEAVY_QUEUED: a read-aloud render (kind 1, a message) or an
     * export (kind 2, an attachment) waits for the daemon's memory; the
     * sequence moves with each, for the app to say it once. */
    uint8_t   heavy_queued_kind;
    uint64_t  heavy_queued_id;
    uint32_t  heavy_queued_seq;

    /* The daemon's critical failures (REQ-263), owner/admin only. `srvalerts_have`
     * once a summary has come -- which only an owner's or admin's sign-in
     * brings: how many are unacknowledged and how many still hold. The list,
     * newest first, once asked for. `srvalerts_seq` moves with any change. */
    uint8_t   srvalerts_have;
    uint32_t  srvalerts_unacked, srvalerts_current;
    oca_srvalert_view *srvalerts;
    size_t    n_srvalerts, cap_srvalerts;
    uint32_t  srvalerts_seq;

    /* Audit log page (REQ-251), newest first. Owner/admin only. */
    oca_audit_view *audit;
    size_t    n_audit, cap_audit;
    uint8_t   audit_open;
    /* What the audit pages are narrowed to, sent with every page asked for:
     * 0, 0 and "" match any (PROTOCOL.md AUDIT_QUERY). */
    uint8_t   audit_family;
    uint64_t  audit_actor;
    char      audit_action[64];
    char     status[160];             /* last status / error line */
    char     moved_to[288];           /* the key the workspace said it is under now (WORKSPACE_ADDRESS), or "" */
    /* The last hard error (auth failed, unreachable, …). Unlike `status` it is
     * NOT overwritten by the "disconnected" line, so a login flow can read the
     * reason after the connection drops; cleared on a successful connect. */
    /* The most recent in-memory attachment fetch. The model holds the
     * bytes until a frontend takes them; taking transfers ownership, so nothing
     * accumulates if nobody asks. */
    /* A few, not one: transfers queue now, so a thumbnail and a video can both
     * land between two frames, and the second must not free the first. */
    struct { uint64_t id; uint8_t *data; size_t len; uint8_t rung; } fetched[8];
    uint8_t  n_fetched;
    struct { uint64_t id; uint8_t rung; } missing[16];   /* fetches that ended with nothing, until taken */
    uint8_t  n_missing;
    uint64_t pdf_id; uint32_t pdf_pages;             /* the PDF a page last came of, and how many it has */
    /* The transfer running now (0 tag = none), for a progress bar or ring. */
    uint64_t xfer_tag, xfer_done, xfer_total;
    uint8_t  xfer_phase;             /* the last notice: 0 running, 1 done, 2 failed */
    /* The latest notice for each recent transfer, by tag. The fields above keep
     * only the last one, and a frame drains every event before it draws, so a
     * small file that finished between two frames would never be seen to finish.
     * A frontend that follows its own transfers reads them here. */
    oca_xfer_state xfers[OCA_MODEL_XFERS];
    /* The last video message this client sent (REQ-162): its queue tag. */
    uint64_t media_posted_tag;

    /* When the net thread will next attempt a reconnect, as a monotonic
     * millisecond stamp (0 = not backing off). The error text carries the delay
     * once per backoff, which cannot tick; a frontend that wants a live
     * countdown needs the deadline itself. */
    uint64_t reconnect_at_ms;
    /* The wait is over and an attempt is under way, until it is answered. */
    bool     retrying;

    char     last_error[160];
    /* What the last error is about (event.h oca_client_err) and, for a refusal,
     * the daemon's OCW_ERR_* code: what a frontend decides by, never the text. */
    uint8_t  last_error_kind;
    uint16_t last_error_code;
    /* The last send the workspace's content check refused (DLP.md): its channel,
     * the text as written (heap; NULL unknown), and a counter that moves each
     * time, so a frontend puts the text back in that channel's composer once. */
    /* Adding people to a DM refused, since they have a conversation already:
     * which, and how many times, for the frontend to open it. */
    uint64_t dm_exists;
    uint32_t dm_exists_seq;
    /* The last channel asked for that was answered (OCA_EV_CHANNEL_MADE): its name,
     * its id, or 0 and the daemon's code, 0 when the connection went first; and how
     * many have been. */
    char     made_name[OCW_MAX_CHANNEL_NAME + 1];
    uint64_t made_channel;
    uint16_t made_code;
    uint32_t made_seq;
    uint64_t refused_channel, refused_thread;   /* the thread it replied in, or 0 */
    char    *refused_text;
    uint32_t refused_seq;
    /* A browser sign-in is waiting (AUTH.md §8.1): the URL to open, and a counter
     * that moves each time one starts, so a frontend opens each URL once. Empty
     * again once the sign-in ends either way. */
    /* The stored or reconnecting session was refused and the connection has given
     * up: a frontend opens this workspace's sign-in rather than leave an error line
     * over a dead workspace. Cleared by the next successful sign-in. */
    bool     signed_out;
    /* Started by its name (oca_client_start_named): its server is still being
     * looked for; then how that went (an oca_resolve_status, 0 when found) and
     * where it is. */
    bool     finding;
    uint8_t  find_status;
    char     host[256];
    int      port;
    char     signin_url[2048];
    uint32_t signin_seq;
    /* A device code waiting to be entered (AUTH.md §8.11): where, the code, the
     * daemon's fingerprint where a browser will warn about it ("" where an
     * authority vouches for it), when it runs out, and a count that moves with
     * each. Cleared by the sign-in, and by any error. */
    char     device_url[600];
    char     device_code[20];
    char     device_fp[65];
    uint64_t device_expires_ms;
    uint32_t device_seq;
    /* A certificate the person must judge (ARCH-10): its SHA-256 in hex, whether
     * it replaced one they trusted, and a count that moves each time one is
     * shown. oca_client_trust_cert accepts it. */
    char     cert_fp[65];
    uint8_t  cert_der[OCA_CERT_DER_MAX];   /* the certificate itself, to show; */
    size_t   cert_der_len;                /* 0 when it did not fit */
    bool     cert_changed;
    uint32_t cert_seq;
    /* Bumped every time an error arrives, even an identical one. A frontend that
     * notices only when the TEXT changes stays silent when you repeat a failing
     * action — the second attempt looks like it worked. */
    uint32_t error_seq;
    uint64_t moved_mid;      /* the message a MESSAGE_MOVED last named, and a count of them, so a */
    uint32_t moved_seq;      /*   frontend can tell its own move was done (REQ-053) */

    /* REQ-287: the last SEND that named people who are not in that channel.
     * `seq` bumps per occurrence for the same reason `error_seq` does — mention
     * the same absent colleague in two messages and the second must not be
     * swallowed as a duplicate of the first. */
    struct {
        uint64_t channel_id, message_id;
        uint64_t peers[9];
        uint16_t n_peers;
        uint8_t  can_add;      /* the sender may add people here */
        uint8_t  is_private;   /* adding discloses the channel's history */
        char     names[192];   /* comma-joined, ready to show */
        uint32_t seq;
        /* Everyone it could not reach, when more than the names listed (a
         * group, REQ-308): 0 until MENTION_UNRESOLVED_MORE says, which bumps
         * `total_seq` -- it arrives just after the notice it belongs to. */
        uint16_t total;
        uint32_t total_seq;
    } unresolved;

    /* Calls (REQ-150, REQ-301-305, CALLS.md §1). `calls` is Calls home's
     * running calls: every call this user is invited to, as CALL_STATE last
     * said, ended ones removed; the daemon sends them all again after a
     * reconnect. `call` is the one this client is in, while `in_call`, with
     * each participant's slot. `call_pending` is set while a start or join is
     * on its way. */
    oca_call_view calls[OCA_MAX_CALLS_LISTED];
    size_t       n_calls;
    uint8_t      call_max;              /* the daemon's cap on a call (REQ-305) */
    uint64_t     max_video_size;        /* the daemon's cap on a video message (REQ-164); 0 until WORKSPACE_INFO */
    /* Captions (REQ-306): what was said last in the call this client is in,
     * while it is transcribed, the oldest first. `at_ms` is when it came, on the
     * monotonic clock; how long it shows is the frontend's. */
    struct { uint64_t speaker, at_ms; char text[OCA_CAPTION_MAX]; } captions[OCA_CAPTIONS];
    uint8_t      n_captions;
    uint8_t      in_call;
    oca_call_view call;
    uint8_t      call_pending;          /* a start or join on its way */
    /* Getting back into this call (0 = not), after the
     * connection or the media path went (PROTOCOL.md §5.17); `call` still says
     * what it was. `call_back_seq` bumps when that succeeds, `call_lost_seq`
     * when it is given up -- each once, for a frontend to say so. */
    uint64_t     call_rejoining;
    uint32_t     call_back_seq, call_lost_seq;
    /* While getting back in: when the next try goes (oca_model_now_ms), 0 when
     * none is waiting on the backoff. `call_cam_seq` bumps when a rejoin turned
     * this device's camera back on, for the frontend to start it again. */
    uint64_t     call_rejoin_next_ms;
    uint32_t     call_cam_seq;
    /* The call history (CALLS.md §1): the pages fetched so far, newest first
     * (heap, `n_call_hist` of them); `call_hist_more` while older ones are
     * there to ask for (oca_client_call_history with the oldest's start). */
    oca_call_hist_view *call_hist;
    size_t             n_call_hist;
    uint8_t            call_hist_more, call_hist_loaded;
    /* The call page last fetched (heap, NULL none): its transcript's lines
     * gathered page by page as oca_client_call_detail asks from the next.
     * `call_page_seq` bumps per page and per delete. */
    oca_call_page_view *call_page;
    uint32_t           call_page_seq;
    /* Missed calls not yet seen (CALLS.md §2): calls this user was asked to,
     * neither joined nor declined, and over -- from CALL_STATE as they end, and
     * from history rows newer than `call_missed_seen_ms`. The sidebar marks
     * them; oca_client_calls_seen clears them. `call_joined` remembers the calls
     * this user has been in, so a call they took is not counted. */
    uint64_t           call_missed[OCA_MAX_CALLS_LISTED];
    size_t             n_call_missed;
    uint64_t           call_missed_seen_ms;
    uint64_t           call_joined[OCA_MAX_CALLS_LISTED];
    size_t             n_call_joined;
    /* The last refusal: an OCW_ERR_* code, `seq` bumping per occurrence, as the
     * error line's does. */
    uint16_t     call_error;
    uint32_t     call_error_seq;
    oca_call_notice call_notices[OCA_MAX_CALL_NOTICES];
    size_t       n_call_notices;
    /* Private DMs (PRIVATE-DM.md): each this device is in or invited to, with
     * what was said, in memory only. `pdm_seq` bumps on any change. */
    oca_pdm_view  pdms[OCA_PDM_VIEW_MAX];
    size_t       n_pdms;
    uint32_t     pdm_seq;
    /* An open that ended before it had an id (refused): with whom, and a count
     * a frontend watches to say so. */
    uint64_t     pdm_refused_peer;
    uint32_t     pdm_refused_seq;
    /* The admin console's bulk action: one per-member change sent at a time,
     * each waiting for its answer (USER_UPDATED, or an error), counted. */
    struct {
        uint8_t  op;            /* OCA_BULK_*; 0 none */
        uint8_t  role;          /* OCA_BULK_ROLE's */
        uint8_t  running, awaiting;
        uint64_t ids[512];
        uint16_t n, next, ok, failed;
        uint64_t awaiting_id;
        char     first_reason[160];
    } bulk;

    /* My email settings (REQ-367), as EMAIL_PREFS last said; `email_known` once
     * it has. */
    uint8_t         email_known;
    ocw_email_prefs email;

    /* Addresses email comes in at, as MAIL_ADDRESS_INFO last said: my own, and the
     * one of the channel last asked about. `known` once it was said. */
    struct oca_mail_address { uint8_t known, sources, on, policy; uint64_t channel_id; char address[300]; char *allow; } mail_mine, mail_channel;

    /* The daily recap (REQ-310), as RECAP last said: `recap_known` once it
     * has; else the defaults stand and nothing is chosen. */
    uint8_t      recap_known;
    uint16_t     recap_time;
    uint8_t      recap_days;
    uint8_t      recap_n;
    uint64_t     recap_ch[OCW_RECAP_MAX];

    /* My own file folders (REQ-143), in order, as the daemon last said; each
     * change brings them all again. folders_seq counts each arrival. */
    oca_file_folder file_folders[OCW_MAX_FOLDER_ROWS];   /* Starred and Recent first, once there are any */
    uint64_t *starred;                                   /* heap: the files in Starred */
    uint16_t  n_starred;
    uint16_t  n_file_folders;
    uint32_t  folders_seq;

    /* Who can see a file (REQ-143), the last one asked about: the
     * conversation it was posted in, its kind and name ("" for a DM), and how
     * many people are in it. file_access_id 0 until an answer has come. */
    /* Someone this person's invitation brought in has joined (INVITEE_JOINED):
     * who, and a count that moves with each, for the frontend's "say hello". */
    uint64_t  invitee_joined_user;
    uint32_t  invitee_joined_seq;

    /* The sections my sidebar could have, once asked for and answered. */
    ocw_sidebar_suggestions suggest;
    uint8_t   suggest_known;
    uint64_t  file_access_id, file_access_channel;
    uint8_t   file_access_kind;
    char      file_access_name[OCW_MAX_CHANNEL_NAME + 1];
    uint32_t  file_access_members;
} oca_model;

/* The bulk actions (oca_client_admin_bulk). */
enum { OCA_BULK_NONE = 0, OCA_BULK_ROLE, OCA_BULK_DEACTIVATE, OCA_BULK_REACTIVATE };

/* The private DM `id`, or NULL. */
oca_pdm_view *oca_model_pdm(oca_model *m, uint64_t id);
/* Forget a private DM that has ended: its messages are wiped. */
void oca_model_pdm_forget(oca_model *m, uint64_t id);

void oca_model_init(oca_model *m);
/* Is the file in my Starred (REQ-143)? */
int oca_model_file_starred(const oca_model *m, uint64_t attachment_id);
void oca_model_free(oca_model *m);

/* Fold one net event into the model. Takes ownership of `e->body` (moves it into
 * the model and clears it); the caller still frees the event struct itself. */
void oca_model_apply(oca_model *m, oca_ev *e);
/* The reminder this person has on a message (REQ-283), as the model holds it
 * -- on the loaded message or the Saved list -- or 0. */
uint64_t oca_model_reminder(const oca_model *m, uint64_t message_id);
/* Whether pasted text is long enough to offer as a snippet (REQ-226): more
 * than OCW_SNIPPET_PASTE_LINES lines or OCW_SNIPPET_PASTE_BYTES bytes. A paste
 * past OCW_SNIPPET_MAX_SIZE is not offered: it cannot be one. */
int oca_snippet_offer(const char *text, size_t len);

/* Find a channel by id, or NULL. */
oca_channel *oca_model_channel(oca_model *m, uint64_t channel_id);
/* Whether `ch` is a search channel: shown as its query's matches, and taking
 * no message (SEARCH-CHANNELS.md). */
int oca_model_is_search_channel(oca_model *m, uint64_t channel_id);

/* User groups (REQ-307-309). A group by id or by @handle (without case), or
 * NULL; whether a person is in it; and, for someone in the channel ONLY through
 * a group (oca_model_only_via_group), the first of its groups that has them --
 * 0 otherwise. */
const oca_group_view *oca_model_group(const oca_model *m, uint64_t group_id);
/* Is `user_id` in `channel_id` only through a group? Known for the channel whose
 * member list is loaded (CHANNEL_VIA_GROUP follows it); 0 for any other. */
int oca_model_only_via_group(const oca_model *m, uint64_t channel_id, uint64_t user_id);
const oca_group_view *oca_model_group_by_handle(const oca_model *m, const char *handle);
int      oca_model_in_group(const oca_group_view *g, uint64_t user_id);
uint64_t oca_model_via_group(const oca_model *m, uint64_t channel_id, uint64_t user_id);
/* `body` as it is shown: each id-form mention (<@U42>) as '@' and the roster's
 * name for the id, an id the roster lacks as written (oct_mention_display).
 * A malloc'd string, or NULL when nothing changed: show `body` as it is. */
char    *oca_model_mention_display(const oca_model *m, const char *body, size_t len);
/* Does `body` mention this user -- by their name, by their id in the id form
 * (<@U42>), or by a group they are in (REQ-308)? What a toast and a highlight
 * ask. */
int      oca_model_mentions_me(const oca_model *m, const char *body, size_t len);
/* The same, for a message whose send the daemon `broadcast_stored` a
 * broadcast mention row for or not (the message's own flag, REQ-221): a
 * broadcast (@here, @channel, @everyone) in `body` counts only when it did.
 * The daemon decides who may notify a channel of what size; a client knows
 * the size only of the channel whose member list it has loaded, so it does not
 * judge it again. */
int      oca_model_mentions_me_in(const oca_model *m, uint8_t broadcast_stored,
                                 const char *body, size_t len);

/* ---- the sidebar (6) --------------------------------------------------
 * Grouping, filtering, sorting and collapse are IDENTICAL in every frontend, so
 * they live here rather than being written twice (ARCH-74: the core holds the
 * logic, a frontend is view + input). A frontend asks for the rows and draws
 * them; it does not decide what belongs where.
 *
 * Two sections, matching Slack: Channels (public and private together, the
 * private ones marked) and Direct messages. A DM has no name on the wire — the
 * daemon stores NULL (kind='dm') — so a row carries a rendered `label` and a
 * frontend must never filter on `name`. */
/* Three sections now. STARRED is Slack's shape: pinned conversations lifted to the
 * top and REMOVED from their normal section, so a starred channel appears once. It
 * is last in the enum so the existing per-section arrays keep their indices — the
 * order on SCREEN is decided by the builder, not by this numbering. */
/* OCA_SB_PINNED: the workspace's pins (pinned_channels), first on screen,
 * for everyone; a person may close it but not remove it or unpin. */
/* PRIVATE: private channels in a section of their own, with the private_apart
 * option on; numbered after the others so no saved choice shifts. */
enum { OCA_SB_CHANNELS = 0, OCA_SB_DMS = 1, OCA_SB_STARRED = 2, OCA_SB_PINNED = 3, OCA_SB_PRIVATE = 4,
       OCA_SB_SECTIONS = 5 };
#define OCA_SB_STARRED_MAX 32u

/* User-defined sections (REQ-234's other half). A custom section is a NAME
 * plus a set of conversation ids, and a conversation in one is removed from
 * Channels/DMs so it still appears exactly once — the same rule Starred follows.
 * Starred wins over a custom section when a conversation is in both: two "lift it
 * out of its section" rules need a precedence and the explicit star is the one the
 * user set most recently by hand.
 *
 * Sections are numbered from OCA_SB_CUSTOM_BASE in a row's `section` field, which is
 * why the built-in per-section arrays above are indexed through the accessors
 * below rather than directly — a custom section's sort/filter/collapse live on the
 * section itself, so adding one cannot renumber anyone's saved preferences. */
#define OCA_SB_CUSTOM_MAX   8u
#define OCA_SB_CUSTOM_IDS   32u
#define OCA_SB_CUSTOM_BASE  16
#define OCA_SB_NAME_MAX     32
/* The workspace's sidebar folders (REQ-234), set by its operator and told on
 * WORKSPACE_SETTINGS as sidebar_folder_<n> = "Name:id,id": sections numbered
 * from OCA_SB_FOLDER_BASE in folder order, after the person's own sections. */
#define OCA_SB_FOLDER_BASE  24
#define OCA_SB_FOLDER_MAX   16u
#define OCA_SB_FOLDER_IDS   64u
/* The folder a section number is (0-based), or -1. */
int oca_sb_folder_index(int section);
/* The folders the workspace set, in order: each one's name, channel ids and
 * how many; their count. */
typedef struct { char name[OCA_SB_NAME_MAX + 1]; uint64_t ids[OCA_SB_FOLDER_IDS]; uint8_t n_ids; uint8_t number; } oca_sb_folder;
int oca_model_sidebar_folders(const oca_model *m, oca_sb_folder *out, int cap);
enum { OCA_SB_SORT_AZ = 0, OCA_SB_SORT_RECENT, OCA_SB_SORT_UNREAD };
enum { OCA_SB_FILTER_ALL = 0, OCA_SB_FILTER_UNREAD, OCA_SB_FILTER_ACTIVE };

typedef struct {
    uint8_t  sort[OCA_SB_SECTIONS];       /* OCA_SB_SORT_*   , per section */
    uint8_t  filter[OCA_SB_SECTIONS];     /* OCA_SB_FILTER_* , per section */
    uint8_t  collapsed[OCA_SB_SECTIONS];  /* 1 = show the header only */
    char     find[64];                   /* "Find a conversation" text, lowercased */
    /* Starred conversations (REQ-234). Ids rather than names: a channel can
     * be renamed and a DM has no name at all. Kept in the OPTIONS rather than the
     * model because it is a per-user display choice, exactly like sort and filter,
     * and the frontend owns persisting it. */
    uint64_t starred[OCA_SB_STARRED_MAX];
    uint8_t  n_starred;
    /* Custom sections, in the order they appear on screen (between Starred and
     * Channels). Ids, not names, for the same reason as `starred`. */
    struct {
        char     name[OCA_SB_NAME_MAX];
        uint64_t ids[OCA_SB_CUSTOM_IDS];
        uint8_t  n_ids;
        uint8_t  sort, filter, collapsed;
    } custom[OCA_SB_CUSTOM_MAX];
    uint8_t  n_custom;
    /* Unreads only: EVERY section shows just the conversations with something
     * unread, on top of its own filter — the sidebar collapsed to what wants
     * attention. Persisted with the rest. */
    uint8_t  unreads_only;
    /* Hide muted: muted conversations are left out, but the open one.
     * Private apart: private channels in a section of their own.
     * Mentions first: within each section, conversations with something unread
     * that is about you come first. All persisted with the rest. */
    uint8_t  hide_muted, private_apart, mentions_first;
    /* The conversation open right now, which unreads-only KEEPS even once it is
     * read: reading the channel you are in must not make it vanish from under
     * you. View state set by the frontend on each build; never persisted. */
    uint64_t keep_id;
    /* The workspace's folders a person has collapsed: bit n-1 for folder n.
     * A folder can be collapsed but not hidden. Persisted with the rest. */
    uint16_t folder_collapsed;
} oca_sidebar_opts;

/* Per-section sort / filter / collapse, for BOTH kinds of section. A frontend must
 * go through these rather than indexing o->sort[sec]: a custom section's number is
 * >= OCA_SB_CUSTOM_BASE and would run off the end of those arrays. */
uint8_t oca_sb_sort_of(const oca_sidebar_opts *o, int section);
uint8_t oca_sb_filter_of(const oca_sidebar_opts *o, int section);
uint8_t oca_sb_collapsed_of(const oca_sidebar_opts *o, int section);
void    oca_sb_set_sort(oca_sidebar_opts *o, int section, uint8_t v);
void    oca_sb_set_filter(oca_sidebar_opts *o, int section, uint8_t v);
void    oca_sb_set_collapsed(oca_sidebar_opts *o, int section, uint8_t v);
/* Is this a user-defined section, and which one? -1 when it is a built-in. */
int     oca_sb_custom_index(int section);

/* Create a section. Returns its index, or -1 when the list is full or the name is
 * empty. The name is SANITISED (the setting's separators are stripped) because it
 * round-trips through one flat string in client_settings. */
int  oca_sidebar_section_add(oca_sidebar_opts *o, const char *name);
void oca_sidebar_section_rename(oca_sidebar_opts *o, int idx, const char *name);
/* Delete a section. Its conversations return to Channels/DMs rather than
 * disappearing — a section is a view, not a container. */
void oca_sidebar_section_remove(oca_sidebar_opts *o, int idx);
/* Which custom section holds `channel_id`, or -1. */
int  oca_sidebar_section_of(const oca_sidebar_opts *o, uint64_t channel_id);
/* Put `channel_id` in section `idx`, or take it out of every section with idx < 0.
 * A conversation is in at most one section: assigning moves it. Returns 1 when
 * something changed; a full section refuses it, and it stays where it was. */
int  oca_sidebar_assign(oca_sidebar_opts *o, uint64_t channel_id, int idx);

/* Is `channel_id` starred? Shared so a frontend's menu and the builder cannot
 * disagree about it. */
int  oca_sidebar_is_starred(const oca_sidebar_opts *o, uint64_t channel_id);
/* Toggle. Returns 1 when the set changed (a full list refuses silently otherwise). */
int  oca_sidebar_toggle_star(oca_sidebar_opts *o, uint64_t channel_id);

typedef struct {
    uint8_t  is_header;      /* a section header row */
    uint8_t  section;        /* OCA_SB_CHANNELS / OCA_SB_DMS */
    uint64_t channel_id;     /* 0 on a header */
    char     label[96];      /* rendered: "general", or a DM peer's name */
    uint8_t  is_private;     /* draw a lock */
    uint8_t  is_search;      /* a search channel: draw a magnifier, and no unread badge */
    uint8_t  is_self;        /* the self-DM: render the name, then a dimmed "you" */
    uint64_t peer_id;        /* DM only: lets a frontend draw an avatar + presence
                              * instead of a bare "@" marker, as Slack does */
    uint8_t  joined;
    int      unread;
    int      section_total;  /* header rows: how many children (before collapse) */
} oca_sidebar_row;

/* Look one up by shortcode (no colons). Returns the attachment id, or 0. */
uint64_t oca_model_custom_emoji(const oca_model *m, const char *name);

/* Render a DM's title — the peer's name for a 1:1, the participants for a group
 * (REQ-056). Exposed because a frontend needs the same string in its header as the
 * sidebar shows, and two renderers would eventually disagree about who is in a
 * conversation. */
void oca_model_dm_title(const oca_model *m, const oca_channel *c, char *out, size_t cap);

/* Build the sidebar. Returns the row count written to `out` (capped by `cap`).
 * Headers are emitted even when a section is empty or collapsed, so the user can
 * always expand it again. */
size_t oca_model_sidebar(const oca_model *m, const oca_sidebar_opts *o,
                        oca_sidebar_row *out, size_t cap);

/* Default options: both sections open, A-Z, unfiltered. */
void oca_sidebar_opts_defaults(oca_sidebar_opts *o);

/* The options in the daemon's client_settings bucket, so the choice survives a
 * restart without the client storing anything (ARCH-88), as OCA_SB_KEYS
 * settings, each within OCW_SETTING_VALUE_MAX at every limit above whatever the
 * ids: the options themselves, "c:s,f,x;d:s,f,x" and what follows, with the
 * custom sections' names; then the starred ids; then each custom section's, in
 * order. oca_client_save_sidebar writes them, oca_sidebar_opts_load reads them. */
#define OCA_SB_KEYS (2 + (int)OCA_SB_CUSTOM_MAX)
/* Setting `k`'s key: "sidebar", "sidebar.s", "sidebar.u1" to "sidebar.u8". */
const char *oca_sidebar_key(int k);
/* The options, without the ids; and the ids that setting `k` (from 1) holds. */
void oca_sidebar_opts_encode(const oca_sidebar_opts *o, char *out, size_t cap);
void oca_sidebar_ids_encode(const oca_sidebar_opts *o, int k, char *out, size_t cap);
/* 1 when the ids are in settings of their own, for oca_sidebar_ids_parse; 0 for
 * a value from before they were, which held them itself, as `s` was read. */
int  oca_sidebar_opts_parse(oca_sidebar_opts *o, const char *s);
void oca_sidebar_ids_parse(oca_sidebar_opts *o, int k, const char *s);
/* All of it, from the settings `m` has. Nothing changes when there are none. */
void oca_sidebar_opts_load(oca_sidebar_opts *o, const oca_model *m);

/* The graphical client's rail, as a person arranges it: its views in their
 * order, each shown or hidden. Views are named by stable short names the
 * frontend gives (`home`, `dms`, `activity`, ...), never by position, so a
 * later build that reorders its table reorders nobody's rail. `home` is always
 * first and shown: it is where the client opens. */
#define OCA_RAIL_MAX   16
#define OCA_RAIL_NAME  16
typedef struct { char name[OCA_RAIL_NAME]; uint8_t shown; } oca_rail_view;
typedef struct { oca_rail_view v[OCA_RAIL_MAX]; uint8_t n; } oca_rail_opts;
/* The frontend's views in its own order, all shown. */
void oca_rail_opts_default(oca_rail_opts *o, const char *const *known, size_t n_known);
/* As one setting value: the names in order, comma-separated, a hidden one
 * after a '-' ("home,dms,-files,later"). */
void oca_rail_opts_encode(const oca_rail_opts *o, char *out, size_t cap);
/* Back from that value, forgiving across builds: a name this build does not
 * know is dropped, a known view the value does not name is added at the end,
 * shown, `home` is put first and shown whatever the value says, and an empty,
 * NULL or malformed value gives the default. */
void oca_rail_opts_parse(oca_rail_opts *o, const char *s, const char *const *known, size_t n_known);

/* A person's own channel colours: a dot before a channel's name, to tell
 * channels apart. Personal and synced, each client type in its own settings
 * bucket under the key `colors`; nobody else sees them. A colour is an index,
 * 1 to OCA_CHAN_COLOR_COUNT, into the frontend's palette; 0 is none. */
#define OCA_CHAN_COLORS_MAX   64
#define OCA_CHAN_COLOR_COUNT  8
typedef struct { uint64_t channel_id; uint8_t color; } oca_chan_color;
typedef struct { oca_chan_color v[OCA_CHAN_COLORS_MAX]; uint8_t n; } oca_chan_colors;
enum {
    OCA_CHAN_COLOR_OK = 0,
    OCA_CHAN_COLOR_FULL,       /* a 65th channel */
    OCA_CHAN_COLOR_TOO_LONG,   /* the value would not fit OCW_SETTING_VALUE_MAX */
    OCA_CHAN_COLOR_BAD         /* no such colour, or no channel */
};
uint8_t oca_chan_color_of(const oca_chan_colors *c, uint64_t channel_id);
/* Set a channel's colour (0 clears it). Refused with OCA_CHAN_COLOR_FULL,
 * _TOO_LONG or _BAD, and then the map is unchanged. */
int     oca_chan_color_set(oca_chan_colors *c, uint64_t channel_id, uint8_t color);
/* The map as one setting value, grouped by colour: the colour once, then its
 * channels ("1:12,45,301;2:7,88"). Returns the length the whole value needs;
 * it is written only when that fits `cap`, and `out` is "" otherwise. */
size_t  oca_chan_colors_encode(const oca_chan_colors *c, char *out, size_t cap);
/* Back from that value: a malformed group or id is skipped and the rest kept;
 * NULL or empty is an empty map. */
void    oca_chan_colors_parse(oca_chan_colors *c, const char *s);
/* A conversation's badge, two tiers as every chat client draws it: a COUNT of
 * what is about you -- mentions, keywords, priority people, and in a direct
 * message every message, since all of it is to you -- and a DOT for any other
 * unread. Muted shows neither. */
void oca_model_badge(const oca_model *m, const oca_channel *c, int *count, int *dot);

/* Clear a channel's unread count and advance its read marker to high_water. */
void oca_model_mark_read(oca_model *m, uint64_t channel_id);
/* A preferred audio device (a hash of its id; 0 for none), the devices present
 * (their hashes) and the one selected: whether to ask (the card a frontend shows). */
enum { OCA_APREF_NONE = 0, OCA_APREF_OK, OCA_APREF_ABSENT, OCA_APREF_NOT_SELECTED };
int oca_audio_pref_check(uint32_t pref, const uint32_t *present, int n, uint32_t selected);

/* "Leave what I haven't seen unread": the read position from the message ids
 * wholly on screen -- the highest of them when it is past `current`, else
 * `current`. Never back. */
uint64_t oca_read_upto(const uint64_t *visible, size_t n, uint64_t current);

/* The automatic "In a call" status: what to do as this client joins (`joined`
 * 1) or leaves (0) a call, given the person's own status now, whether they
 * want it (`setting_on`), and whether this client set the one showing
 * (`auto_set`). OCA_AUTO_STATUS_SET: set 📞 "In a call"; _CLEAR: clear it;
 * _NONE: leave the status alone. */
enum { OCA_AUTO_STATUS_NONE = 0, OCA_AUTO_STATUS_SET, OCA_AUTO_STATUS_CLEAR };
#define OCA_AUTO_STATUS_EMOJI "\xF0\x9F\x93\x9E"
#define OCA_AUTO_STATUS_TEXT  "In a call"
int oca_auto_status_call(int joined, const char *own_emoji, const char *own_text, int setting_on, int auto_set);

/* Away when idle: what this connection's presence should become, given how
 * long the machine has had no input, the person's setting in minutes (0: off),
 * whether they set away by hand, and whether the away showing is this one's.
 * OCA_IDLE_AWAY: set away; OCA_IDLE_ONLINE: back online; OCA_IDLE_NONE: as is. */
enum { OCA_IDLE_NONE = 0, OCA_IDLE_AWAY, OCA_IDLE_ONLINE };
int oca_idle_presence(uint64_t idle_ms, unsigned setting_min, int manual_away, int auto_away);
/* Minutes from a local time (`now_hour`:`now_min`) to `hh`:`mm`: later today, or
 * tomorrow when that has passed or `force_tomorrow` is set. "Until tomorrow"
 * in the pause and mute menus is (9, 0, force_tomorrow 1): 09:00 the next day.
 * Pure, so both clients' menus answer the same. */
uint32_t oca_minutes_until_local(int now_hour, int now_min, int hh, int mm, int force_tomorrow);
/* Put this user's read position in a channel at `message_id`, backwards included
 * (mark unread, REQ-235), and recount its unread badge from the loaded messages. */
void oca_model_set_read_marker(oca_model *m, uint64_t channel_id, uint64_t message_id);

/* Begin/end viewing a thread. open clears any previously-loaded replies. */
void oca_model_open_thread(oca_model *m, uint64_t channel_id, uint64_t parent_id);
void oca_model_close_thread(oca_model *m);

/* Begin a search (clears prior hits, records the query) / close the search view. */
void oca_model_search_begin(oca_model *m, const char *query);
/* The same, limited to one conversation (`scope`, 0 for none). A typed `in:`
 * in the query wins: the scope is then 0, so `in:` keeps its meaning by name. */
void oca_model_search_begin_scoped(oca_model *m, const char *query, uint64_t scope);

/* What a graphical client's one search field searches, and what it says, in a
 * view (REQ-080): in a channel, "Search #name", messages scoped to it by id; in
 * a DM or group DM, "Search <its names>", scoped the same way; in an
 * end-to-end DM, which the server cannot search, "Search messages" with no
 * scope; in Files, "Search files"; in People, "Search people"; anywhere else,
 * "Search messages", unscoped. `view` is OCA_SV_*; `conv` the open conversation
 * in OCA_SV_CONVERSATION. */
enum { OCA_SV_CONVERSATION = 0, OCA_SV_FILES, OCA_SV_PEOPLE, OCA_SV_OTHER };
enum { OCA_ST_MESSAGES = 0, OCA_ST_FILES, OCA_ST_PEOPLE };
typedef struct { uint8_t kind; uint64_t scope; char placeholder[160]; } oca_search_target;
void oca_model_search_target(const oca_model *m, int view, uint64_t conv, oca_search_target *out);
void oca_model_close_search(oca_model *m);

/* Begin a "who reacted" inspection (clears prior reactors, records the message)
 * / close the overlay. */
void oca_model_reactlist_begin(oca_model *m, uint64_t message_id);
void oca_model_close_reactlist(oca_model *m);

/* Begin / end a pins inspection for a channel (REQ-230). Begin clears any prior
 * list and marks it loading, so a frontend can tell "no pins yet" from "empty". */
void oca_model_pinlist_begin(oca_model *m, uint64_t channel_id);
void oca_model_close_pinlist(oca_model *m);

/* Begin / end a summary (REQ-310). Begin forgets any open one and waits for
 * the answer to request `req_id`. */
void oca_model_summary_begin(oca_model *m, uint64_t channel_id, uint8_t scope, uint64_t start_ms,
                            uint64_t end_ms, uint32_t req_id);
void oca_model_close_summary(oca_model *m);

/* A channel's own member roster (REQ-031) and shared files (REQ-143). */
void oca_model_chanmem_begin(oca_model *m, uint64_t channel_id);
void oca_model_filelist_begin(oca_model *m, uint64_t channel_id);
/* May this person post in `channel_id`? Everywhere they may, but in a channel
 * kept to its managers and admins (post_policy), where they must be one: an
 * owner or an admin of the workspace, or a manager of the channel. */
int oca_model_may_post(const oca_model *m, uint64_t channel_id);
void oca_model_close_filelist(oca_model *m);
/* A files list asked for: which list (1 search's) and the channel (0 every one). */
void oca_model_files_asked(oca_model *m, int search, uint64_t channel_id);
/* Search's Channels and People: indexes into m->channels and m->users that
 * match `q` (ignoring case), most `cap`. A channel the person is in or may
 * join (public), by name or topic; a person not deactivated, by name, display
 * name or title. Returns how many. */
size_t oca_model_search_channels(const oca_model *m, const char *q, size_t *out, size_t cap);
size_t oca_model_search_people(const oca_model *m, const char *q, size_t *out, size_t cap);

/* Has `user_id` agreed to the proposal waiting in `channel_id`? */
int oca_model_dmconv_agreed(const oca_model *m, uint64_t channel_id, uint64_t user_id);

/* Saved items / activity (REQ-231/139). */
void oca_model_saved_begin(oca_model *m);
void oca_model_close_saved(oca_model *m);
void oca_model_activity_begin(oca_model *m);
void oca_model_close_activity(oca_model *m);

/* Begin listing a channel's incoming webhooks (clears prior entries + the
 * shown-once token, records the channel) / close the overlay. */
void oca_model_weblist_begin(oca_model *m, uint64_t channel_id);
void oca_model_close_weblist(oca_model *m);
void oca_model_invites_begin(oca_model *m);
void oca_model_close_invites(oca_model *m);
void oca_model_sessions_begin(oca_model *m);
void oca_model_close_sessions(oca_model *m);

/* A synced setting's value by key, or NULL if the bucket has no such key. Valid
 * until the next CLIENT_SETTINGS frame folds in. */
const char *oca_model_setting(const oca_model *m, const char *key);
/* The same, as the model has it until the next snapshot; empty removes it. */
void oca_model_setting_put(oca_model *m, const char *key, const char *value);

/* Channels to offer to tidy up: joined channels (no DM or group DM), not
 * archived, that I could leave, last opened more than OCA_TIDY_AGE_MS before
 * `now_ms`; their ids into `out`, oldest visit first. How many there are. */
#define OCA_TIDY_AGE_MS    (30ull * 24 * 3600 * 1000)
#define OCA_TIDY_SNOOZE_MS (30ull * 24 * 3600 * 1000)
#define OCA_TIDY_SNOOZE_KEY "tidy.snooze_until"
size_t oca_model_tidy_candidates(const oca_model *m, uint64_t now_ms, uint64_t *out, size_t cap);

/* Make this model's linkifiers the ones rich text applies (oct_rt_scan): a
 * frontend calls it before it draws a workspace's messages. */
void oca_model_use_linkifiers(const oca_model *m);
/* The draft for a conversation, or NULL. `thread_root` is 0 for the channel. */
const char *oca_model_draft(const oca_model *m, uint64_t channel_id, uint64_t thread_root);
/* The conversation's named drafts (REQ-223), newest first: up to `cap` of
 * them into `out` (pointers into the model, good until it next changes).
 * Returns how many there are. */
size_t oca_model_named_drafts(const oca_model *m, uint64_t channel_id, const oca_draft_view **out, size_t cap);
/* Does this channel hold any draft? (the sidebar marker) */
int         oca_model_has_draft(const oca_model *m, uint64_t channel_id);
/* A full LIST is starting: bump the generation so oc_model_drafts_end can drop
 * whatever the server did not mention this time. */
void        oca_model_drafts_begin(oca_model *m);
/* Apply a draft this client just wrote. The daemon does not echo a draft to the
 * connection that wrote it (ARCH-101 — echoing it back is how a client ends up
 * overwriting the composer someone is still typing in), so without this our own
 * drafts would be invisible to our own sidebar until the next connect. */
/* Who an unaddressed draft (channel 0) was addressed to: a comma-separated user
 * id list, or NULL. The pane restores its chips from this. */
const char *oca_model_draft_recipients(const oca_model *m);
void        oca_model_draft_local(oca_model *m, uint64_t channel_id,
                                 uint64_t thread_root, const char *body);
/* The same, for the unaddressed draft: body and recipients together. */
void        oca_model_draft_local_to(oca_model *m, const char *recipients, const char *body);
size_t      oca_model_scheduled_failed(const oca_model *m);

/* Seen-by (REQ-090): fill `out` with up to `cap` user ids who have read
 * `channel_id` up to at least `message_id`, excluding `exclude` (typically self).
 * Returns the count. */
size_t oca_model_seen_by(const oca_model *m, uint64_t channel_id, uint64_t message_id,
                        uint64_t exclude, uint64_t *out, size_t cap);

/* Open/close the notification-prefs overlay (frontend view state). */
void oca_model_set_prefs_open(oca_model *m, int open);
/* Milliseconds until the next reconnect attempt, 0 when not backing off. Pass
 * the frontend's current monotonic clock — the core does not own a clock. */
uint64_t oca_model_reconnect_in(const oca_model *m, uint64_t now_ms);

/* The clock the core stamps that deadline with. A frontend must read the time
 * from HERE rather than its own source, or the two disagree and the countdown
 * jumps. */
uint64_t oca_model_now_ms(void);

/* Take the last fetched attachment's bytes, transferring ownership to
 * the caller, which must free() them. Returns NULL when nothing is waiting. */
uint8_t *oca_model_take_attachment(oca_model *m, uint64_t *attachment_id, size_t *len);
/* The same, with the preview rung the bytes were asked for at (ARCH-137;
 * oca_client_fetch_image): 0 for a fetch of the original. */
uint8_t *oca_model_take_image(oca_model *m, uint64_t *attachment_id, size_t *len, uint8_t *rung);
/* A PDF's page among them: at OCW_PREVIEW_RUNG_PAGE_WIRE the id has the page in it. */
#define OCA_PAGE_ID(id, page) ((uint64_t)(id) | (uint64_t)(page) << 40)
/* A fetch that ended with nothing to show, its id and rung as oca_model_take_image
 * gives them: 1, once for each; else 0. Every fetch is answered here or there. */
int oca_model_take_missing(oca_model *m, uint64_t *id, uint8_t *rung);
/* How many pages it has: 0 until a page of it has come. */
uint32_t oca_model_pdf_pages(const oca_model *m, uint64_t attachment_id);

/* Whether `user_id` is an agent (USER_LIST's OCW_USER_AGENT). */
int oca_model_user_is_agent(const oca_model *m, uint64_t user_id);
/* The newest message only this person sees in `channel_id` (EPHEMERAL), or
 * NULL; and one put away by its id. */
const oca_ephemeral *oca_model_ephemeral(const oca_model *m, uint64_t channel_id);
/* The modal on top, or NULL; app `bot`'s Home tab as last shown, or NULL. */
const oca_appview *oca_model_modal(const oca_model *m);
const oca_appview *oca_model_home(const oca_model *m, uint64_t bot);
/* A modal's input `value` for block `block`, element `el`, added to the
 * values `*acc` (heap, NULL to begin) oca_client_view_submit sends. 0 or -1. */
int oca_views_value_add(char **acc, unsigned block, int el, const char *value);
/* A people, channel or conversation picker's answer, as typed: names
 * separated by commas (one for a single picker), "@" and "#" optional, each
 * a person's or a conversation's name here, case not minded -- as the ids
 * the daemon takes ("U12", "C5", "D7"), one a line, in `out`. A DM is named
 * by the person in it. `el_type` an OCT_EL_*. 0, or -1 with the name not
 * found (or several typed for a single picker) in `err`. */
int oca_views_pick(const oca_model *m, int el_type, int multi, const char *typed, char *out, size_t cap, char *err, size_t ecap);
void oca_model_ephemeral_dismiss(oca_model *m, uint64_t id);
/* 1 when `user_id` is an app's bot (OCW_USER_BOT). */
int oca_model_user_is_bot(const oca_model *m, uint64_t user_id);
/* The app command the start of `text` names in `channel_id`, "/name" by its
 * alias or "/app/name": it, or NULL -- also when the list for that
 * conversation has not come, so text that only looks like one is sent as
 * written. */
const oca_app_cmd *oca_model_command_match(const oca_model *m, uint64_t channel_id, const char *text);
/* The token just minted, copied to `out` (with its agent, id and scopes when
 * asked) and forgotten: it is shown once. 1 when there was one, else 0. */
/* A new outgoing webhook's secret, once: 1 with it in `out` (and the webhook's
 * id), the model's copy wiped; 0 when there is none. */
int oca_model_take_outwh_secret(oca_model *m, char *out, size_t cap, uint64_t *webhook_id);
/* An install's secrets, shown once: copied out (each `cap` bytes; "" where it
 * has none; `client` an external app's OAuth client secret) and wiped from
 * the model. 1 when there were some, else 0. */
int oca_model_take_app_secrets(oca_model *m, char *bot, char *app_level, char *signing, char *client, size_t cap,
                               uint64_t *install_id);
/* The answer to options request `req`, once: 1 with the options' JSON in
 * `*json` (heap, the caller's; NULL when none) and why none in `why`; 0 when
 * it has not come. */
int oca_model_take_app_options(oca_model *m, uint32_t req, char **json, char *why, size_t cap);
/* An inbound webhook address just made, once: 1 with it, 0 when none waits. */
int oca_model_take_app_hook(oca_model *m, char *url, size_t cap, uint64_t *install_id);
/* Why the last upload, approval or key was refused: copied out and cleared.
 * 1 when there was a refusal, else 0. */
int oca_model_take_app_refusal(oca_model *m, char *out, size_t cap);
void oca_model_clear_app_code(oca_model *m);
/* A manifest's `len` bytes in words, for an owner or admin deciding: what it
 * is, what it may do (each scope's description), the hosts it reaches, the
 * secrets it keeps, its commands, shortcuts, events and schedules; one item a
 * line, into `out`. 1 for an in-workspace app, 0 for an external one, -1 when
 * it is not a manifest (its reason in `out`). */
int oca_app_describe(const char *js, size_t len, char *out, size_t cap);
/* The release notes asked for with oca_client_get_release_notes, once they
 * came: an OCA_RN_* result with `out` (an oca_releasenotes) filled, or -1 while
 * they have not. Taken once. */
int oca_model_take_release_notes(oca_model *m, void *out);
int oca_model_take_agent_token(oca_model *m, char *out, size_t cap, uint64_t *agent_id, uint64_t *token_id,
                              char *scopes, size_t scopes_cap);

/* What a message says in a one-line summary — a sidebar row, a toast, the
 * activity feed: its text, or for a message that is only a file, what the file
 * is ("🎥 Video message (1:05)" for a video message, REQ-165). */
/* One line for a message as a person reads it: "<name> <text>" for an action
 * (REQ-058, ARCH-115), else the text. `name` overrides the roster name (a
 * webhook's label); NULL or "" looks `author_id` up. Every surface that shows an
 * excerpt, a toast or a screen-reader string goes through this, so an action
 * reads the same everywhere. */
void oca_model_line(const oca_model *m, uint64_t author_id, const char *name, int action,
                   const char *text, char *out, size_t cap);
void oca_model_msg_preview(const oca_model *m, const oca_msg *msg, char *out, size_t cap);
/* "m:ss" for a duration in milliseconds (h:mm:ss past an hour). */
void oca_model_format_duration(uint32_t ms, char *out, size_t cap);
/* A workspace setting by key ("default_channels"), as the daemon told it,
 * into `out`; returns 1, or 0 (and "") when the daemon did not tell it. */
int oca_model_workspace_setting(const oca_model *m, const char *key, char *out, size_t cap);
/* Is `channel_id` in the person's daily recap (REQ-310)? */
int oca_model_recap_has(const oca_model *m, uint64_t channel_id);


/* The channel name prefixes a client suggests (`channel_prefixes`,
 * "prefix:description,..."): at most OCA_CHANNEL_PREFIX_MAX, in order. A pair
 * with no prefix, or a prefix over 20 characters, is skipped. Returns how many. */
#define OCA_CHANNEL_PREFIX_MAX 8
typedef struct { char prefix[24]; char desc[96]; } oca_channel_prefix;
int oca_channel_prefixes_parse(const char *s, oca_channel_prefix *out, int max);
/* Whether the workspace lets people connect their own AI clients
 * (OPENCHIME_MCP_CONNECTIONS, read-only): on unless it says off. */
int oca_model_connections_on(const oca_model *m);
/* Whether this person may add a custom emoji (REQ-072): the workspace's
 * `custom_emoji_add`, everyone by default, or only owners and admins. */
int oca_model_may_add_emoji(const oca_model *m);
/* Whether an author may still edit (`edit`) or delete their own message sent
 * at `sent_ms` (REQ-051/052): the workspace's `edit_window` or `delete_window`,
 * unset for always, `never`, or seconds after sending. The daemon decides;
 * this only keeps the action off the menu once it would be refused. */
int oca_model_may_change_own(const oca_model *m, uint64_t sent_ms, int edit, uint64_t now_ms);
/* What a broadcast mention in `body` (@here, @channel, @everyone) will do in
 * `channel_id` -- a channel, a DM or a group DM -- under the workspace's
 * `broadcast_mentions` and `broadcast_large` (REQ-221): -1 there is none; 0
 * it will notify nobody, from this person in a channel this large, or in an
 * encrypted DM, whose body the daemon cannot read; 1 it will notify; 2 it will
 * notify a channel the workspace calls large, which the composer confirms;
 * 3 the answer is the channel's size and its member list is not loaded (or
 * is still loading): the composer asks for it (oca_client_list_members) and
 * asks again once it is in. `token` gets the mention as written, `members`
 * the channel's size when its list is loaded, else 0 -- and 0 when the list
 * is at its cap (OCW_MAX_MEMBER_LIST), where the channel may be larger and the
 * composer names no number. The daemon decides; this is the warning. */
int oca_model_broadcast_will_notify(const oca_model *m, uint64_t channel_id, const char *body,
                                   char *token, size_t tcap, size_t *members);
/* Whom the confirmation says a broadcast notifies, from that `members`:
 * "N people", or "everyone here" when the number is not known -- the list
 * at its cap, where a number would be the cap's and not the channel's. */
void oca_model_broadcast_whom(size_t members, char *out, size_t cap);
/* What a send of `body` to `channel_id` does about its broadcast mention
 * (REQ-221), from oca_model_broadcast_will_notify's answer, and what it says:
 * one judgement for every path that sends text -- the composer, sending it
 * later, a new message (into a channel, a DM or a group DM, the one it opens
 * included), a poll's question, a reply from a notification -- so none of
 * them says it differently or skips it. An edit notifies nobody and is not
 * asked. */
enum {
    OCA_BC_SEND    = 0,   /* no broadcast, or one that notifies: send */
    OCA_BC_NOTE    = 1,   /* it will notify nobody: say `note`, and send */
    OCA_BC_CONFIRM = 2,   /* it will notify a large channel: ask (`title`, `why`) first */
    OCA_BC_LOAD    = 3    /* the channel's own member list is not loaded (another
                            channel's, or still loading): ask for it
                            (oca_client_list_members), say `note`, and judge
                            again once it is in */
};
typedef struct {
    int  act;          /* OCA_BC_* */
    char token[16];    /* the mention as written: "@here", "@channel", "@everyone" */
    char whom[48];     /* CONFIRM: oca_model_broadcast_whom's "N people" or "everyone here" */
    char note[96];     /* NOTE and LOAD: what the sender is told */
    char title[64];    /* CONFIRM: the question */
    char why[96];      /* CONFIRM: the line under it */
} oca_bc_check;
void oca_model_broadcast_check(const oca_model *m, uint64_t channel_id, const char *body,
                              oca_bc_check *out);
/* Whether the workspace has default quiet hours (`default_quiet_hours`, REQ-136)
 * a person may return to. */
int oca_model_has_default_quiet_hours(const oca_model *m);
/* Whether the workspace has read receipts on (`read_receipts`, REQ-090): off,
 * nobody's position reaches anyone and no seen-by is drawn. */
int oca_model_receipts_on(const oca_model *m);
/* Time tokens (MARKDOWN.md §1c) as this reader sees them: in this device's own
 * zone at that moment, on the clock the frontend set (12- or 24-hour).
 * oca_model_clock fills a richtext clock for moment `at_ms`; oca_model_time_text
 * writes `at_ms` in form OCT_RT_TIME_SHORT or OCT_RT_TIME_FULL. */
struct oct_rt_clock;
void   oca_model_set_clock12(oca_model *m, int on);
void   oca_model_clock(const oca_model *m, int64_t at_ms, struct oct_rt_clock *out);
size_t oca_model_time_text(const oca_model *m, int64_t at_ms, int form, char *out, size_t cap);

/* A user's presence (OCW_PRESENCE_OFFLINE if unknown). */
uint8_t oca_model_presence_of(const oca_model *m, uint64_t user_id);
/* The thread list (REQ-062). `oca_model_threads_begin` bumps the sync generation;
 * the terminator sweeps anything the server did not mention. */
void oca_model_threads_begin(oca_model *m);
/* Total unread replies across every thread — the badge on the Threads row. */
uint32_t oca_model_thread_unread(const oca_model *m);
/* Whether a user is not to be disturbed right now (REQ-122). The fact only: the
 * server never sends anyone else's end time. */
int oca_model_dnd_of(const oca_model *m, uint64_t user_id);
/* Are MY notifications paused, and until when (0 = no) — my own end time is the
 * one this client is allowed to know. */
int oca_model_snoozed(const oca_model *m);
/* Does `body` hit one of MY keywords (REQ-135)? The client's half of ARCH-103:
 * the same scanner the daemon notified with, so a highlight and a notification
 * can never disagree. */
int oca_model_keyword_hit(const oca_model *m, const char *body, size_t len,
                         size_t *span_start, size_t *span_len);
/* Is `user_id` one of my priority people? */
int oca_model_is_priority(const oca_model *m, uint64_t user_id);
/* Have I muted `user_id`? */
int oca_model_is_muted_user(const oca_model *m, uint64_t user_id);
/* Is this conversation left out of my search? (REQ-081) */
int oca_model_search_excluded(const oca_model *m, uint64_t channel_id);
/* Do I block `user_id`? */
int oca_model_is_blocked(const oca_model *m, uint64_t user_id);

/* Which of a channel's NEW messages should interrupt me, if any?
 *
 * The client half of the one notify decision (ARCH-89, ARCH-103). It walks
 * every message newer than `since_id` — the channel's previous high-water mark
 * — computes each one's inputs with the scanners the daemon resolved with
 * (REQ-221), and asks oct_notify_decide, the same function the daemon's push
 * query asks. Returns the NEWEST message that notifies, or NULL if none does.
 *
 * It walks the batch rather than sampling the newest message because this runs
 * on a timer: everything that arrived between two ticks is present at once, so
 * a mention followed by an ordinary message would otherwise go unannounced, and
 * the toast would name whoever spoke last rather than whoever needed you.
 * Deleted messages are skipped — the tombstone stays in the model for the
 * reader, but there is no body to preview and nothing left to interrupt for —
 * and so are your own.
 *
 * `mentioned`, `keyword_hit` and `vip` (each optional) come back as the OR
 * across every message that notified, not just the returned one: they drive the
 * sound and the taskbar flash, which ask "did any of this name me?".
 *
 * `quiet` and `paused` are the caller's, because they belong to the WORKSPACE
 * rather than the channel and a client may hold several at once. */
const oca_msg *oca_model_notify_scan(const oca_model *m, const oca_channel *c,
                                   uint64_t since_id, int quiet, int paused,
                                   int *mentioned, int *keyword_hit, int *vip);

/* A conversation's notification mark, `since_id`, raised past every loaded
 * message whose server time is at or before `listed_at`: the newest time the
 * channel list reported when the conversation was first seen. History comes
 * as messages do, so what the list had counted and loads after is not news. */
uint64_t oca_model_notify_mark(const oca_channel *c, uint64_t since_id, uint64_t listed_at);

/* The same question for THREAD REPLIES, which oca_model_notify_scan structurally
 * cannot answer: it walks a channel's scroll, and a reply is deliberately not in
 * one (REQ-060), so it never sees a reply and passes 0 for the evaluator's
 * thread_reply input.
 *
 * A sibling rather than a parameter, because the two gather from different
 * places — a scroll the client keeps, and a queue of replies it was TOLD about
 * (ARCH-104), since it cannot derive its own participation. Both then ask
 * oct_notify_decide, which stays the only thing that decides.
 *
 * DRAINS the queue — every pending notice is considered exactly once, whether or
 * not it notifies — and writes those that do into `out`, newest last, returning
 * how many were written. Notices past `max` are dropped rather than left behind,
 * so a caller with a small buffer cannot make the queue grow.
 *
 * `quiet` and `paused` are the caller's, as they are for the scan: they belong
 * to the workspace rather than the channel. */
size_t oca_model_thread_notify_take(oca_model *m, int quiet, int paused,
                                   oca_thread_notice *out, size_t max);

/* Which message does "react to the newest message" act on?
 *
 * The conversation's newest message that can take a reaction: it walks the
 * channel's scroll from the newest and returns the first that is not
 * tombstoned (REQ-052: nothing left to react to), is an ordinary message
 * rather than a call event (OCW_MSG_KIND_*: a line of history, not something
 * said, REQ-304), and has a `message_id` (a reaction names the message by it).
 * NULL when there is none, or no channel. Thread replies are not in the scroll
 * (REQ-060), so the answer is always the main transcript's. */
const oca_msg *oca_model_last_reactable(const oca_channel *c);

/* The latest notice for transfer `tag`, or NULL once it has aged out of the
 * table (the oldest go first, finished ones before any still running). */
const oca_xfer_state *oca_model_xfer(const oca_model *m, uint64_t tag);

/* How many more people DM `c` takes (REQ-056): 0 for one that is full,
 * encrypted, one's own notes or the workspace's, and for a channel. */
int oca_model_dm_room(const oca_model *m, const oca_channel *c);

/* Calls (REQ-301-305, CALLS.md §1). A running call this user is invited to,
 * by its id, or NULL; and the one started from conversation `channel_id`, or
 * NULL -- what that conversation's call button joins rather than starts. */
const oca_call_view *oca_model_call(const oca_model *m, uint64_t call_id);
/* The missed calls are seen: cleared, and none older than `seen_ms` counted
 * again (CALLS.md §2). */
void oca_model_calls_seen(oca_model *m, uint64_t seen_ms);
const oca_call_view *oca_model_call_from(const oca_model *m, uint64_t channel_id);
/* Is `user_id` invited to `v` and not yet in it? */
int oca_model_call_invited(const oca_call_view *v, uint64_t user_id);
/* Drain the invitations worth a toast: each is a mention of this user, so a
 * muted conversation, the schedule (`quiet`) and a pause (`paused`) silence it
 * and the level cannot (ARCH-103). Considered once, whatever the verdict. */
size_t oca_model_call_notify_take(oca_model *m, int quiet, int paused,
                                 oca_call_notice *out, size_t max);
/* The next summary notice not yet given to the frontend (for a toast): 1 and
 * *out, or 0. Each is given once, however often the daemon tells it. */
int oca_model_summary_notice_take(oca_model *m, oca_summary_notice *out);
/* A notice by id, or NULL. */
const oca_summary_notice *oca_model_summary_notice(const oca_model *m, uint64_t id);
/* Forget notice `id` (opened or dismissed). */
void oca_model_summary_notice_drop(oca_model *m, uint64_t id);
/* Record a presence value (used for our own presence, which the server does not
 * echo back to us). */
void oca_model_note_presence(oca_model *m, uint64_t user_id, uint8_t status);

/* Roster lookups: a user's display name ("" if unknown), or an id by name (0). */
const char *oca_model_user_name(const oca_model *m, uint64_t user_id);
/* Whether `user_id` is the workspace's own sender, not a person: its messages
 * are the workspace's, and it is offered nowhere a person is. */
int oca_model_is_workspace_sender(const oca_model *m, uint64_t user_id);

/* Activity's "From" (REQ-139): who caused an item. People are members who are
 * not agents (a webhook's post is its maker's); the workspace's own notices
 * are nobody's, shown only to Anyone. */
enum { OCA_ACT_FROM_ANYONE = 0, OCA_ACT_FROM_PEOPLE, OCA_ACT_FROM_AGENTS, OCA_ACT_FROM_COUNT };
int oca_model_activity_from(const oca_model *m, const oca_activity_view *a, int from);
/* `user_id`'s value for the workspace profile field `field_id`, as their last
 * PROFILE_INFO carried it; "" when they gave none or no card has been fetched. */
const char *oca_model_profile_value(const oca_model *m, uint64_t user_id, uint64_t field_id);
/* Is `user_id` out of office at `now_ms` (start <= now < end)? Their member
 * row, or NULL when they are not. */
const oca_member *oca_model_ooo_active(const oca_model *m, uint64_t user_id, uint64_t now_ms);
/* Who a message being written in `channel_id` would reach that is out of office
 * at `now_ms`: the other person of a DM, or anyone `draft` mentions by name or
 * id (not @here and the like, and never me). The first such person, or NULL;
 * a composer says so before sending. */
const oca_member *oca_model_ooo_for_compose(const oca_model *m, uint64_t channel_id,
                                          const char *draft, uint64_t now_ms);
/* "Out of office until <date>" for `mem`, the date in the reader's local
 * time ("until 3 Dec"; with the year when it is not this one). */
void oca_model_ooo_label(const oca_member *mem, char *out, size_t cap);
/* 1 when the user has been removed from the workspace (REQ-033): shown as
 * deactivated, their avatar dimmed. */
int         oca_model_user_disabled(const oca_model *m, uint64_t user_id);
uint64_t    oca_model_user_id(const oca_model *m, const char *name);

/* Invitations (REQ-033). Whether the workspace offers a local account source
 * (a bearer-token invite can be redeemed) and a browser source (an invite bound
 * to an address can). Both answer 1 before any connection has said. */
int oca_model_offers_local(const oca_model *m);
int oca_model_offers_browser(const oca_model *m);
/* A sign-in source's id as the provider it names, for people: "google" is
 * "Google", "microsoft" is "Microsoft" (any case). NULL for any other id --
 * the relay's own, or an operator's connection -- whose provider it does not say. */
const char *oca_signin_provider_name(const char *id, size_t len);
/* The provider the workspace's browser sources name, as the invite prompt and
 * the invitation say it ("must be able to sign in with Google"); "" when it is
 * not known, and the wording stays generic. */
const char *oca_model_signin_provider(const oca_model *m);
/* Note the address an invite is being asked for ("" or NULL for a token), so the
 * INVITE_CREATED that answers it is read as that invitation. */
void oca_model_invite_asked(oca_model *m, const char *email);
/* A batch of `n` invitations about to be asked for, one oca_client_invite each:
 * done when every one is answered, created or refused. The text to send is
 * one for all of them, listing who was invited and who was not, and why. */
void   oca_model_invite_batch_begin(oca_model *m, int n);
int    oca_model_invite_batch_done(const oca_model *m);
int    oca_model_invite_batch_created(const oca_model *m);
void   oca_model_invite_batch_end(oca_model *m);
size_t oca_model_invitation_batch_text(const oca_model *m, const char *address, char *out, size_t cap);
/* The invitation to hand the invited person, for the last INVITE_CREATED: the
 * workspace's name and `address` (what people type to reach it), how to sign in
 * -- the provider and the invited address, or the token for a local account --
 * and when it expires. `link`, when given, is the daemon's own web client
 * opened with the token (`https://<workspace>/app/?invite=<hex>`, WEB.md),
 * which a browser anywhere can follow: the text offers it first and the token
 * for the app after. Pass it only where the daemon's pages open directly
 * (oca_client_pages_direct); a link through this client's tunnel works nowhere
 * else. Plain text, lines ended by "\n". Returns the length written
 * (truncated to fit `cap`), 0 when there is no invite to describe. */
size_t oca_model_invitation_text(const oca_model *m, const char *address, const char *link,
                                char *out, size_t cap);
/* The reset to hand its person, for the last CREDENTIAL_RESET: the workspace's
 * name and `address`, the code to enter in the app's sign-in ("Have a reset
 * code?"), and `link` -- the page itself, where a browser can reach it from
 * anywhere -- unless NULL. Plain text, lines ended by "\n". Returns the length
 * written (truncated to fit `cap`), 0 when there is no reset to describe. */
size_t oca_model_reset_text(const oca_model *m, const char *address, const char *link, char *out, size_t cap);

const char *oca_model_deployment_name(const oca_model *m);
/* The workspace's audience id (WORKSPACE_INFO): what an email link names it by
 * (CLIENT.md, "Links"). "" when it is not enrolled. */
const char *oca_model_workspace_audience(const oca_model *m);
const char *oca_model_workspace_name(const oca_model *m);
uint32_t    oca_model_max_users(const oca_model *m);
/* The daemon's build id (SERVER_BUILD), "" until it says -- a daemon older than
 * the frame never does. */
const char *oca_model_server_build(const oca_model *m);

/* Read-aloud (TTS_INFO, ARCH-111). `available` 0 means this daemon does not speak
 * messages and a frontend shows nothing of the feature (REQ-295). The voices are
 * the ones a person may be read in, and `preview` is the sentence that auditions
 * one. */
/* Whether the daemon offers the feature called `name` (OCW_CAP_*). */
int             oca_model_has_capability(const oca_model *m, const char *name);
/* Who voted on a poll (REQ-225): begin clears any open list and records the
 * poll; rows fold in as they arrive. */
void            oca_model_voterlist_begin(oca_model *m, uint64_t message_id);
void            oca_model_close_voterlist(oca_model *m);
/* A message's poll, by id, in `channel_id` or the open thread; NULL if none. */
const oca_poll_view *oca_model_poll(const oca_model *m, uint64_t channel_id, uint64_t message_id);
/* A message's to-do list, by id, in `channel_id` or the open thread; NULL if none. */
const oca_todo_view *oca_model_todo(const oca_model *m, uint64_t channel_id, uint64_t message_id);
/* Read-aloud is offered: the "tts" capability. */
uint8_t         oca_model_tts_available(const oca_model *m);
/* The export of a video message is offered: the "h264-export" capability
 * (ARCH-135). A frontend offers Save compatible copy only then. */
uint8_t         oca_model_export_available(const oca_model *m);
/* Voice input is offered on this connection (the "stt" capability). */
uint8_t         oca_model_stt_available(const oca_model *m);
/* The daemon offers calls: its relay is up (REQ-150). */
uint8_t         oca_model_calls_available(const oca_model *m);
/* The daemon summarizes conversations (the "summarize" capability, REQ-313):
 * without it, a frontend shows nothing of summaries. */
uint8_t         oca_model_summarize_available(const oca_model *m);
/* The oldest push-to-talk words spoken into (channel_id, thread_root): 1 and a
 * malloc'd string the caller frees, or 0 if none are waiting. Words for another
 * conversation stay until asked for there. */
int             oca_model_stt_take_words(oca_model *m, uint64_t channel_id, uint64_t thread_root, char **text);
/* A video message's transcript in the making: whether the recognizer has
 * answered segment `segment_id` (sent in OCW_STT_MODE_TRANSCRIPT), with its
 * words in *text ("" for none, or a refusal); and forgetting them all once
 * the recording is posted or dropped. */
int             oca_model_transcript_seg(const oca_model *m, uint32_t segment_id, const char **text);
void            oca_model_transcript_forget(oca_model *m);
uint8_t         oca_model_tts_voice_count(const oca_model *m);
const oca_voice *oca_model_tts_voice(const oca_model *m, uint8_t i);
const char     *oca_model_tts_preview(const oca_model *m);
/* The label for a voice id ("" if this daemon does not have it). */
const char     *oca_model_tts_voice_label(const oca_model *m, const char *voice_id);

/* Talking mode: which conversation is being spoken (0 = none), how many messages
 * are waiting, and which one is being read right now (0 = none yet). */
uint64_t oca_model_listening_channel(const oca_model *m);
uint8_t  oca_model_listen_queued(const oca_model *m);
uint64_t oca_model_listen_playing(const oca_model *m);
uint32_t oca_model_listen_skipped(const oca_model *m);
/* Take the speech that is ready to play, if any: the caller owns the bytes and
 * frees them. Returns the message id, or 0 when nothing is waiting. */
uint64_t oca_model_listen_take_audio(oca_model *m, uint8_t **mp4, size_t *len);
/* A voice's audition, if one has arrived: 1 with the MP4 handed over (the caller
 * frees it), or 0. A newer sample replaces one not yet taken -- only the voice
 * last chosen is worth hearing. */
int      oca_model_preview_take_audio(oca_model *m, uint8_t **mp4, size_t *len);

/* User ids currently typing in `channel_id` (last seen within the timeout), in
 * the thread `thread_root` -- 0 for the main scroll (REQ-121) -- excluding
 * `exclude` (typically self). Fills `out` up to `cap`; returns count. */
size_t oca_model_typing(const oca_model *m, uint64_t channel_id, uint64_t thread_root, uint64_t exclude,
                       uint64_t *out, size_t cap);

/* May this person start a call from `channel_id` (REQ-301)? From anywhere but
 * a channel kept to its managers and admins, where they must be one (an owner
 * or admin of the workspace, or a manager of the channel), or kept to nobody. */
int oca_model_may_call(const oca_model *m, uint64_t channel_id);

/* Whether I may write to `address` by email from here: it is one, the workspace
 * allows it, and mail goes out and comes in. */
int oca_model_may_email(const oca_model *m, const char *address);
/* The conversation by email with `address`, or NULL. */
const oca_channel *oca_model_email_with(const oca_model *m, const char *address);

#endif /* OCA_MODEL_H */
