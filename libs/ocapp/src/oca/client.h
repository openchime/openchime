/*
 * OpenChime client — the app-core facade (ARCH-74). A frontend uses ONLY this:
 * start a client, tick it once per frame (drains net events into the model),
 * read the model to render, send messages, and stop. The facade owns the two
 * UI↔net queues, the network thread, and the view-model; a frontend never
 * touches a socket or a queue directly.
 */

#ifndef OCA_CLIENT_H
#define OCA_CLIENT_H

#include <stdbool.h>
#include <stdint.h>

#include "oca/callsig.h"
#include "oca/model.h"
#include "oca/net.h"       /* oca_signin_result, for oca_client_start_signin_result */
#include "ocp/secret.h"

typedef struct oca_client oca_client;

/* Connect to `host`:`port` with the credential `cred`, keeping the session in
 * the store at `store_path` (NULL: nothing kept) and its token in the OS secret
 * store `secret` (borrowed; NULL: none), the platform keyring rather than the
 * SQLite file (ARCH-74). The caller owns `secret` and frees it after
 * oca_client_stop. The workspace's session, pin and book entry are filed under
 * `workspace_key` — oca_workspace_key of what the person typed — rather than
 * under the address it resolved to (NULL: under "host:port"). What a frontend
 * should call.
 * `remember` is the sign-in screen's Remember-me. Off, the session leaves
 * nothing behind — no token, account, device key or switcher entry — but the workspace's certificate pin is still kept, so the next
 * connection is checked against this one rather than trusting whatever it meets.
 * Pass the store and the secret either way.
 * `published_fingerprint` is the fingerprint the workspace published in its
 * `.well-known` metadata (ARCH-10) -- `oca_endpoint.fingerprint` from oca_resolve,
 * or NULL/"" when it published none. It closes the trust-on-first-use window:
 * with no pin stored yet, the daemon's certificate must be the published one or
 * the connection is refused. Unreadable text is treated as no fingerprint. */
oca_client *oca_client_start_verified(const char *workspace_key, const char *host, int port,
                                    const char *cred, const char *store_path, ocp_secret *secret,
                                    int remember, const char *published_fingerprint);
/* As oca_client_start_verified with the session stored, for a workspace whose
 * server is not known yet: `workspace`, as the person named it, is looked up
 * (oca_resolve) by the client's own thread before it connects. model->finding
 * until then; model->find_status is not OCA_RESOLVE_OK when there is nowhere to
 * connect to, and the client is then only good for stopping. */
oca_client *oca_client_start_named(const char *workspace_key, const char *workspace, const char *store_path,
                                   ocp_secret *secret, int remember);
/* As oca_client_start_verified, for a browser sign-in with no password (`cred`
 * ""): with the source `source_id` ("local", "relay", ...; NULL the first
 * browser source offered, else local accounts), and for local accounts with
 * the invitation `invite` (hex, or NULL), which opens the sign-up page. Local
 * accounts sign in on the daemon's own pages (AUTH.md §8.10). */
oca_client *oca_client_start_signin(const char *workspace_key, const char *host, int port,
                                  const char *cred, const char *source_id, const char *invite,
                                  const char *store_path, ocp_secret *secret,
                                  int remember, const char *published_fingerprint);
/* As oca_client_start_signin to a local account, for a person an administrator
 * reset (AUTH.md §2): the browser opens first on the page that sets a new
 * password with the reset's code `reset` (hex), then goes on to the sign-in. */
oca_client *oca_client_start_reset(const char *workspace_key, const char *host, int port, const char *reset,
                                 const char *store_path, ocp_secret *secret,
                                 int remember, const char *published_fingerprint);
/* As oca_client_start_signin, resuming a browser sign-in whose result this
 * process did not wait for (oca_signin_result, net.h): the web client, after
 * the browser comes back to it with the token. */
oca_client *oca_client_start_signin_result(const char *workspace_key, const char *host, int port,
                                         const oca_signin_result *result,
                                         const char *store_path, ocp_secret *secret,
                                         int remember, const char *published_fingerprint);
/* A local account, signed in to with a device code (AUTH.md §8.11), for a
 * client with no browser of its own: model->device_url and device_code say
 * where to enter which code, from any device; device_fp is the daemon's
 * fingerprint where a browser will warn about its certificate. The client polls
 * until the code is approved there, refused, or runs out; oca_client_cancel_signin
 * stops it. */
oca_client *oca_client_start_device(const char *workspace_key, const char *host, int port,
                                  const char *store_path, ocp_secret *secret,
                                  int remember, const char *published_fingerprint);

#ifdef OC_TEST_SEAMS
/* As oca_client_start_signin_result -- or, with `result` NULL, signing in with
 * the session the store holds or else in the browser; or, with `device`, with
 * a device code -- with its connections run on the caller's thread, no socket,
 * no TLS and no thread (oca_net_seam_start_stepped). oca_client_step runs one turn
 * and folds what it brought into the model; oca_client_net is the connection
 * the daemon's bytes are fed to and what the client wrote is taken from. */
oca_client *oca_client_seam_start_stepped(const char *workspace_key, const char *host, int port,
                                   const oca_signin_result *result, int device,
                                   const char *store_path, ocp_secret *secret,
                                   int remember, const char *published_fingerprint);
#endif
/* One turn of a stepped client's connection, then oca_client_tick: 1 while its
 * connection loop goes on, 0 once it is over. */
int oca_client_step(oca_client *c);
struct oca_net *oca_client_net(oca_client *c);

/* Drain all queued net events into the model. Call once per frame/tick. */
void oca_client_tick(oca_client *c);

/* The current view-model (owned by the client; valid until oca_client_stop). */
const oca_model *oca_client_model(oca_client *c);

/* Drain the live thread replies worth interrupting for (REQ-061). The model is
 * handed out const, and taking the queue necessarily empties it — considering a
 * reply twice would toast it twice — so it goes through the client like every
 * other mutation. See oca_model_thread_notify_take. */
size_t oca_client_thread_notify_take(oca_client *c, int quiet, int paused,
                                    oca_thread_notice *out, size_t max);

/* Queue a message to `channel_id` for the network thread to send. */
void oca_client_send(oca_client *c, uint64_t channel_id, const char *body);
/* The same, pinned in its channel as soon as the daemon has it: on this connection or,
 * when that is lost first, on the one that sends it again. */
void oca_client_send_pinned(oca_client *c, uint64_t channel_id, const char *body);
/* Forward `src_message` into `to_channel` with an optional note (REQ-057).
 * The reference is structured, not prose: the daemon resolves the source
 * author, excerpt and attachment count from the ids. */
void oca_client_forward(oca_client *c, uint64_t to_channel, const char *note,
                       uint64_t src_channel, uint64_t src_message);

/* Request history for `channel_id` (once per channel — a frontend calls this the
 * first time a channel is opened). Replayed messages fold into the model. */
void oca_client_backfill(oca_client *c, uint64_t channel_id);
/* Page BACKWARDS through a channel: the newest page strictly older
 * than `before_message_id`. Replies arrive as ordinary messages, so the model
 * folds them in exactly like a forward replay. */
void oca_client_history(oca_client *c, uint64_t channel_id, uint64_t before_message_id);

/* Channel membership (REQ-033). Both frames have always existed on the
 * wire; nothing exposed them. */
void oca_client_channel_invite(oca_client *c, uint64_t channel_id, uint64_t user_id);
void oca_client_channel_kick(oca_client *c, uint64_t channel_id, uint64_t user_id);


/* Mark `channel_id` read (clear its unread count). A frontend calls this for the
 * focused channel. */
void oca_client_mark_read(oca_client *c, uint64_t channel_id);

/* Catch up on everything in ONE round trip. Marks every channel read in the
 * local model and sends a single MARK_ALL_READ, where the loop over
 * oca_client_mark_read sent one frame per unread conversation. The daemon
 * advances each membership to that channel's newest message as IT sees it, so
 * anything that arrived while the request was in flight is included -- which is
 * what "mark everything read" means to the person who chose it. */
void oca_client_mark_all_read(oca_client *c);

/* React to a message: `op` is 1 (add) or 0 (remove). The server fans back a
 * REACTION_UPDATED that folds into the message's aggregates. */
void oca_client_react(oca_client *c, uint64_t channel_id, uint64_t message_id,
                     const char *emoji, uint8_t op);

/* Edit / delete a message (your own, or as a moderator). The server fans back a
 * MSG_EDITED / MSG_DELETED that updates the model. */
void oca_client_edit(oca_client *c, uint64_t channel_id, uint64_t message_id, const char *body);
void oca_client_delete(oca_client *c, uint64_t channel_id, uint64_t message_id);

/* Signal "I am typing" in `channel_id`, in the thread `thread_root` the composer
 * is replying in, or 0 for the main scroll (REQ-121). The frontend calls this
 * (throttled) as the user composes; the server relays a TYPING_UPDATE to other
 * members. */
void oca_client_typing(oca_client *c, uint64_t channel_id, uint64_t thread_root);

/* Open a thread on `parent_id` (requests its replies), post a reply to it, or
 * close the thread view. Replies stream into the model's thread buffer. A reply
 * with `also_channel` set is posted to the channel's main scroll too (REQ-062). */
void oca_client_open_thread(oca_client *c, uint64_t channel_id, uint64_t parent_id);
void oca_client_reply(oca_client *c, uint64_t channel_id, uint64_t parent_id, const char *body,
                     int also_channel);
void oca_client_close_thread(oca_client *c);

/* `sort` is OCW_SEARCH_NEWEST, _OLDEST or _RELEVANCE (protocol.h). */
void oca_client_search(oca_client *c, const char *query, uint8_t sort);
/* The same, limited to one conversation by id (REQ-080), 0 for none. A typed
 * `in:` in the query wins: no id is sent, and `in:` works by name. */
void oca_client_search_in(oca_client *c, const char *query, uint8_t sort, uint64_t channel_id);
/* Next page of the current search, in its order, from the last hit shown. */
void oca_client_search_more(oca_client *c);
void oca_client_close_search(oca_client *c);

/* A test harness's barrier (protocol 54): ask the daemon to answer once
 * everything this client sent before is done; its answer sets the model's
 * `sync_done` to `token` (non-zero), after every earlier event is folded. */
void oca_client_sync(oca_client *c, uint64_t token);
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
int  oca_client_idle_harness(oca_client *c);        /* oca_net_idle_harness, of its connection */
int  oca_client_transfers_harness(oca_client *c);   /* oca_net_transfers_harness, of its connection */
#endif
/* How many commands this client has ever handed its network thread: a
 * harness's sync repeats until a round's answers prompted none. */
uint64_t oca_client_cmds_sent(oca_client *c);

/* Channel management: create a public channel, join / leave one. The server
 * answers with a CHANNEL_INFO that folds into the channel list. */
void oca_client_create_channel(oca_client *c, const char *name);
/* A search channel (SEARCH-CHANNELS.md): made from a search, named `name` (empty:
 * its query), in `scope` (OCW_SEARCH_SCOPE_*); its query changed, by its
 * creator. */
void oca_client_create_search_channel(oca_client *c, const char *name, const char *query, uint8_t scope);
void oca_client_set_search_query(oca_client *c, uint64_t channel_id, const char *query);          /* public */
void oca_client_create_channel_ex(oca_client *c, const char *name, int is_public);
/* ...made with its topic and description (either NULL or "" for none). What came of
 * it is the model's made_*: every channel asked for is answered there once. */
void oca_client_create_channel_with(oca_client *c, const char *name, int is_public,
                                    const char *topic, const char *description);

/* A channel's bookmarks: listed (also asked once when the channel is first
 * opened), set (`id` 0 adds at the end), removed, moved to `position`. The
 * answer, and every later change, comes as the channel's whole list. */
void oca_client_list_bookmarks(oca_client *c, uint64_t channel_id);
/* `as_tab`: a tab after the fixed ones, at most OCW_MAX_TAB_BOOKMARKS of them. */
void oca_client_set_bookmark(oca_client *c, uint64_t channel_id, uint64_t id, const char *title, const char *address, int as_tab);
void oca_client_remove_bookmark(oca_client *c, uint64_t channel_id, uint64_t id);
void oca_client_move_bookmark(oca_client *c, uint64_t channel_id, uint64_t id, uint16_t position);

/* A channel's RSS and Atom feeds (REQ-403): listed, added by address, removed
 * by id. The answer, and every later change, comes as the channel's whole list. */
void oca_client_list_channel_feeds(oca_client *c, uint64_t channel_id);
void oca_client_add_channel_feed(oca_client *c, uint64_t channel_id, const char *url);
void oca_client_remove_channel_feed(oca_client *c, uint64_t channel_id, uint64_t feed_id);

/* A DM or group DM turned into a private channel when everyone in it agrees:
 * propose a name, agree or decline, withdraw one's own proposal. What is
 * waiting comes back as DM_CONVERSION, on the channel (dmc_*). */
void oca_client_dmconv_propose(oca_client *c, uint64_t channel_id, const char *name);
void oca_client_dmconv_answer(oca_client *c, uint64_t channel_id, int agree);
void oca_client_dmconv_withdraw(oca_client *c, uint64_t channel_id);
void oca_client_join_channel(oca_client *c, uint64_t channel_id);
void oca_client_leave_channel(oca_client *c, uint64_t channel_id);
/* I opened a joined channel, at `now_ms`: told to the daemon (CHANNEL_VISITED)
 * when the visit it knows is an hour old or more, and noted here at once. */
void oca_client_channel_visited(oca_client *c, uint64_t channel_id, uint64_t now_ms);

/* Ask for a message's earlier versions (REQ-051): they arrive as the model's
 * `versions`, `versions_seq` moving. */
void oca_client_message_versions(oca_client *c, uint64_t channel_id, uint64_t message_id);
/* Refresh the channel list (to discover channels created since login). */
void oca_client_list_channels(oca_client *c);

/* Refresh the tenant roster; set your own presence (OCW_PRESENCE_ONLINE/_AWAY);
 * toggle the roster overlay (frontend view state). */
void oca_client_list_users(oca_client *c);
void oca_client_set_presence(oca_client *c, uint8_t status);
void oca_client_toggle_roster(oca_client *c, int open);

/* Open (or get) a 1:1 DM with `user_id`; the server answers with a CHANNEL_INFO
 * that carries the peer, so the DM titles itself from the roster. With `e2e`, a
 * new DM encrypted end to end between this device and the one of theirs that
 * accepts (PRIVATE-DM.md): its session is told as OCA_EV_PDM, its channel comes
 * when the daemon has made it. */
void oca_client_open_dm(oca_client *c, uint64_t user_id, int e2e);

/* Inspect who reacted to a message (REQ-071): the reactors stream into the
 * model's reactor list (a "who reacted" overlay) / close that overlay. */
/* Pin or unpin a message (REQ-230, ARCH-90). Any member may do either, so a
 * frontend does not need to check who placed the pin. op is OCW_PIN_ADD/REMOVE;
 * the resulting PIN_UPDATED reaches every member and folds into the model. */
void oca_client_pin(oca_client *c, uint64_t channel_id, uint64_t message_id, uint8_t op);

/* Open / close a channel's pins list. The entries carry their bodies, so the
 * list renders without those messages being in loaded history. */
void oca_client_list_pins(oca_client *c, uint64_t channel_id);
void oca_client_close_pins(oca_client *c);

/* Summarize a channel or DM (REQ-310) over `scope`: OCW_SUM_UNREAD, OCW_SUM_TODAY,
 * OCW_SUM_DAILY, OCW_SUM_WEEK, or OCW_SUM_RANGE over [start_ms, end_ms). The
 * model's summary view opens, loading, and the answer fills it; on a small
 * server a summary not yet made may take minutes. A connection lost while it
 * waits asks again once signed in. Shown only to the asker and kept nowhere.
 * Returns the request's id, or 0 when nothing was asked. Close forgets it; an
 * answer arriving after that is dropped, and the daemon, still making it,
 * tells this person when it is made. Offer it only where
 * oca_model_summarize_available. */
uint32_t oca_client_summarize(oca_client *c, uint64_t channel_id, uint8_t scope, uint64_t start_ms, uint64_t end_ms);
/* A thread's summary (REQ-310): its root `root` and every reply, opened as the
 * other summaries are. The request's id, or 0. */
uint32_t oca_client_summarize_thread(oca_client *c, uint64_t channel_id, uint64_t root);

/* A text file's summary (OCW_SUM_FILE): the file `attachment_id` in
 * `channel_id`, `name` the pane's title; answered as a conversation's is. */
uint32_t oca_client_summarize_file(oca_client *c, uint64_t channel_id, uint64_t attachment_id, const char *name);
void     oca_client_close_summary(oca_client *c);
/* Ask again for the open summary that was not made, over the same span: the new
 * request id, or 0 when there is nothing to retry (none open, still waiting,
 * made, or refused for want of access). */
uint32_t oca_client_summary_retry(oca_client *c);
/* While the open summary is being made: stop watching it (it goes on, and the
 * daemon tells this person when it is made: a notice), or cancel it. Either
 * closes it here. Closing it while it is made (oca_client_close_summary) is the
 * same as detaching. */
void     oca_client_summary_detach(oca_client *c);
void     oca_client_summary_cancel(oca_client *c);
/* Open a notice (the model's, or one Activity lists, with its channel and
 * scope): the summary as it was made fills the open summary, as asked by the
 * returned request id (0: nothing asked). The notice is seen. */
uint32_t oca_client_summary_open_notice(oca_client *c, uint64_t notice_id, uint64_t channel_id, uint8_t scope);
/* A notice seen without opening it. */
void     oca_client_summary_dismiss(oca_client *c, uint64_t notice_id);

/* A channel's OWN member roster (REQ-031) — not the tenant roster, which is
 * oca_client_list_users. Showing the latter beside a channel name was wrong the
 * moment a workspace held more people than one channel did. */
/* Change a channel (REQ-034/035/036, ARCH-93): op is OCW_CHUP_TOPIC / _RENAME /
 * _ARCHIVE / _UNARCHIVE, `value` the new topic or name (ignored for archive).
 * Any member may set a topic; rename and archive are owner/admin and the daemon
 * enforces that — a frontend may hide the item, but must not rely on hiding it.
 * The result arrives as a CHANNEL_INFO fanned to every member. */
void oca_client_update_channel(oca_client *c, uint64_t channel_id, uint8_t op, const char *value);

/* Ask for a channel's long-form description (REQ-034). It is not on the channel
 * list, so a surface that shows it asks when it opens; the answer lands in the
 * model's `description`, with `description_known` set. Setting one is
 * oca_client_update_channel with OCW_CHUP_DESCRIPTION, and every member is told. */
void oca_client_get_channel_description(oca_client *c, uint64_t channel_id);
/* One channel's CHANNEL_INFO, read: who made it and who manages it, folded in
 * as any CHANNEL_INFO is (managers_known). */
void oca_client_get_channel_info(oca_client *c, uint64_t channel_id);

/* Save/unsave a message (REQ-231, ARCH-95). Private: only you ever sees it, so
 * nothing is fanned out and the ack comes back to you alone. */
/* Fetch the messages AROUND one (REQ-232, ARCH-96) — what a permalink, a pin, a
 * file or an activity item needs to reach something outside the loaded window.
 * Arrives as an ordinary backfill replay. */
void oca_client_history_around(oca_client *c, uint64_t channel_id, uint64_t message_id, uint16_t limit);
/* Jump to a date: ask for the message at `at_ms` in a conversation (parent_id
 * 0) or one thread of it. The answer lands in the model's found_* fields
 * (found_seq moves on); the frontend opens it as a permalink, with
 * oca_client_history_around. */
void oca_client_find_at_time(oca_client *c, uint64_t channel_id, uint64_t parent_id, uint64_t at_ms);

void oca_client_save_item(oca_client *c, uint64_t message_id, uint8_t op);
/* Check a saved message off, or back (REQ-231): it stays saved; every device is
 * told (SAVED_UPDATED), and a done one's reminder does not fire. */
void oca_client_saved_done(oca_client *c, uint64_t message_id, int done);
/* My to-do items (REQ-231), not messages: add (`id` 0), edit, delete, done or
 * not (`op` OCW_TODO_*); `text` for add and edit, 1 to OCW_TODO_TEXT_MAX bytes;
 * `due_ms` and `remind_ms` 0 for none. The model's tasks follow when the
 * daemon answers, on every device. */
void oca_client_set_todo(oca_client *c, uint8_t op, uint64_t id, const char *text, uint64_t due_ms, uint64_t remind_ms);
/* Remind me of a message at `at_ms` (REQ-283), saving it if it is not; 0
 * clears the reminder and leaves it saved. Every device of mine is told
 * (SAVED_UPDATED); when it comes due the model's reminder_seq moves on. */
void oca_client_set_reminder(oca_client *c, uint64_t message_id, uint64_t at_ms);
/* Fold a message away for me on every device (on 1), or open it again (on 0).
 * The model's msg->collapsed follows when the daemon answers. */
void oca_client_set_collapsed(oca_client *c, uint64_t message_id, int on);
/* Move a message (REQ-053): to `dest_channel`'s top level, or into the thread
 * `dest_parent` there. A thread root moves with its replies. `leave_marker`
 * leaves a line where it was. Both channels' readers are told (MESSAGE_MOVED);
 * a refusal comes back as an error carrying the message id. */
void oca_client_move_message(oca_client *c, uint64_t message_id, uint64_t dest_channel,
                            uint64_t dest_parent, int leave_marker);
void oca_client_list_saved(oca_client *c);
/* Reminders (REQ-283): `op` OCW_REMINDER_SET (id 0 adds), _DELETE or _LIST;
 * for `to_user` or `to_channel`, about `message_id` (0 for none), at `at_ms`,
 * repeating by OCW_REPEAT_*. The list comes back as the model's reminders. */
void oca_client_reminder(oca_client *c, uint64_t id, uint8_t op, uint64_t to_user, uint64_t to_channel,
                             uint64_t message_id, uint64_t at_ms, uint8_t repeat, const char *text);

/* Recently deleted files (REQ-052): the list, as the model's dfiles, and one
 * posted again in its channel. */
void oca_client_list_deleted_files(oca_client *c);
void oca_client_restore_file(oca_client *c, uint64_t attachment_id);

/* A workspace linkifier (MARKDOWN.md §4), an owner's or admin's: `op` 0 sets
 * it (id 0 adds; `position` 0 keeps its place, or puts a new one last), 1
 * deletes it. The list comes back to everyone. */
void oca_client_set_linkifier(oca_client *c, uint64_t id, int op, uint16_t position, const char *pattern, const char *address);

/* What involved you — mentions, reactions to your messages, replies under them
 * (REQ-139). Opening it stamps the seen watermark server-side. */
/* `filter` is an OCW_ACTF_*: the original feed, or one of the three unread views. */
void oca_client_list_activity(oca_client *c, uint8_t filter);

void oca_client_list_members(oca_client *c, uint64_t channel_id);

/* Files shared in a channel, or (channel_id 0) across every channel the user
 * can read (REQ-143, ARCH-91). */
/* One person's files only, everywhere (channel 0) or in one channel: a
 * profile's View files. Load more keeps to them. */
void oca_client_list_files_from(oca_client *c, uint64_t channel_id, uint64_t uploader_id);
void oca_client_list_files(oca_client *c, uint64_t channel_id);
/* The next page of the open list, from where it left off (REQ-143). A no-op
 * unless the daemon said more remain and no page is already in flight; the rows
 * are appended to `files`. */
void oca_client_list_files_more(oca_client *c);
/* Search's Files: files whose name or type holds `query` (ignoring case),
 * across every channel the person reads, into m->sfiles; "" clears it. The
 * next page, as list_files_more. */
void oca_client_search_files(oca_client *c, const char *query);
void oca_client_search_files_more(oca_client *c);

/* My own file folders (REQ-143). The files in one, listed and paged as a
 * channel's are (the model's file list, filelist_folder set); a folder made,
 * renamed, deleted or moved (OCW_FOLDER_*: name for the first two, position
 * for the last); a file put in one or taken out (OCW_FOLDER_ITEM_*). Every
 * change brings FILE_FOLDERS, to every connection of mine. */
void oca_client_list_folder_files(oca_client *c, uint64_t folder_id);
void oca_client_file_folder(oca_client *c, uint8_t op, uint64_t folder_id, const char *name, uint16_t position);
void oca_client_folder_item(oca_client *c, uint8_t op, uint64_t folder_id, uint64_t attachment_id);
/* A file starred or not, and a file opened: in my Starred and Recent, which the
 * daemon makes when they are first wanted. */
void oca_client_file_star(oca_client *c, uint64_t attachment_id, int on);
void oca_client_file_opened(oca_client *c, uint64_t attachment_id);
void oca_client_close_files(oca_client *c);
/* Who can see a file (REQ-143): the conversation it was posted in and how many
 * people are in it, into the model's file_access_*; refused (an ERROR) when
 * this person cannot read the file. */
void oca_client_file_access(oca_client *c, uint64_t attachment_id);
/* The sections my sidebar could have, asked for: into the model's `suggest`,
 * suggest_known once an answer has come. */
void oca_client_sidebar_suggestions(oca_client *c);

void oca_client_list_reactions(oca_client *c, uint64_t channel_id, uint64_t message_id);
void oca_client_close_reactions(oca_client *c);

/* Polls (REQ-225, ARCH-119). Post one into `channel_id` -- or, with a nonzero
 * `parent_id`, into that thread -- whose question is `question`: `n` options
 * (two to ten, each a short label), OCW_POLL_MULTI / OCW_POLL_ANONYMOUS in
 * `flags`, and `close_at_ms` 0 for no deadline. The daemon checks it and
 * answers as for a message; the poll arrives on the message like anyone's.
 * Returns 0 when queued, -1 when refused here (bad arguments). */
int  oca_client_post_poll(oca_client *c, uint64_t channel_id, uint64_t parent_id, const char *question,
                         const char *const *options, uint8_t n, uint8_t flags, uint64_t close_at_ms);
/* Vote: `picks` is the whole selection, option indexes; n 0 withdraws it. */
void oca_client_vote(oca_client *c, uint64_t channel_id, uint64_t message_id, const uint8_t *picks, uint8_t n);
/* To-do lists (todo.h): a message whose body is "/todo <title>" and a task per
 * line is one; these work it. The daemon answers with the list's new state to
 * the whole conversation (the model's msg->todo), or an error. Marking states
 * the result wanted, so marks made at once by two people agree. Only the
 * list's author may rename it. */
void oca_client_todo_add(oca_client *c, uint64_t channel_id, uint64_t message_id,
                        const char *name, const char *description);
void oca_client_todo_mark(oca_client *c, uint64_t channel_id, uint64_t message_id, uint16_t task, int done);
void oca_client_todo_rename(oca_client *c, uint64_t channel_id, uint64_t message_id, const char *title);
/* Who voted (refused by the daemon for an anonymous poll): fills the model's
 * voterlist, as the who-reacted list is filled. */
void oca_client_list_poll_voters(oca_client *c, uint64_t channel_id, uint64_t message_id);
void oca_client_close_poll_voters(oca_client *c);
/* The author changes poll `message_id`: its options, OCW_POLL_* flags and
 * deadline as they are now to be, all of them. Until anyone votes, anything
 * may change; after that, only the deadline -- the daemon refuses the rest
 * with POLL_HAS_VOTES. `close_at_ms` 0: never closes; a time already past
 * closes it now. The question is the message body: oca_client_edit. Returns
 * 0 when queued, -1 when refused here (bad arguments). */
int  oca_client_edit_poll(oca_client *c, uint64_t channel_id, uint64_t message_id,
                         const char *const *options, uint8_t n, uint8_t flags, uint64_t close_at_ms);

/* Notification preferences (REQ-130/131). Set a channel's level
 * (OCW_NOTIFY_ALL/_MENTIONS/_NONE) or the do-not-disturb window (minutes since
 * local midnight; enabled=0 clears it) — the server answers with a NOTIFY_PREFS
 * sync that folds into the channels + the model DND fields. Toggle the prefs
 * overlay (frontend view state; opening refreshes the sync). */
void oca_client_set_notify_pref(oca_client *c, uint64_t channel_id, uint8_t level);
/* An address email comes in at (REQ-177, REQ-409): a channel's, or with `channel_id`
 * 0 my own. `op` OCW_MAIL_*; the answer is the model's mail_channel or mail_mine. */
void oca_client_mail_address(oca_client *c, uint8_t op, uint64_t channel_id, uint8_t policy, const char *allow);
/* Write to somebody outside the workspace by email (REQ-414): the private channel
 * of it comes as CHANNEL_INFO, its topic "Email with <address>". */
void oca_client_open_email(oca_client *c, const char *address);
/* My email settings (REQ-367), all of them; the answer is EMAIL_PREFS, to every
 * device of mine. */
void oca_client_set_email_prefs(oca_client *c, const ocw_email_prefs *p);
/* REQ-136: the recurring schedule, stating the hours notifications are ALLOWED. */
/* The daily recap (REQ-310), set whole: the channels (at most OCW_RECAP_MAX),
 * the minute of the day and the days (bit 0 Sunday), in this machine's local
 * time, whose offset goes with it. */
void oca_client_recap_set(oca_client *c, uint16_t time_min, uint8_t days, const uint64_t *channels, uint8_t n);
/* A channel in or out of it, the rest kept: 1 added, 0 taken out, -1 full. */
int  oca_client_recap_toggle(oca_client *c, uint64_t channel_id);
void oca_client_set_schedule(oca_client *c, uint8_t mode, int16_t tz_offset_min,
                            uint16_t start_min, uint16_t end_min,
                            const ocw_schedule_day *days, uint8_t n_days);
/* REQ-135: replace my keyword list / my priority people, wholesale. */
void oca_client_set_keywords(oca_client *c, const char terms[][OCW_KEYWORD_MAX], uint8_t n);
void oca_client_set_priority(oca_client *c, const uint64_t *people, uint8_t n);
/* Mute (`on`) or unmute one person, for me alone: their messages stop notifying
 * me and counting as unread, on every device. The answer comes back as the whole
 * list (the model's `muted_users`); a frontend asks for the channel list again
 * when it does, so the daemon's unread counts follow. */
void oca_client_set_user_mute(oca_client *c, uint64_t user_id, int on);
/* Block (`on`) or unblock one person, for me alone; never told to them. The
 * answer is the whole list (the model's `blocks`). */
/* Leave a conversation out of my search, or put it back (REQ-081): answered
 * with the whole list, to every device of mine. */
void oca_client_set_search_exclude(oca_client *c, uint64_t channel_id, int on);
void oca_client_set_block(oca_client *c, uint64_t user_id, int on);
/* Who may start a new direct conversation with me: anyone (0) or nobody (1). */
void oca_client_set_dm_privacy(oca_client *c, int nobody);
/* Owner/admin: every block in the workspace, into the model's `block_list`. */
void oca_client_list_blocks(oca_client *c);
/* REQ-278: pause notifications for `minutes` from now; 0 ends the pause. */
void oca_client_set_snooze(oca_client *c, uint32_t minutes);
/* Share my read receipts, or stop (REQ-090). Mine only: I still see the
 * others' who share. */
void oca_client_set_read_receipts(oca_client *c, int share);
/* REQ-062: threads I am in, and the two acts the view offers. */
void oca_client_list_threads(oca_client *c, uint8_t filter);
void oca_client_thread_follow(oca_client *c, uint64_t channel_id, uint64_t root_id, uint8_t on);
/* Follow every thread in a conversation, or stop (REQ-282). The answer is the
 * whole NOTIFY_PREFS snapshot, which updates each channel's follow_threads. */
void oca_client_channel_thread_follow(oca_client *c, uint64_t channel_id, uint8_t on);
void oca_client_mark_thread_read(oca_client *c, uint64_t root_id, uint64_t up_to);
void oca_client_list_notify_prefs(oca_client *c);
void oca_client_toggle_prefs(oca_client *c, int open);

/* Synced client settings (the daemon-side config bucket). Identify this
 * frontend's bucket (default "tui"; call once at startup before listing), then
 * upsert a key (empty value deletes) or request the whole bucket — the server
 * answers with a CLIENT_SETTINGS snapshot that folds into the model (read with
 * oca_model_setting) and syncs to the user's other same-type devices. */
void oca_client_set_client_type(oca_client *c, const char *client_type);
void oca_client_set_setting(oca_client *c, const char *key, const char *value);
/* The settings changed here that no snapshot has shown stored, for a frontend
 * that can be ended before they are sent (a page that is loaded again). `keep`
 * is called with them, as text, on the calling thread at each change to what
 * they are ("" when there are none); `kept` is the text it was last called with
 * by the client before this one, or NULL. Each of those is sent again once the
 * settings are here, unless what is stored is no longer what it was changed
 * from: then it was stored, or changed elsewhere since. Once per client. */
void oca_client_keep_unsaved(oca_client *c, const char *name, const char *kept,
                             void (*keep)(const char *name, const char *text));
int  oca_client_keeps_unsaved(const oca_client *c);
/* The sidebar's options, as the settings oca_sidebar_opts_load reads. */
void oca_client_save_sidebar(oca_client *c, const oca_sidebar_opts *o);
/* Drafts (REQ-223, ARCH-101). `thread_root` is 0 for the channel itself; an
 * empty or NULL body deletes the draft. */
/* A NAMED draft (REQ-223) in a conversation, beside its composer's: `draft_id`
 * 0 a new one (the server answers with its id, to every device of yours), or
 * the one to write over; an empty `body` deletes it. */
void oca_client_set_named_draft(oca_client *c, uint64_t channel_id, uint64_t draft_id,
                               const char *name, const char *body);
void oca_client_set_draft(oca_client *c, uint64_t channel_id, uint64_t thread_root,
                         const char *body);
void oca_client_list_drafts(oca_client *c);
/* An UNADDRESSED draft (REQ-229): no channel yet, `recipients` a comma-separated
 * user-id list (possibly empty). An empty body deletes it, as ever. */
void oca_client_set_draft_to(oca_client *c, const char *recipients, const char *body);
/* Scheduled messages (REQ-224, ARCH-102). `send_at_ms` is absolute. */
void oca_client_schedule(oca_client *c, uint64_t channel_id, uint64_t thread_root,
                        uint64_t send_at_ms, const char *body);
void oca_client_list_scheduled(oca_client *c);
void oca_client_cancel_scheduled(oca_client *c, uint64_t id);
void oca_client_list_settings(oca_client *c);

/* Storage usage report (REQ-214; owner/admin only — the daemon refuses it for a
 * member). The answer folds into the model as `storage`/`storage_have`. Toggle
 * the overlay is frontend view state. */
void oca_client_storage_status(oca_client *c);
/* The workspace's usage over the last `days` UTC days (REQ-043; owner/admin
 * only, 1..OCW_USAGE_MAX_DAYS): into the model's `usage`, `usage_have`. */
void oca_client_usage(oca_client *c, unsigned days);
/* The daemon's critical failures (REQ-263), owner/admin only: ask for the list
 * (into the model's `srvalerts`), or acknowledge one -- `id` 0 for every one --
 * after which the list is asked for again. */
void oca_client_srvalerts_list(oca_client *c);
/* Take back a delete this user made, for the short while the daemon holds it
 * (REQ-052); every member is told it is back (MSG_RESTORED). */
void oca_client_restore_message(oca_client *c, uint64_t channel_id, uint64_t message_id);
void oca_client_srvalert_ack(oca_client *c, uint64_t id);
void oca_client_toggle_storage(oca_client *c, int open);

/* Audit log (REQ-251; owner/admin only). Request a page ending before
 * `before_ms` (0 = newest); entries fold into the model, newest first. */
void oca_client_audit_query(oca_client *c, uint64_t before_ms);
/* Narrow the audit log to one family (0 any), actor (0 any) and action ("" or
 * NULL any), and ask for its newest page again: the filter is the daemon's, so
 * each page holds only matching rows. */
void oca_client_audit_filter(oca_client *c, uint8_t family, uint64_t actor_id, const char *action);
void oca_client_toggle_audit(oca_client *c, int open);

/* Self-service profile (REQ-020). Change your own display name (fans to every
 * roster); a PROFILE_UPDATED folds into the model on success. A password is
 * changed on the daemon's own page (oca_client_open_page, "account/password"). */
void oca_client_set_display_name(oca_client *c, const char *name);
/* A local account's own email address ("" clears it); answered with your profile. */
void oca_client_set_email(oca_client *c, const char *email);

/* Admin / user management (REQ-030/033; owner/admin only, enforced server-side).
 * Set a user's tenant role (OCW_ROLE_MEMBER/_ADMIN/_OWNER), mint a tenant invite
 * token for a role (the server answers with an INVITE_CREATED, shown once in the
 * model), or remove/disable a user. Each folds a USER_UPDATED into the roster. */
void oca_client_set_role(oca_client *c, uint64_t user_id, uint8_t role);
void oca_client_invite_user(oca_client *c, uint8_t role);
/* Invite someone: bound to `email` when it is given -- spent by that address's
 * first verified sign-in through the workspace's provider, no token to hand over
 * -- or, with NULL/"", a bearer token for a new local account. `uses` is how
 * many may redeem a token (REQ-026): 1 for one person; N, or 0 for no limit
 * until it expires, for a link to pass around, which the daemon makes
 * member-role only. The answer is an INVITE_CREATED; oca_model_invitation_text
 * then words what to send the invited person. Offer an address where
 * oca_model_offers_browser holds and a token where oca_model_offers_local does:
 * a workspace refuses the other. */
void oca_client_invite(oca_client *c, uint8_t role, const char *email, uint16_t uses);
void oca_client_remove_user(oca_client *c, uint64_t user_id);
/* Deactivate the signed-in account itself, as a removal would: every session
 * ends and this connection is dropped. The last owner is refused (LAST_OWNER). */
void oca_client_deactivate_self(oca_client *c);
/* An owner's or admin's reset link for a local account (AUTH.md §2), with its
 * second step cleared too when `clear_step`; the model's reset_token is it. */
void oca_client_reset_credential(oca_client *c, uint64_t user_id, int clear_step);
/* Bring a removed member back (owner/admin). A local account's reset link comes
 * with it, as the model's reset_token. */
void oca_client_enable_user(oca_client *c, uint64_t user_id);
/* A change to several members at once (OCA_BULK_ROLE to `role`, DEACTIVATE,
 * REACTIVATE): each sent as its own per-member frame, so each meets that
 * frame's rules, one at a time, the next once the last is answered. Progress
 * and the count of changed and not changed in m->bulk. oca_client_admin_bulk_step
 * sends the next: call it as the frontend ticks. */
void oca_client_admin_bulk(oca_client *c, uint8_t op, uint8_t role, const uint64_t *ids, size_t n);
void oca_client_admin_bulk_step(oca_client *c);

/* Incoming-webhook management (REQ-170). Open the webhook overlay for a channel
 * (refreshes the list), close it, mint a webhook (the server answers with a
 * WEBHOOK_INFO whose token is shown once in the model), or delete one by id. */
void oca_client_webhooks(oca_client *c, uint64_t channel_id);
void oca_client_close_webhooks(oca_client *c);
void oca_client_create_webhook(oca_client *c, uint64_t channel_id, const char *label);
void oca_client_delete_webhook(oca_client *c, uint64_t webhook_id);
/* Invite management (REQ-026) and webhook lifecycle. A webhook's
 * token can be ROTATED but never revealed: only its hash is stored. */
void oca_client_list_invites(oca_client *c);
void oca_client_revoke_invite(oca_client *c, uint64_t invite_id);
void oca_client_set_webhook_state(oca_client *c, uint64_t webhook_id, int disabled);
void oca_client_rotate_webhook(oca_client *c, uint64_t webhook_id);
/* Mute a conversation (REQ-137) and mark it unread from a message (REQ-235). */
/* Mute a conversation (REQ-137) for `minutes` from now, or until unmuted with
 * 0; `muted` 0 unmutes. The daemon resolves the end and ends it. */
void oca_client_set_mute(oca_client *c, uint64_t channel_id, int muted, uint32_t minutes);
/* Close a DM or group DM (out of my sidebar until a message comes or I open
 * it), or open it again: at once here, and told to my other devices. */
void oca_client_set_closed(oca_client *c, uint64_t channel_id, int closed);

/* The global notification default (REQ-134): the level for every channel without a
 * per-channel override. The daemon answers with a full NOTIFY_PREFS sync. */
void oca_client_set_notify_default(oca_client *c, uint8_t level);

/* Set (or clear, with 0) my avatar. The image must already have been uploaded as an
 * attachment BY ME — the daemon refuses anything else, since an avatar is readable
 * workspace-wide. */
void oca_client_set_avatar(oca_client *c, uint64_t attachment_id);
void oca_client_upload_avatar(oca_client *c, uint64_t channel_id, const char *path);

/* Open (or reopen) a GROUP DM with `n` other people (REQ-056). Reopening the same
 * set returns the same conversation. n must be >= 2 — two participants in total is a
 * 1:1 DM and belongs to oca_client_open_dm. */
void oca_client_open_group_dm(oca_client *c, const uint64_t *user_ids, int n);
/* People into a DM or group message, in place: it keeps its id and what was
 * said, which they see when `history` is OCW_DM_HISTORY_FULL; with _FROM_NOW,
 * only what comes after. Its CHANNEL_INFO follows; or, when those people have a
 * conversation already, nothing changes and the model's dm_exists names that
 * one, dm_exists_seq moving on. */
void oca_client_add_to_dm(oca_client *c, uint64_t channel_id, uint8_t history, const uint64_t *user_ids, int n);

/* Custom emoji (REQ-072). `add` claims an image the caller already uploaded, as an
 * avatar does; the daemon answers with the whole catalogue and fans it to everyone,
 * because an emoji only half the workspace knows about is one they cannot use. */
/* User groups (REQ-307-309). Owners and admins create, change and delete groups
 * and change who is in them; the daemon refuses anyone else, and pushes every
 * change to everyone. Any member of a channel may give it a group, or take one
 * away: its members are then in the channel through it. */
void oca_client_list_groups(oca_client *c);
void oca_client_create_group(oca_client *c, const char *handle, const char *name, const char *description);
void oca_client_update_group(oca_client *c, uint64_t group_id, const char *handle, const char *name,
                            const char *description);
void oca_client_delete_group(oca_client *c, uint64_t group_id);
void oca_client_group_members(oca_client *c, uint64_t group_id, int add, const uint64_t *user_ids, int n);
void oca_client_channel_group(oca_client *c, uint64_t channel_id, uint64_t group_id, int add);

void oca_client_list_emoji(oca_client *c);
void oca_client_delete_emoji(oca_client *c, const char *name);
/* Rename a custom emoji (REQ-072); the old name keeps showing it, as an alias.
 * Whoever may delete it may. The catalogue comes back as EMOJI_LIST. */
void oca_client_rename_emoji(oca_client *c, const char *name, const char *new_name);
/* Upload an image and register it as `name` in one step. */
void oca_client_upload_emoji(oca_client *c, uint64_t channel_id, const char *name, const char *path);
/* Custom status (REQ-241/122) and profile fields (REQ-240). Empty status text clears
 * it; expiry 0 means "until changed", and the DAEMON enforces the lapse. */
void oca_client_list_file_channels(oca_client *c);   /* */
void oca_client_list_sessions(oca_client *c);        /* REQ-182 */
/* Sign one of your own devices out (REQ-182); the list comes back without it. */
void oca_client_revoke_session(oca_client *c, uint64_t session_id);
void oca_client_set_status(oca_client *c, const char *emoji, const char *text,
                          uint64_t expires_at);
void oca_client_set_profile(oca_client *c, const char *full_name, const char *title,
                           const char *pronouns, const char *phone,
                           const char *timezone, const char *voice_id,
                           const char *pronunciation);
/* A member's whole profile, `user_id` 0 for mine; it arrives as PROFILE_INFO
 * (the model's users[], the phone with it). */
void oca_client_get_profile(oca_client *c, uint64_t user_id);
/* An owner or admin adds (`field_id` 0), renames or moves (`position` not 0),
 * or deletes (`op` OCW_PROFILE_FIELD_DELETE) one of the workspace's own profile
 * fields, `kind` OCW_PROFILE_FIELD_TEXT, _LINK, _DATE or _PERSON, under `section`
 * ("" for none). Everyone is told PROFILE_FIELDS. */
void oca_client_set_profile_field(oca_client *c, uint64_t field_id, int op, int kind,
                                 uint16_t position, const char *label, const char *section);
/* My value for one profile field, "" to clear it; it comes back as PROFILE_INFO. */
void oca_client_set_profile_field_value(oca_client *c, uint64_t field_id, const char *value);
/* My out of office (REQ-122), from `start_ms` until `end_ms`, with a message
 * ("" for none); `end_ms` 0 clears it. Comes back as PROFILE_INFO, and to
 * everyone as my roster row. */
void oca_client_set_out_of_office(oca_client *c, uint64_t start_ms, uint64_t end_ms, const char *message);
/* Set only my read-aloud voice (REQ-292). SET_PROFILE replaces every field,
 * so the core fetches my whole profile first and sends it back with the voice
 * changed: nothing else, the phone included, is touched. */
void oca_client_set_voice(oca_client *c, const char *voice_id);
void oca_client_set_read_cursor(oca_client *c, uint64_t channel_id, uint64_t message_id);

/* Talking mode (REQ-291, ARCH-111): read this conversation aloud from now on.
 * `on` 0 stops. Every message that arrives while it is on is queued and spoken
 * in order, in its author's voice; the backlog is not read, and the queue
 * running dry simply waits for the next message. Turning it on for another
 * conversation replaces it, and a frontend turns it off when the user leaves the
 * conversation -- nothing plays from a conversation that is not on screen.
 *
 * The core fetches; the FRONTEND plays: take the bytes with
 * oca_model_listen_take_audio, play them (ocv_player over an audio-only MP4), and
 * call oca_client_listen_done when they finish or the user skips, which is what
 * moves the queue on. */
void oca_client_listen(oca_client *c, uint64_t channel_id, int on);
void oca_client_listen_done(oca_client *c);
/* Hear voice `voice_id` (one TTS_INFO listed) say the audition sentence (REQ-292).
 * The sample arrives in the model for oca_model_preview_take_audio; nothing
 * arrives if it cannot be had. Queued behind any transfer already running. */
void oca_client_voice_preview(oca_client *c, const char *voice_id);
/* A PDF's first page as its inline preview, and page `page` of it (0 the first), into memory:
 * taken with oca_model_take_image, or told of by oca_model_take_missing when there is none.
 * The original is never fetched in their place. A connection lost meanwhile is no answer:
 * the page is asked for again on the next. */
void oca_client_fetch_pdf(oca_client *c, uint64_t attachment_id);
void oca_client_fetch_page(oca_client *c, uint64_t attachment_id, uint32_t page);
/* No page of it is wanted any more: what was asked for and has not come is given up, the
 * daemon stops drawing, and nothing more is told of it. */
void oca_client_drop_pages(oca_client *c, uint64_t attachment_id);
/* Hear how a person's name is said (REQ-240), in voice `voice_id` (theirs; ""
 * for the workspace's first): answered as a preview is, so the audio arrives
 * through oca_model_preview_take_audio. */
void oca_client_name_say(oca_client *c, uint64_t user_id, const char *voice_id);

/* Voice input (REQ-296-300, ARCH-112): send one segment of 16 kHz mono speech
 * for `mode` (OCW_STT_MODE_PTT / _FREE) spoken into (channel_id, thread_root).
 * Safe to call from a capture thread. In free talk the daemon posts the words
 * as a message; in push to talk they come back for the composer
 * (oca_model_stt_take_words). Returns the segment id, 0 if it could not be
 * queued. The audio is copied; nothing is written to disk. */
uint32_t oca_client_stt_send(oca_client *c, uint8_t mode, uint64_t channel_id, uint64_t thread_root,
                            const int16_t *pcm, size_t samples);

/* Calls (REQ-150, REQ-301-305, docs/details/CALLS.md §1). Start a call with a subject,
 * inviting `invite`, from the conversation `from_channel` (0 for none: that
 * conversation gets one message about the call); join a call this user is
 * invited to; leave it; decline an invitation; end it for everyone (the
 * starter only); invite more people; rename it. The daemon's answers fold into
 * the model: `calls` for Calls home, `call` / `in_call` for the one this client
 * is in, `call_error` for a refusal. */
void oca_client_call_start(oca_client *c, uint64_t from_channel, const char *subject,
                          const uint64_t *invite, int n);
/* As oca_client_call_start, from a thread: its message is a reply to `root`,
 * a top-level message of `from_channel` (REQ-304). */
void oca_client_call_start_thread(oca_client *c, uint64_t from_channel, uint64_t root, const char *subject,
                                 const uint64_t *invite, int n);
void oca_client_call_join(oca_client *c, uint64_t call_id);
/* Start (on) or stop recording the call (CALLS.md §8), where the daemon
 * offers it; the model's `call.recording` follows CALL_STATE. */
void oca_client_call_record(oca_client *c, uint64_t call_id, int on);
/* The call history (CALLS.md §1): a page of this user's calls started before
 * `before_ms`, 0 from the newest, into the model's `call_hist`. */
void oca_client_call_history(oca_client *c, uint64_t before_ms);
/* The user has seen their missed calls (the Calls panel opened): the model's
 * `call_missed` is cleared, and none started before `seen_ms` is counted again.
 * The frontend keeps `seen_ms` across runs and passes it after signing in. */
void oca_client_calls_seen(oca_client *c, uint64_t seen_ms);
/* A call's page into the model's `call_page`, its transcript from line
 * `line_from` (0 the page afresh; the held count to have the next lines). */
void oca_client_call_detail(oca_client *c, uint64_t call_id, uint32_t line_from);

/* Encrypted DMs (PRIVATE-DM.md, libs/ocapp/src/oca/pdm.h), opened with
 * oca_client_open_dm(.., 1). What comes of each session is told as OCA_EV_PDM and
 * kept in the model (oca_model_pdm); what is said goes as in any DM. Accept or
 * decline an invitation on this device; end one; and trust the other device's
 * changed key (after comparing the safety words). */
void oca_client_pdm_accept(oca_client *c, uint64_t pdm_id);
void oca_client_pdm_decline(oca_client *c, uint64_t pdm_id);
void oca_client_pdm_close(oca_client *c, uint64_t pdm_id);
void oca_client_pdm_trust(oca_client *c, uint64_t pdm_id);
void oca_client_call_leave(oca_client *c, uint64_t call_id);
void oca_client_call_decline(oca_client *c, uint64_t call_id);
void oca_client_call_end(oca_client *c, uint64_t call_id);
void oca_client_call_invite(oca_client *c, uint64_t call_id, const uint64_t *uids, int n);
/* Start (on) or stop sharing a screen in the call this client is in (REQ-161).
 * The daemon's CALL_STATE names the sharer; the media engine sends once it is
 * this device. */
void oca_client_call_share(oca_client *c, uint64_t call_id, int on);
/* Turn this device's camera on or off in the call (REQ-160). The roster marks
 * whose cameras are on (oca_call_view.camera); the media engine sends once it
 * marks this device's. */
void oca_client_call_camera(oca_client *c, uint64_t call_id, int on);
/* A call's transcript (REQ-306, CALLS.md §8.5): `action` OCW_TRANSCRIBE_START,
 * _STOP, _ALLOW or _REFUSE; the state comes back in the model's call.tr_*. */
void oca_client_call_transcribe(oca_client *c, uint64_t call_id, uint8_t action);
/* Whose cameras the relay sends this client: every one (`all`), or the `n`
 * users named -- what the call view shows (REQ-160). */
void oca_client_call_video_sub(oca_client *c, uint64_t call_id, int all, const uint64_t *users, int n);
/* Show `sharer`'s shared screen, or with 0 whoever began sharing last
 * (REQ-161): the engine starts it from a keyframe and the relay sends this
 * device that share alone. */
void oca_client_call_watch_share(oca_client *c, uint64_t call_id, uint64_t sharer);
/* Where the audio goes (callsig.h): a frontend that does calls plugs in its
 * media engine before offering them. NULL removes it; on return nothing is
 * calling into the old one. */
void oca_client_set_call_media(oca_client *c, const occ_call_media *media, void *ctx);
/* Drain the invitations worth a toast (oca_model_call_notify_take). */
size_t oca_client_call_notify_take(oca_client *c, int quiet, int paused,
                                  oca_call_notice *out, size_t max);

/* Attachments (REQ-140/141). Upload a local file and post it to `channel_id`
 * (the core streams it, then links it into a message); download an attachment by
 * id to `dest_path`. Progress + completion arrive as OCA_EV_XFER status lines.
 * The upload returns its tag, or 0 if nothing was queued. */
uint64_t oca_client_upload(oca_client *c, uint64_t channel_id, const char *path);
/* Post up to OCW_MAX_ATTACH local files and `text` (may be empty) as ONE
 * message, to `channel_id` or, with a `thread_root`, into that thread. The files
 * upload in order, then the message goes; progress names the file moving
 * (oca_model_xfer's `file`), and one failure or a cancel posts nothing. Returns
 * the tag, or 0 if nothing was queued. */
uint64_t oca_client_post_files(oca_client *c, uint64_t channel_id, uint64_t thread_root,
                              const char *const *paths, size_t n_paths, const char *text,
                              int also_channel);
/* One file of a post: a local file (`path`), or bytes held in memory (`data`,
 * `len`) uploaded under `name` -- an image pasted from the clipboard, which is
 * never written to disk (ARCH-88). The core copies the bytes. */
typedef struct {
    const char    *path;
    const uint8_t *data;
    size_t         len;
    const char    *name;
    const char    *alt;     /* an image's description, or NULL */
} oca_post_item;
/* Change the description of an image you uploaded (SET_ALT_TEXT); the
 * message's readers are told, and the model updated, by ALT_TEXT. */
void oca_client_set_alt_text(oca_client *c, uint64_t attachment_id, const char *alt);
/* oca_client_post_files, for files and in-memory items alike. `also_channel`, with
 * a `thread_root`, posts the reply to the channel's main scroll too (REQ-062). */
uint64_t oca_client_post_items(oca_client *c, uint64_t channel_id, uint64_t thread_root,
                              const oca_post_item *items, size_t n_items, const char *text,
                              int also_channel);
void oca_client_download(oca_client *c, uint64_t attachment_id, const char *dest_path);
/* Save the playable copy of video message `attachment_id` -- H.264 and MP3,
 * made by the daemon (ARCH-135) -- to `dest_path`. Queued as a download is,
 * tagged OCA_EXPORT_TAG(attachment_id); its progress and outcome arrive as
 * OCA_EV_XFER, a refusal's notice saying OCA_EXPORT_UNAVAILABLE_TEXT.
 * Offer it only when oca_model_export_available says so. */
void oca_client_export(oca_client *c, uint64_t attachment_id, const char *dest_path);
/* The name a saved copy is offered under: the video's own with "-compatible"
 * before ".mp4" ("clip.mp4" -> "clip-compatible.mp4"; a name without ".mp4"
 * gains the whole suffix). */
void oca_export_copy_name(const char *video_name, char *out, size_t cap);

/* Fetch an attachment INTO MEMORY: the bytes arrive as an
 * OCA_EV_ATTACHMENT_DATA the frontend consumes, with no file written anywhere
 * (ARCH-88). For inline images; anything over the core's inline cap is dropped
 * rather than buffered, so a caller should fall back to a real download. */
void oca_client_fetch_attachment(oca_client *c, uint64_t attachment_id);

/* Fetch an image attachment for showing at a size (ARCH-137): the daemon's
 * preview at `rung` -- OCW_PREVIEW_RUNG_INLINE_WIRE for the timeline,
 * OCW_PREVIEW_RUNG_EXPANDED_WIRE for the image viewer -- into memory, as
 * oca_client_fetch_attachment does. When the daemon has none at that rung (a
 * small image, a GIF, one never previewed or one whose preview was reclaimed)
 * the core fetches the original instead, quietly; either way the bytes arrive
 * as OCA_EV_ATTACHMENT_DATA with op = `rung`, and are taken with
 * oca_model_take_image. */
void oca_client_fetch_image(oca_client *c, uint64_t attachment_id, uint8_t rung);

/* Agents and their tokens (docs/details/MCP.md §3.1, §6): an owner's or an
 * admin's. `scopes` is catalog names (libs/ocwire/src/ocw/scopes.h) separated by single
 * spaces. A minted token arrives once, held in the model until
 * oca_model_take_agent_token; a token list replaces the model's `atokens`. An
 * agent is put in a channel with oca_client_channel_invite, as a person is. */
void oca_client_create_agent(oca_client *c, const char *name, const char *token_name, const char *scopes);
void oca_client_mint_agent_token(oca_client *c, uint64_t agent_id, const char *name, const char *scopes);
void oca_client_remove_agent(oca_client *c, uint64_t agent_id);
void oca_client_list_agent_tokens(oca_client *c, uint64_t agent_id);
void oca_client_revoke_agent_token(oca_client *c, uint64_t agent_id, uint64_t token_id);

/* A person's own AI clients (docs/details/AUTH.md §8.13). The code an
 * authorize page shows is looked up (the model's `conn_req` then names the
 * client and where it returns) and approved, with a lifetime of 0 (never), 30,
 * 90 or 365 days, or declined. The connections in force are listed -- one's
 * own, or with `everyone` all of them, an owner's or admin's -- into the
 * model's `my_conns` or `all_conns`, and revoked from either. */
/* This build's release notes (PROTOCOL.md §5.16r): asked of the daemon, which
 * asks central. The answer comes as OCA_EV_RELEASE_NOTES and is taken with
 * oca_model_take_release_notes. */
void oca_client_get_release_notes(oca_client *c, const char *build_id);
void oca_client_connection_code(oca_client *c, const char *code);
void oca_client_connection_decide(oca_client *c, const char *code, int approve, uint32_t lifetime_days);
void oca_client_list_connections(oca_client *c, int everyone);
void oca_client_revoke_connection(oca_client *c, uint64_t connection_id, int everyone);
/* Outgoing webhooks (docs/details/WEBHOOKS.md): an owner's or an admin's.
 * `events` is event names separated by single spaces; `channels` the named
 * channels it watches (none: it is sent user_change alone). The daemon checks
 * the address answers before saving it; the secret arrives once, held in the
 * model until oca_model_take_outwh_secret. Each change answers with the list,
 * which replaces the model's `outwhs`. */
void oca_client_create_outgoing_webhook(oca_client *c, const char *url, const char *events,
                                       const uint64_t *channels, size_t n_channels);
void oca_client_list_outgoing_webhooks(oca_client *c);
void oca_client_set_outgoing_webhook(oca_client *c, uint64_t webhook_id, int enabled);
void oca_client_delete_outgoing_webhook(oca_client *c, uint64_t webhook_id);
/* Apps (docs/details/APPS.md §9), an owner's or admin's: the list (into the
 * model's `apps`), a package uploaded (copied; at most OCW_APP_PACKAGE_MAX
 * bytes, else nothing is sent and -1), an upload approved or declined, an
 * install ended, an in-workspace app's runtime switched, the delegate keys
 * listed, one added (`key` its PEM or base64 DER) or removed (`key` its
 * fingerprint). An approval's secrets wait in the model until a frontend
 * takes them (oca_model_take_app_secrets); a refusal's reason too. */
void oca_client_list_apps(oca_client *c);
/* Apps' slash commands and shortcuts (docs/details/APPS.md §6). Ask which
 * may be used in `channel_id` (the model's app_cmds when they come); run a
 * command line ("/standup today", "/standup/today", in `thread_root` or 0);
 * run a shortcut of app `install_id` by its callback_id -- a message's on
 * `message_id`, a global one with 0. What the app answers comes as messages,
 * or as one only this person sees; so does its not answering. 0, or -1. */
void oca_client_app_commands(oca_client *c, uint64_t channel_id);
int  oca_client_app_command(oca_client *c, uint64_t channel_id, uint64_t thread_root, const char *line);
int  oca_client_app_shortcut(oca_client *c, uint64_t channel_id, uint64_t message_id, uint64_t install_id, const char *callback_id);
/* Interactions with apps' blocks (docs/details/APPS.md §7.2): block `block`'s
 * element `el` (-1 its accessory) acted on, set to `value` ("" a button; an
 * option's value, several one a line; a date, a time, Unix seconds, text) --
 * on message `message_id` in `channel_id`, or on view `view_id` (a modal's or
 * a Home tab's) when that is not 0. A modal submitted with its inputs' values
 * (`values` as APP_VIEW_SUBMIT carries them; oca_views_values builds them), or
 * closed. An app's Home tab asked for (the model's homes when it comes). 0, or -1. */
int  oca_client_app_action(oca_client *c, uint64_t channel_id, uint64_t message_id, uint64_t view_id, unsigned block, int el, const char *value);
int  oca_client_view_submit(oca_client *c, uint64_t view_id, int closed, const char *values);
void oca_client_app_home(oca_client *c, uint64_t bot_user_id);
int  oca_client_upload_app(oca_client *c, const uint8_t *pkg, size_t len);
void oca_client_decide_app(oca_client *c, uint64_t pending_id, int approve);
void oca_client_uninstall_app(oca_client *c, uint64_t install_id);
void oca_client_set_app_runtime(oca_client *c, uint64_t install_id, int on);
void oca_client_app_delegate(oca_client *c, int op, const char *key);
/* An in-workspace app's secret set, or removed with "" (its list comes back);
 * its inbound webhook address made anew, shown once (oca_model_take_app_hook);
 * the accounts people connected to apps, one's own or, an admin's, everyone's;
 * one ended. 0, or -1 for one not sent. */
int  oca_client_set_app_secret(oca_client *c, uint64_t install_id, const char *name, const char *value);
void oca_client_rotate_app_hook(oca_client *c, uint64_t install_id);
/* An external app's OAuth client secret made anew; the old one ends at once,
 * the new one shown once (oca_model_take_app_secrets). */
void oca_client_rotate_app_client_secret(oca_client *c, uint64_t install_id);
/* An external select's options asked of its app for what was typed, the
 * element named as oca_client_app_action names one: the request's number
 * (oca_model_take_app_options), or 0. */
uint32_t oca_client_app_options(oca_client *c, uint64_t channel_id, uint64_t message_id, uint64_t view_id, unsigned block, int el,
                                const char *query);
void oca_client_app_links(oca_client *c, int all);
int  oca_client_app_link_revoke(oca_client *c, uint64_t install_id, uint64_t user_id, const char *provider);
/* The apps acting as me by a user token (APPS.md §4): asked for, answered
 * into the model's app_grants; one ended, its token stopping at once. */
void oca_client_app_grants(oca_client *c);
void oca_client_app_grant_revoke(oca_client *c, uint64_t install_id);
/* An install by OAuth, by the code its page shows (OCW_APP_CODE_FIND, then
 * _APPROVE or _DECLINE): the app arrives as OCA_EV_APP_CODE, an approval as
 * the list and its secrets, a refusal as OCA_EV_APP_REFUSED. */
void oca_client_app_code(oca_client *c, int op, const char *code);

/* Transfers wait their turn in a queue rather than being refused while another
 * runs; each carries a tag that its OCA_EV_XFER progress and completion events
 * repeat. A download's or fetch's tag is the attachment id. */

/* Post a video message (REQ-162): the recorder's MP4 and poster JPEG, which the
 * core takes ownership of (both are freed whatever happens), its measured length
 * and size, and a caption (may be empty). `thread_root` 0 posts to the channel,
 * otherwise into that thread. The core uploads the poster and the video,
 * reports the media facts and sends the message; OCA_EV_MEDIA_POSTED says the
 * daemon has it. Returns the job's tag, or 0 if nothing was queued. */
uint64_t oca_client_post_video(oca_client *c, uint64_t channel_id, uint64_t thread_root,
                              uint8_t *video, size_t video_len, uint8_t *poster, size_t poster_len,
                              uint32_t duration_ms, uint16_t width, uint16_t height,
                              const char *caption, int also_channel);
/* The same with its transcript (transcript.h; NULL or "" for none), uploaded
 * after the video as a text file and named in its media facts, its words for
 * search (VIDEO-MESSAGES.md §10b). */
uint64_t oca_client_post_video_t(oca_client *c, uint64_t channel_id, uint64_t thread_root,
                                uint8_t *video, size_t video_len, uint8_t *poster, size_t poster_len,
                                uint32_t duration_ms, uint16_t width, uint16_t height,
                                const char *caption, int also_channel, const char *transcript);
/* Post a snippet (REQ-226): `text` (copied; at most OCW_SNIPPET_MAX_SIZE) as a
 * text/plain attachment with a title and a language (lexer.h names; "" for
 * none), into the channel or the thread `thread_root`. Returns the job's tag,
 * or 0 if nothing was queued. */
uint64_t oca_client_post_snippet(oca_client *c, uint64_t channel_id, uint64_t thread_root,
                                const char *title, const char *language, const char *text);
/* An audio clip (REQ-273): the recorder's audio-only MP4 (`mp4`, heap, owned by
 * the core from here, freed when refused) and its length, uploaded as
 * "<who>-audio-<when>.m4a", marked one, and posted with `caption` as its
 * message, in the thread `thread_root` when not 0 (`also_channel` as for a
 * video). The transfer's tag, 0 when refused. */
uint64_t oca_client_post_audio_clip(oca_client *c, uint64_t channel_id, uint64_t thread_root,
                                    uint8_t *mp4, size_t len, uint32_t duration_ms, const char *caption,
                                    int also_channel);
/* Edit a snippet one posted (REQ-226): the new text uploaded as a snippet is,
 * then put on `message_id` in the place of `attachment_id` (EDIT_SNIPPET).
 * Every member is told (SNIPPET_EDITED) and the model's attachment follows.
 * The transfer's tag, 0 when refused. */
uint64_t oca_client_edit_snippet(oca_client *c, uint64_t channel_id, uint64_t message_id, uint64_t attachment_id,
                                const char *title, const char *language, const char *text);
/* Fetch a video message into memory for playing (REQ-165): like
 * oca_client_fetch_attachment, under the attachment ceiling rather than the
 * inline one, with progress. Returns the tag (the attachment id). */
uint64_t oca_client_fetch_media(oca_client *c, uint64_t attachment_id);
/* Drop a queued transfer, or abort it if it is running. */
void oca_client_cancel_transfer(oca_client *c, uint64_t tag);

/* Log out: revoke this session (scope OCW_LOGOUT_THIS) or all of the user's
 * (OCW_LOGOUT_ALL); the server closes the connection. */
void oca_client_logout(oca_client *c, uint8_t scope);

/* Force an immediate reconnect if the client is currently backing off after a
 * dropped connection (otherwise a no-op). */
void oca_client_reconnect(oca_client *c);

/* One of the daemon's own pages for the browser to open (AUTH.md §8.10) --
 * `page` "account/password", `query` its query or NULL: directly on a daemon a
 * trusted authority vouches for, else through a loopback tunnel held open ten
 * minutes. Its URL into `url`. 0, or -1 before the client has connected. */
int oca_client_open_page(oca_client *c, const char *page, const char *query, char *url, size_t cap);
/* 1 when those pages open directly -- a link to one works from any browser,
 * not only through this client's tunnel -- else 0. */
int oca_client_pages_direct(oca_client *c);

/* Stop waiting for a browser sign-in (model->signin_url is set while one waits).
 * The model then carries "sign-in cancelled" as its last error. */
void oca_client_cancel_signin(oca_client *c);

/* Trust the certificate the person was shown (model->cert_fp, ARCH-10): kept
 * for this workspace and presented on a new attempt, made at once. Its
 * fingerprint in hex, as the model carries it. Returns 0, or -1 if `fp_hex` is
 * not one. */
int oca_client_trust_cert(oca_client *c, const char *fp_hex);
/* 64 hex digits into 32 bytes. Returns 0. */
int oca_fingerprint_from_hex(const char *hex, unsigned char fp[32]);

/* A fingerprint as a person reads it and an administrator's tools print it:
 * upper-case byte pairs joined by colons, `per_line` bytes to a line (0: one
 * line). Returns 0, or -1 if `hex` is not a fingerprint. */
int oca_fingerprint_format(const char *hex, int per_line, char *out, size_t cap);

/* How many sends are queued but unacknowledged (REQ-102). The outbox lives in
 * memory only (ARCH-88), so a frontend should warn before quitting while this is
 * non-zero — otherwise the user silently loses what they typed. */
int oca_client_outbox_pending(oca_client *c);

/* Stop the network thread, drain remaining events, and free everything. */
void oca_client_stop(oca_client *c);

#endif /* OCA_CLIENT_H */
