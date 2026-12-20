/*
 * The database writer's own (dbwriter.c and its parts, dbwriter.<part>.c): its
 * state, the jobs' and results' plumbing, and the functions one part calls in
 * another. Private to the writer: nothing outside these files includes it.
 */
#ifndef OCD_DBWRITER_PRIV_H
#define OCD_DBWRITER_PRIV_H

#include <stdarg.h>
#include "ocs/clock.h"
#include "oct/richtext.h"   /* oct_rt_plain_excerpt: excerpts hide spoilers */
#include "oct/action.h"       /* what makes a message an action (ARCH-115) */
#include "oct/todo.h"         /* what makes a message a to-do list */
#include "oct/mention.h"      /* the shared @mention scanner (ARCH-89) */
#include "oct/speakable.h"    /* what read-aloud says for a body (ARCH-111) */
#include "ocd/voice_pick.h"   /* a default read-aloud voice (REQ-292) */
#include "ocd/dbwriter.h"
#include "ocd/apppkg.h"      /* apps' delegate keys */
#include "ocd/callrec_render.h"   /* a recording's size (CALLS.md §8) */
#include "ocx/hpke.h"
#include "ocd/pwpolicy.h"

#include "ocd/config.h"   /* the page size a files listing answers with (REQ-143) */
#include "oct/url.h"
#include "ocd/migrate.h"
#include "ocw/protocol.h"
#include "ocd/auth.h"
#include "ocd/authpool.h"
#include "ocd/joinrules.h"
#include "ocd/jwt.h"
#include "ocw/scopes.h"
#include "ocd/oauth.h"    /* the AI clients' tokens and codes (AUTH.md §8.13) */
#include "ocd/localissuer.h"
#include "ocd/ratelimit.h"
#include "ocd/roles.h"
#include "ocd/srccount.h"   /* ocd_source_key */
#include "ocd/totp.h"
#include "ocd/webauthn.h"
#include "ocd/sum_store.h"    /* summaries purged with what they say (ARCH-116) */
#include "ocd/webapi.h"       /* a message's ts in an app's events (ARCH-131) */
#include "ocd/sum_worker.h"

#include <pthread.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <string.h>
#include <strings.h>
#include <mbedtls/sha256.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

/* Read-only query workers (ARCH-66), each with its own connection to the WAL
 * database. A connection's read jobs all go to one of them -- the one its id
 * picks -- so they complete in the order they were submitted, as they did when
 * there was one; jobs with no connection go round in turn. */
#define DB_READERS 3
#define AUTH_THREADS 2

typedef struct {
    struct ocd_dbwriter *w;
    sqlite3        *rdb;
    pthread_t       th;
    int             started;
    pthread_cond_t  cv;                       /* wakes this reader */
    ocd_job         *head, *tail;              /* net -> this reader */
} db_reader;

struct ocd_dbwriter {
    sqlite3        *db;                       /* the single write connection (ARCH-5) */
    char           *db_path;                  /* as opened: for others' read-only connections */
    pthread_t       thread;                   /* writer */
    pthread_mutex_t mu;
    pthread_cond_t  cv;                       /* wakes the writer */
    ocd_job         *jobs_head, *jobs_tail;    /* net -> writer (write jobs) */
    db_reader       readers[DB_READERS];
    unsigned        next_reader;              /* for jobs no connection owns */
    ocd_dbres      *res_head,  *res_tail;     /* writer|readers -> net */
    /* With test hooks on (OPENCHIME_DEV_TEST_HOOKS): each connection's jobs
     * submitted and not yet answered, conn 0 the daemon's own (the sweeps), so
     * the net thread can tell when one is done with everything sent before a
     * SYNC (ocd_dbwriter_outstanding). Under `mu`, changed in the step that
     * queues a job's results; the queue itself counts until it is taken. */
    struct { uint64_t conn; uint32_t n; } work[256];
    /* The auth pool (AUTH.md §2): a password's key derivation -- deliberately
     * the slowest thing a sign-in does -- runs here, so a burst of sign-ins
     * does not hold the writer, and with it everyone's sends. */
    ocd_authpool    *auth;
    int             auth_deferred;           /* writer-only: the job went on to a reader */
    int             evfd;                    /* signals results ready */
    int             stop;
    int             hold;                     /* ocd_dbwriter_hold: OCD_DBW_HOLD_* not served */
    int             started;
    int             inline_mode;              /* no threads: the caller runs the work (OC_TEST_SEAMS) */

    /* Auth config (set before serving; read only on the writer thread). */
    uint8_t         auth_methods;            /* advertised in AUTH_CHALLENGE */
    int             oidc_enabled;
    char           *oidc_issuer;
    char           *oidc_audience;
    char           *oidc_pubkey_pem;         /* pinned beneath the published keys ("" none) */
    /* What relay tokens are verified against: the pinned keys and the ones the
     * relay last published (relaykeys.h), swapped whole under keys_mu, which is
     * all another thread touches. */
    pthread_mutex_t keys_mu;
    char           *oidc_keyset_pem;
    char           *relay_origin;            /* where the relay is ("" if nowhere) */
    struct seen_jti_entry *seen_jti;            /* relay and local tokens already used (AUTH.md §8.2) */
    ocd_local_issuer *local_iss;              /* this daemon's issuer for local accounts (§8.10) */
    ocd_join_rules  *join_rules;              /* who may join by OIDC (AUTH.md §8.4) */
    int             email_link_any;          /* an emailed code may stand in for a provider */
    ocd_ratelimit   *step_rl;                 /* wrong second-step codes, per account */
    char            direct_iss[4][256];      /* the direct connections' issuers (AUTH.md §8.5) */
    int             n_direct_iss;
    uint8_t         factor_key[OCD_FACTOR_KEY_LEN];
    int             have_factor_key;         /* without it no step can be passed */
    int             local_mfa;               /* OCD_MFA_*: when the second step is asked */
    int             max_users;               /* registered-user cap (AUTH.md §2); 0 = unlimited */
    uint32_t        pw_mem;                  /* Argon2id memory, KiB, for new keys and the unknown-name check */
    ocd_ratelimit   *auth_rl;                 /* failed local-auth per account */
    ocd_ratelimit   *source_rl;               /* failed sign-ins per source IP, every source */
    ocd_ratelimit   *signup_rl;               /* accounts made per source IP, the sign-up page */

    /* Idempotency-map pruning (ARCH-44): drop sent_messages rows older than the
     * retention window, at most once per interval. Writer-thread state only. */
    uint64_t        idem_retention_ms;
    uint64_t        restore_window_ms;    /* how long a delete can be taken back */
    uint64_t        prune_interval_ms;
    uint64_t        last_prune_ms;
};

/* Failed local-auth throttle (REQ-191, AUTH.md §2): after this many failures
 * within the window, further attempts get AUTH_RATE_LIMITED. The per-source
 * cap is higher than per-account to tolerate many users behind one NAT while
 * still stopping an account-spray from a single IP. */
#define AUTH_MAX_FAILURES        5
#define AUTH_SOURCE_MAX_FAILURES 20
#define AUTH_WINDOW_MS           60000u
#define AUTH_RL_CAPACITY         1024u
/* Accounts made on the sign-up page per source in an hour (AUTH.md §2): a team
 * behind one address joins freely, a script making accounts does not. */
#define SIGNUP_SOURCE_MAX        10
#define SIGNUP_WINDOW_MS         (60u * 60u * 1000u)
/* A second step's own limiter (AUTH.md §8.6): five wrong codes per account in
 * five minutes, apart from the password's, so guessing a code is no faster
 * than guessing the password was. */
#define STEP_MAX_FAILURES        5
#define STEP_WINDOW_MS           (5u * 60u * 1000u)

/* Idempotency retention (ARCH-44): keep a (channel, token) -> id mapping this
 * long — enough to cover realistic reconnect-retry — then prune it. Pruning runs
 * at most once per interval on the writer thread. */
#define IDEM_RETENTION_MS (24ull * 60 * 60 * 1000)
#define PRUNE_INTERVAL_MS (60ull * 60 * 1000)

/* The writer's time: the one clock (ocs/clock.h), which a test holds and moves. */
static inline uint64_t dbw_now_ms(void) { return ocs_clock_wall_ms(); }

/* The writer's demo mode, and the member a job made (process_write). */
extern int ocd_dbw_demo;
extern __thread uint64_t ocd_dbw_joined_uid;

/* How long a delete can be taken back (REQ-052), unless a test sets its own. */
#define RESTORE_WINDOW_MS 120000u

/* Post access (REQ-031). CH_OK: allowed (a public channel auto-joins the poster
 * so broadcasts reach them); CH_UNKNOWN: no such channel; CH_DENIED: a private
 * channel the user does not belong to. */
enum { CH_OK = 0, CH_UNKNOWN = 1, CH_DENIED = 2, CH_ARCHIVED = 3 };

/* What an outgoing webhook is told happened to a message. */
enum { OWH_MSG_NEW, OWH_MSG_CHANGED, OWH_MSG_DELETED };

/* Invite-token lifetime (AUTH.md §2): the invitee must redeem within this window. */
#define INVITE_TTL_MS (7ull * 24 * 60 * 60 * 1000)

/* Replay is bounded per request; a client with more backlog issues a follow-up
 * BACKFILL_REQUEST with an advanced cursor (PROTOCOL.md §6.2). */
#define BACKFILL_MAX 500
/* Per-channel tail handed to a client that holds no history. Big enough to
 * fill a tall window and scroll a little; small enough that a cold client in
 * many channels does not spend its whole BACKFILL_MAX budget on the first. */
#define BACKFILL_TAIL 60

/* A relay token is good once (AUTH.md §8.2). The ids of the tokens already
 * accepted are held in memory until they expire — a token lives at most
 * OCD_JWT_MAX_LIFETIME_SECS, which is what keeps this small — and a full table
 * refuses rather than forgets: forgetting is what a replay would need. */
#define SEEN_JTI_CAP 4096

struct seen_jti_entry {
    struct { char jti[OCD_JWT_MAX_SHORT]; uint64_t exp; } slot[SEEN_JTI_CAP];
};

/* Functions one part of the writer calls in another. */
char *ocd_dbw_audit_name_of(sqlite3 *db, uint64_t uid);
const char *ocd_dbw_u8_to_role(uint8_t r);
int ocd_dbw_actor_manages(sqlite3 *db, uint64_t uid);
int ocd_dbw_call_exec(sqlite3 *db, const char *sql, int n, const sqlite3_int64 *v, int text_at, const char *text);
int ocd_dbw_channel_exists(sqlite3 *db, uint64_t channel_id, uint8_t *is_public);
int ocd_dbw_channel_is_archived(sqlite3 *db, uint64_t channel_id);
int ocd_dbw_may_post(sqlite3 *db, uint64_t channel_id, uint64_t user_id);   /* its post_policy */
ocd_dbres *ocd_dbw_process_dm_conversion(sqlite3 *db, const ocd_job *j);
/* The conversions waiting in `user_id`'s DMs, onto `r` (for after CHANNEL_LIST). */
void ocd_dbw_dmconv_pending(sqlite3 *db, uint64_t user_id, ocd_dbres *r);
int ocd_dbw_channel_is_e2e(sqlite3 *db, uint64_t channel_id);
int ocd_dbw_channel_post_access(sqlite3 *db, uint64_t channel_id, uint64_t user_id);
int ocd_dbw_channel_read_access(sqlite3 *db, uint64_t channel_id, uint64_t user_id);
/* May this person start a call from this channel, by its call policy (REQ-301)? */
int ocd_dbw_may_call(sqlite3 *db, uint64_t channel_id, uint64_t user_id);
int ocd_dbw_is_member(sqlite3 *db, uint64_t channel_id, uint64_t user_id);
/* A message's Block Kit (message_blocks): set (NULL removes), and read (heap, NULL none). */
void  ocd_dbw_set_message_blocks(sqlite3 *db, uint64_t message_id, const char *blocks);
char *ocd_dbw_message_blocks(sqlite3 *db, uint64_t message_id);
int ocd_dbw_load_channel_info(sqlite3 *db, uint64_t channel_id, uint64_t actor, ocd_dbres *r);
int ocd_dbw_membership_sync(sqlite3 *db, uint64_t channel_id, uint64_t user_id, int direct);
int ocd_dbw_message_lookup(sqlite3 *db, uint64_t channel_id, uint64_t message_id, uint64_t *author, int *deleted);
int ocd_dbw_named_channel_exists(sqlite3 *db, uint64_t channel_id, uint8_t *is_public);
int ocd_dbw_owh_txn_begin(sqlite3 *db);
int ocd_dbw_reclaim_add(sqlite3 *db, ocd_dbres *r, size_t cap, uint64_t aid, const char *key, uint64_t now, int reason);
/* The legal hold (REQ-252), as the writer started with it: while it is on,
 * retention removes nothing, nothing is reclaimed, and a delete or an edit
 * keeps its message's original in `held_originals` (ocd_dbw_hold_original). */
extern int ocd_dbw_legal_hold;
/* Keep message `mid`'s original before `action` ("delete", "edit") by `by` at
 * `at` changes it, when the hold is on; nothing when it is off. */
void ocd_dbw_hold_original(sqlite3 *db, uint64_t mid, const char *action, uint64_t by, uint64_t at);
int ocd_dbw_user_disabled(sqlite3 *db, uint64_t uid);
int ocd_dbw_user_is_visitor(sqlite3 *db, uint64_t uid);
int ocd_dbw_user_kind_is(sqlite3 *db, uint64_t uid, const char *kind);
int ocd_dbw_user_not_person(sqlite3 *db, uint64_t uid);
int ocd_dbw_user_role(sqlite3 *db, uint64_t uid, uint8_t *role_out);
int ocd_dbw_user_slots_full(sqlite3 *db, const char *subject, size_t sublen, int max_users);
int ocd_dbw_utf8_prefix_len(const char *s, int max);
int ocd_dbw_workspace_dm(sqlite3 *db, uint64_t channel_id);
ocd_dbres *ocd_dbw_process_add_emoji(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_agent_create(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_agent_remove(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_alert(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_alert_ack(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_alerts_list(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_attach_create(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_attach_finalize(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_attach_lookup(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_attach_media_set(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_alt_text(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_bookmarks(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_sidebar_suggestions(sqlite3 *db, const ocd_job *j);
/* Email: dbwriter.email.c. */
ocd_dbres *ocd_dbw_process_email_due(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_email_done(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_email_prefs(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_email_link(sqlite3 *db, const ocd_job *j);
void ocd_dbw_email_prefs(sqlite3 *db, uint64_t uid, ocw_email_prefs *out);
unsigned ocd_dbw_email_levels(void);
int  ocd_dbw_email_address(sqlite3 *db, uint64_t uid, char *out, size_t cap);
/* A message owed, into the outbox: `fields` the members of its JSON object,
 * without the braces; `id` NULL makes one; `uid` 0 is nobody here. 0, or -1 when
 * it may not be sent. */
int  ocd_dbw_email_queue(sqlite3 *db, const char *kind, const char *id, uint64_t uid, const char *to, const char *fields);
/* `uid` signed in on `device` from `address`: told when the device is new. */
void ocd_dbw_email_signin(sqlite3 *db, uint64_t uid, const char *device, const char *address);
void ocd_dbw_email_prune(sqlite3 *db);
/* Mail in, and conversations with people outside: dbwriter.mail.c. */
ocd_dbres *ocd_dbw_process_mail_address(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_mail_open(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_mail_post(sqlite3 *db, const ocd_job *j);
int  ocd_dbw_external_of(sqlite3 *db, uint64_t channel_id, char *address, size_t cap);      /* 1 and with whom */
int  ocd_dbw_external_may(sqlite3 *db, uint64_t channel_id, uint64_t user_id);              /* 0 past a day's emails */
int  ocd_dbw_external_send(sqlite3 *db, uint64_t channel_id, uint64_t author_id, const void *body, size_t len);
ocd_dbres *ocd_dbw_process_audit_query(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_auth(ocd_dbwriter *w, const ocd_job *j);
ocd_dbres *ocd_dbw_process_auth_step(ocd_dbwriter *w, const ocd_job *j);
ocd_dbres *ocd_dbw_process_backfill(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_call_delete(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_call_detail(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_call_history(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_call_log(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_call_start(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_call_transcript(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_transcript_post(sqlite3 *db, const ocd_job *j);

/* The web widget (dbwriter.widget.c). */
ocd_dbres *ocd_dbw_process_widget_session(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_widget_poll(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_widget_open(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_widget_email(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_widget_vouched(sqlite3 *db, const ocd_job *j);
/* The chats nothing has been said in for `days`, at most `batch`: ended, and
 * their visitors removed (r->wg_gone). */
void ocd_dbw_widget_idle(sqlite3 *db, ocd_dbres *r, uint64_t now, uint32_t days, uint32_t batch);
/* The workspace's own sender, made the first time; and an answer delivered
 * after the job's own. */
uint64_t ocd_dbw_workspace_sender(sqlite3 *db);
void ocd_dbw_also(ocd_dbres *r);
/* Where a visitor's post (j->widget) may go: CH_OK in the private channel its
 * chat has; else for the root of its chat in
 * the widget channel, once, and then for replies in that thread alone
 * (`root` the reply's thread, 0 for a root); CH_ARCHIVED; else CH_DENIED. */
int  ocd_dbw_widget_access(sqlite3 *db, const ocd_job *j, uint64_t root);
/* A visitor's chat began at `root`: its session's thread, followed by the
 * answering group's members. In the send's transaction. */
void ocd_dbw_widget_rooted(sqlite3 *db, uint64_t visitor, uint64_t channel, uint64_t root, uint64_t ts);
/* Search channels (dbwriter.search.c, SEARCH-CHANNELS.md). The FTS5 match a
 * typed search is read as (its tokens' count, 0 for none); a channels row's
 * kind as the wire's; whether `ch` is a search channel, and its query, scope
 * and creator; its page of what the query matches (in dbwriter.history.c, as
 * any channel's page is made); the search channels message `mid`, just posted
 * in `channel`, lands in, into r->sc_hits; and the two jobs. */
int        ocd_dbw_build_fts_query(sqlite3 *db, const char *in, size_t inlen, char *out, size_t outcap);
uint8_t    ocd_dbw_kind_code(const char *kind);
int        ocd_dbw_search_channel(sqlite3 *db, uint64_t ch, char *query, size_t qcap, int *scope, uint64_t *creator);
ocd_dbres *ocd_dbw_search_channel_page(sqlite3 *db, const ocd_job *j, ocd_dbres *r);
void       ocd_dbw_search_hits(sqlite3 *db, ocd_dbres *r, uint64_t mid, uint64_t channel);
void       ocd_dbw_search_list(sqlite3 *db, uint64_t user, ocd_dbres *r);
ocd_dbres *ocd_dbw_process_create_search_channel(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_search_query(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_cancel_scheduled(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_channel_group(sqlite3 *db, const ocd_job *j, int add);
ocd_dbres *ocd_dbw_process_channel_manager(sqlite3 *db, const ocd_job *j, int grant);
ocd_dbres *ocd_dbw_process_client_ack(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_create_channel(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_create_group(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_create_webhook(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_deactivate_self(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_delete(ocd_dbwriter *w, const ocd_job *j);
ocd_dbres *ocd_dbw_process_delete_emoji(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_delete_group(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_delete_webhook(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_e2e_close(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_edit(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_edit_poll(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_enable_user(ocd_dbwriter *w, const ocd_job *j);
ocd_dbres *ocd_dbw_process_scim(ocd_dbwriter *w, const ocd_job *j);
uint64_t   ocd_dbw_scim_pending(sqlite3 *db, const char *email);
ocd_dbres *ocd_dbw_process_expire_mutes(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_export_lookup(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_export_store(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_export_touch(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_find_at_time(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_fire_reminders(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_fire_scheduled(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_get_channel_description(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_get_channel_info(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_get_profile(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_group_members(sqlite3 *db, const ocd_job *j, int add);
ocd_dbres *ocd_dbw_process_history(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_invite_channel(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_invite_user(ocd_dbwriter *w, const ocd_job *j);
ocd_dbres *ocd_dbw_process_join_channel(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_leave_channel(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_channel_visited(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_list_activity(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_list_blocks(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_list_channels(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_list_client_settings(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_list_drafts(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_list_file_folders(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_file_access(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_file_folder(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_file_folder_item(sqlite3 *db, const ocd_job *j);
/* A channel's feeds (dbwriter.feeds.c, REQ-403). */
ocd_dbres *ocd_dbw_process_list_channel_feeds(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_channel_feed(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_feeds_due(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_feed_store(sqlite3 *db, const ocd_job *j);
/* Is `user_id` a manager of `channel_id`, an admin or an owner? */
int ocd_dbw_may_manage_channel(sqlite3 *db, uint64_t channel_id, uint64_t user_id);
ocd_dbres *ocd_dbw_process_list_emoji(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_list_file_channels(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_list_files(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_list_groups(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_list_invites(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_list_members(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_list_notify_prefs(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_list_pins(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_list_poll_voters(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_list_reactions(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_list_saved(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_list_scheduled(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_list_sessions(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_list_thread(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_list_threads(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_list_users(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_list_webhooks(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_message_versions(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_reminder(sqlite3 *db, const ocd_job *j);
void ocd_dbw_fire_due_reminders(sqlite3 *db, uint64_t now, ocd_dbres ***tail);
/* A repeating reminder's next time after `at`, in a zone `tz_min` minutes
 * east of UTC, its monthly day `anchor_day`; `at` for none. */
uint64_t ocd_dbw_reminder_next(uint64_t at, uint8_t repeat, int tz_min, int anchor_day);
ocd_dbres *ocd_dbw_process_list_deleted_files(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_restore_file(sqlite3 *db, const ocd_job *j);
/* RESTORE_FILE's send: link a file whoever uploaded it, while on. */
void ocd_dbw_link_any_uploader(int on);
ocd_dbres *ocd_dbw_process_set_linkifier(sqlite3 *db, const ocd_job *j);
/* The workspace's linkifiers, in order, into `r` (sign-in, and every change). */
void ocd_dbw_load_linkifiers(sqlite3 *db, ocd_dbres *r);
ocd_dbres *ocd_dbw_process_load_enrollment(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_load_identity(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_load_tls_state(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_logout(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_mark_all_read(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_mark_thread_read(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_mcp_audit(sqlite3 *db, const ocd_job *j);
/* The HTTP API (dbwriter.webapi.c): a reading method on a reader's connection,
 * and a writing one on the writer's. */
ocd_dbres *ocd_dbw_process_webapi_read(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_webapi_write(ocd_dbwriter *w, const ocd_job *j);
ocd_dbres *ocd_dbw_process_webapi_upload(sqlite3 *db, const ocd_job *j);
/* Whether an agent may see a file through the API: shared in a channel it is
 * in, or its own upload not yet shared (API.md §9). */
int ocd_dbw_webapi_file_seen(sqlite3 *db, uint64_t attachment_id, uint64_t agent);
/* A write job run as the writer runs it, for one that acts through another's:
 * the HTTP API's methods through the wire's jobs. */
ocd_dbres *ocd_dbw_process_write(ocd_dbwriter *w, const ocd_job *j);
/* A user group disabled (1) or enabled again (0), by who may manage it
 * (REQ-307): GROUP_DELETED to the clients for one disabled, GROUP_CHANGED for
 * one enabled, or GROUP_ERR. */
ocd_dbres *ocd_dbw_process_group_disable(sqlite3 *db, const ocd_job *j, int disable);
int ocd_dbw_group_disabled(sqlite3 *db, uint64_t group_id);
/* The workspace's id as outgoing webhooks and the HTTP API name it: "T" and
 * its enrollment's audience, or "T0" before it has one. */
void ocd_dbw_team_id(sqlite3 *db, char *out, size_t cap);
ocd_dbres *ocd_dbw_process_mcp_channels(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_mcp_read(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_mcp_search(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_move_message(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_oauth_begin(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_oauth_code_find(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_oauth_decide(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_oauth_doc_store(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_oauth_exchange(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_oauth_list(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_oauth_lookup(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_oauth_poll(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_oauth_refresh(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_oauth_register(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_oauth_revoke(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_open_dm(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_open_group_dm(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_add_to_dm(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_owh_create(ocd_dbwriter *w, const ocd_job *j);
ocd_dbres *ocd_dbw_process_owh_delete(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_owh_done(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_owh_list(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_owh_set(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_owh_take(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_app_sock_take(sqlite3 *db, const ocd_job *j);
/* Apps' commands and shortcuts (dbwriter.appcmds.c, APPS.md §6). */
ocd_dbres *ocd_dbw_app_commands_list(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_app_run(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_app_respond(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_pin(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_preview_lookup(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_preview_store(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_preview_touch(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_prune_device_token(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_react(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_read_receipts(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_rec_people(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_recording_done(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_recording_start(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_recording_stop(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_recordings_pending(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_redeem(ocd_dbwriter *w, const ocd_job *j);
ocd_dbres *ocd_dbw_process_register(ocd_dbwriter *w, const ocd_job *j);
ocd_dbres *ocd_dbw_process_register_device_token(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_remove_channel(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_remove_user(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_rename_emoji(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_reset_credential(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_reset_redeem(ocd_dbwriter *w, const ocd_job *j);
ocd_dbres *ocd_dbw_process_restore(ocd_dbwriter *w, const ocd_job *j);
ocd_dbres *ocd_dbw_process_revoke_invite(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_revoke_session(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_rotate_webhook(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_save_item(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_todo(sqlite3 *db, const ocd_job *j);
void       ocd_dbw_todos_of(sqlite3 *db, uint64_t uid, ocd_dbres *r);
ocd_dbres *ocd_dbw_process_edit_snippet(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_schedule(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_search(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_security(ocd_dbwriter *w, const ocd_job *j);
ocd_dbres *ocd_dbw_process_seed_demo(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_send(sqlite3 *db, const ocd_job *j);
/* The daily recap (REQ-310): dbwriter.recap.c. */
ocd_dbres *ocd_dbw_process_recap_set(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_recap_get(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_recap_due(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_recap_answered(sqlite3 *db, int64_t run, uint64_t channel, int ok, const char *body);
ocd_dbres *ocd_dbw_process_send_reply(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_sessions_seen(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_avatar(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_block(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_channel_thread_follow(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_client_setting(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_collapsed(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_display_name(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_dm_privacy(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_draft(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_email(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_keywords(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_mute(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_closed(sqlite3 *db, const ocd_job *j);
/* A conversation open again for whoever had closed it: a message came. */
void ocd_dbw_reopen_closed(sqlite3 *db, uint64_t channel_id);
ocd_dbres *ocd_dbw_process_set_notify_default(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_notify_pref(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_out_of_office(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_priority(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_profile(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_profile_field(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_profile_field_value(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_read_cursor(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_role(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_schedule(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_snooze(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_status(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_thread_follow(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_tz_offset(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_user_mute(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_search_exclude(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_set_webhook_state(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_setup_invite(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_storage_maint(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_storage_status(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_store_enrollment(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_store_identity(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_store_tls(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_stt_prep(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_summary_cancel(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_summary_drop(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_summary_fail(sqlite3 *db);
ocd_dbres *ocd_dbw_process_summary_lookup(sqlite3 *rdb, const ocd_job *j);
ocd_dbres *ocd_dbw_process_summary_open(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_summary_queue(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_summary_seen(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_summary_store(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_summary_take(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_todo(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_token_list(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_token_lookup(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_token_mint(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_token_revoke(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_tts_lookup(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_tts_preview(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_tts_store(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_tts_touch(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_tts_use(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_tts_voice_set(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_unfurl_store(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_unregister_device_token(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_update_channel(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_update_group(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_update_scheduled(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_usage(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_vote(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_webhook_post(sqlite3 *db, const ocd_job *j);
size_t ocd_dbw_local_subject(char *buf, size_t cap, const char *username, size_t ulen);
size_t ocd_dbw_run(ocd_dbwriter *w);
uint64_t *ocd_dbw_ids_of(sqlite3 *db, const char *sql, uint64_t a, size_t *n_out);
uint64_t ocd_dbw_group_by_handle(sqlite3 *db, const char *handle);
uint64_t ocd_dbw_notice_post(sqlite3 *db, uint64_t channel_id, const char *body, size_t len);
uint64_t ocd_dbw_notice_post_as(sqlite3 *db, uint64_t channel_id, const char *name, const char *body, size_t len);
uint64_t ocd_dbw_snooze_until(sqlite3 *db, uint64_t uid);
uint8_t ocd_dbw_broadcast_stored(sqlite3 *db, uint64_t mid);
uint8_t ocd_dbw_get_role(sqlite3 *db, uint64_t uid);
uint8_t ocd_dbw_role_to_u8(const char *r);
uint8_t ocd_dbw_thread_repliers(sqlite3 *db, uint64_t root, uint64_t *out);
void ocd_dbw_add_membership(sqlite3 *db, uint64_t channel_id, uint64_t user_id);
void ocd_dbw_append_action(sqlite3 *db, ocd_dbres *r, uint64_t mid, uint64_t channel_id, int always);
void ocd_dbw_append_forward(sqlite3 *db, ocd_dbres *r, uint64_t message_id, uint64_t channel_id);
void ocd_dbw_append_poll(sqlite3 *db, ocd_dbres *r, uint64_t mid, uint64_t channel_id, uint64_t viewer);
void ocd_dbw_append_todo(sqlite3 *db, ocd_dbres *r, uint64_t mid);
/* Apps (dbwriter.apps.c, apppkg.h). */
/* Every OCD_JOB_APP_* (dbwriter.h). */
ocd_dbres *ocd_dbw_process_app(sqlite3 *db, const ocd_job *j);
/* User tokens (APPS.md §4) ended, each audited by `actor` (0: its person)
 * with `reason`: install `install`'s (0: every install's), of person `user`
 * (0: everyone's); not both 0. How many. */
int ocd_dbw_user_tokens_revoke(sqlite3 *db, uint64_t install, uint64_t user, uint64_t actor, const char *reason);
/* OAUTH_BEGIN for an app's install by OAuth (oa_app): its manifest is an
 * upload's waiting or an install's; the redirect and any scope asked for must
 * be in it. Answered as a person's AI client's begin is. */
ocd_dbres *ocd_dbw_app_oauth_begin(sqlite3 *db, const ocd_job *j);
/* An install's uninstall into `r` (memberships noted there): its tokens, its
 * bot's channels and its data gone, its bot off, its messages kept. `r`, or
 * NULL when it is not installed. */
ocd_dbres *ocd_dbw_app_uninstall(sqlite3 *db, const ocd_job *j, ocd_dbres *r);
/* A delegate key, as an owner or admin gives it -- a P-256 public key's DER in
 * base64, or its PEM -- recorded by `actor` and audited. It is trusted from
 * the next start. 0; 1 when it was already there; -1 with why in `err`. */
int ocd_dbw_app_delegate_add(sqlite3 *db, uint64_t actor, const char *key, uint64_t now_ms, char *err, size_t errcap);
/* The delegate key with fingerprint `fp` removed, audited; untrusted from the
 * next start. 0, or -1 when there is none. */
int ocd_dbw_app_delegate_remove(sqlite3 *db, uint64_t actor, const char *fp);
/* The delegate keys recorded, each as its fingerprint and when it was added,
 * and whether it is trusted now (it was there at start). Up to `cap`; how many. */
int ocd_dbw_app_delegate_list(sqlite3 *db, ocd_apppkg_delegate *out, int cap);

void ocd_dbw_audit_actor(sqlite3 *db, int family, const char *action, uint64_t actor_id, uint64_t target_id, const char *target, int outcome, const char *detail);
void ocd_dbw_audit_actor_in(sqlite3 *db, int family, const char *action, uint64_t actor_id, uint64_t channel_id, uint64_t target_id, const char *target, int outcome, const char *detail);
void ocd_dbw_audit_log(sqlite3 *db, int family, const char *action, uint64_t actor_id, const char *actor_name, uint64_t target_id, const char *target, int outcome, const char *detail);
void ocd_dbw_build_schedule(sqlite3 *db, uint64_t uid, ocd_dbres *r);
void ocd_dbw_fill_blocks(sqlite3 *db, uint64_t uid, ocd_dbres *r);
void ocd_dbw_fill_schedule(sqlite3 *db, uint64_t uid, ocd_dbres *r);
void ocd_dbw_group_row_free(ocd_group_row *g);
void ocd_dbw_load_members(sqlite3 *db, uint64_t channel_id, ocd_dbres *r);
void ocd_dbw_load_message_attachments(sqlite3 *db, uint64_t mid, ocd_attach_meta *out, size_t *n);
void ocd_dbw_load_profile_fields(sqlite3 *db, ocd_dbres *r);
void ocd_dbw_note_change(sqlite3 *db, ocd_dbres *r, uint64_t channel_id, uint64_t user_id, int joined);
/* LEAVE_CHANNEL on a group message, answered in `r`: 1 when it was one that the
 * asker was in, 0 for anything else, `r` then untouched. */
int ocd_dbw_leave_group_dm(sqlite3 *db, const ocd_job *j, ocd_dbres *r);
void ocd_dbw_notice_channel(sqlite3 *db, uint64_t channel_id, const char *fmt, ...);
void ocd_dbw_notice_named(sqlite3 *db, const char *channel_name, const char *fmt, ...);
void ocd_dbw_notice_person(sqlite3 *db, uint64_t user_id, const char *fmt, ...);
void ocd_dbw_owh_txn_end(sqlite3 *db, int own);
void ocd_dbw_store_action(sqlite3 *db, uint64_t mid);
void ocd_dbw_store_mentions(sqlite3 *db, uint64_t mid, uint64_t channel_id, const void *body, size_t body_len, uint64_t ts, ocw_mention_unresolved *unres, uint16_t *unres_total);
void ocd_dbw_submit_to_reader(ocd_dbwriter *w, ocd_job *j);
void ocd_dbw_sum_purge_msg(sqlite3 *db, uint64_t message_id);
void ocd_dbw_user_rows(sqlite3 *db, uint64_t only, ocd_dbres *r);

/* Session lifetime — the daemon's own expiry, no longer tied to a provider
 * token (REQ-181, AUTH.md §4). */
#define OCD_SESSION_TTL_MS (30ull * 24 * 60 * 60 * 1000)

/* A growing string; `bad` once an allocation failed, and then it stays empty. */
typedef struct { char *p; size_t n, cap; int bad; } owh_sb;

/* Shared between the parts. */
void ocd_dbw_alerts_counts(sqlite3 *db, uint32_t *unacked, uint32_t *current);
int ocd_dbw_count_active_owners(sqlite3 *db);
void ocd_dbw_spend_setup_tokens(sqlite3 *db);
void ocd_dbw_deactivate_user(sqlite3 *db, uint64_t uid, uint64_t actor, const char *action);
void ocd_dbw_job_free(ocd_job *j);
extern uint64_t ocd_dbw_session_ttl_ms;
extern uint64_t ocd_dbw_session_idle_ms;
ocd_dbres *ocd_dbw_process_welcome_general(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_typing(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_process_call_auth(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_call_message_refresh(sqlite3 *db, uint64_t call);
int ocd_dbw_is_blocked(sqlite3 *db, uint64_t blocker, uint64_t who);
int ocd_dbw_member_via_group(sqlite3 *db, uint64_t channel_id, uint64_t user_id);
/* An in-workspace app's services and their admin (dbwriter.appsvc.c). */
ocd_dbres *ocd_dbw_process_appsvc(ocd_dbwriter *w, const ocd_job *j);
/* An app job refused with `code` and what to tell the owner or admin
 * (OCD_RES_APP_ERR); the apps listed whole (OCD_RES_APPS). */
ocd_dbres *ocd_dbw_app_refuse_res(const ocd_job *j, uint16_t code, const char *why);
ocd_dbres *ocd_dbw_app_list_res(sqlite3 *db, const ocd_job *j);
/* An external app's OAuth client secret (APPS.md §9.2): whether `secret` is
 * `app_key`'s (constant time), and whether it has one at all. */
int ocd_dbw_app_client_secret_ok(sqlite3 *db, const char *app_key, const char *secret);
int ocd_dbw_app_has_client_secret(sqlite3 *db, const char *app_key);
/* Install `install`'s secrets with a value, space-separated (heap), for its row. */
char *ocd_dbw_app_secrets_set(sqlite3 *db, uint64_t install);
void ocd_dbw_sb_add(owh_sb *b, const char *s, size_t n);
void ocd_dbw_sb_str(owh_sb *b, const char *s);
void ocd_dbw_sb_fmt(owh_sb *b, const char *fmt, ...);
void ocd_dbw_sb_json(owh_sb *b, const char *s, size_t n);
void ocd_dbw_sb_jstr(owh_sb *b, const char *s);
/* A body's text as an app reads it, a JSON string: mentions as `<@U42>`,
 * `<!here>`, `<!channel>`, `<!everyone>` (WEBHOOKS.md). */
void ocd_dbw_owh_text(sqlite3 *db, owh_sb *b, uint64_t channel_id, const char *body, size_t len);
int ocd_dbw_owh_channel_named(sqlite3 *db, uint64_t channel_id);
/* An app's install among ocd_dbw_owh_wanted's targets: its id with this bit. */
#define OCD_OWH_APP (1ull << 63)
uint64_t *ocd_dbw_owh_wanted(sqlite3 *db, uint64_t channel_id, const char *type, size_t *n);
/* How an event names conversation `channel_id`: 'D' a DM or group DM, else 'C'. */
char ocd_dbw_owh_prefix(sqlite3 *db, uint64_t channel_id);
/* An event's `event_ts` for now: "<seconds>.<microseconds>", into `out`. */
void ocd_dbw_owh_event_ts(char out[32]);
/* A `message` event of `subtype`, by `uid` in `channel_id` (APPS.md §5.1):
 * Slack's words in `text`, then `extra`, JSON fields each led by a comma, or
 * NULL. To whoever takes `message` from that conversation. */
void ocd_dbw_owh_subtype(sqlite3 *db, uint64_t channel_id, uint64_t uid, const char *subtype, const char *text,
                         const char *extra);
/* `uid`'s user object, as `user_change` and `team_join` carry it, in an
 * event of `type` to whoever takes it. */
void ocd_dbw_owh_user_event(sqlite3 *db, uint64_t uid, const char *type);
/* App Home opened (APPS.md §8): to the app whose bot `bot` is, by `uid`, on
 * `tab` ("home" or "messages"), if it subscribed. */
void ocd_dbw_app_home_opened(sqlite3 *db, uint64_t bot, uint64_t uid, const char *tab);
/* Apps' runs and interactions (dbwriter.appcmds.c, dbwriter.appviews.c). Live
 * installs whose commands and blocks may be used: not uninstalled, not
 * stopped, a bot that is on; an in-workspace app's with its runtime on. */
#define OCD_APP_LIVE_INSTALL \
    " i.uninstalled_at_ms=0 AND i.quarantined_at_ms=0 AND (i.type='external' OR i.runtime_enabled=1)" \
    " AND EXISTS(SELECT 1 FROM users b WHERE b.id=i.bot_user_id AND b.disabled=0)"
/* Conversation `ch` as `user` sees it for an app: 0 with its kind ('C' or
 * 'D'), whether public and its name; -1 when they are not in it, or it is
 * encrypted or archived. */
int  ocd_dbw_app_place(sqlite3 *db, uint64_t ch, uint64_t user, char *pfx, int *is_public, char *name, size_t cap);
/* A response_url for `j`'s run (its user, channel, thread; the message of a
 * message shortcut or an interaction): its row and address. 0 or -1. */
int  ocd_dbw_app_mint_response(sqlite3 *db, uint64_t install, const ocd_job *j, uint64_t *row, char *url, size_t cap);
/* A person's handle as the API's `name`. */
void ocd_dbw_app_handle(sqlite3 *db, uint64_t uid, char *out, size_t cap);
/* `value` form-encoded whole as field `name`. */
void ocd_dbw_app_form_one(owh_sb *form, const char *name, const char *value);
/* Whether app bot `bot` may post in `ch` as a response. */
int  ocd_dbw_app_bot_can_post(sqlite3 *db, uint64_t ch, uint64_t bot, int is_public);
/* The person told, in a message only they see, why what they did went nowhere. */
ocd_dbres *ocd_dbw_app_refuse(const ocd_job *j, uint64_t from, const char *fmt, ...);
/* OCD_RES_APP_OPTIONS for an APP_OPTIONS job: the options, or why none. An
 * APP_OPTIONS job's refusal (ocd_dbw_app_refuse) is one of these. */
ocd_dbres *ocd_dbw_app_options_res(const ocd_job *j, const char *options, const char *why);
/* Interactions and views (dbwriter.appviews.c): see OCD_JOB_APP_ACTION. */
ocd_dbres *ocd_dbw_app_action(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_app_view_submit(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_app_view_answer(sqlite3 *db, const ocd_job *j);
ocd_dbres *ocd_dbw_app_home(sqlite3 *db, const ocd_job *j);
/* The views.* methods, from the web API's writer: `bot` of install
 * `install` (named `app_name`) opens, pushes, updates or publishes. Each
 * answers the API's JSON in *answer (heap) and, done, fills `r` as
 * OCD_RES_APP_VIEW's fields for the person it shows to. 0 done, or -1 with
 * the API's error in *answer. */
int ocd_dbw_views_call(sqlite3 *db, int method, uint64_t bot, const struct ocd_webapi_args *args, uint64_t trigger_user,
                       ocd_dbres *r, char **answer);
void ocd_dbw_owh_queue(sqlite3 *db, const uint64_t *ids, size_t n, const char *event);
const char *ocd_dbw_owh_channel_type(sqlite3 *db, uint64_t channel_id);
uint16_t ocd_dbw_channel_group_ids(sqlite3 *db, uint64_t channel_id, uint64_t *out, uint16_t cap);
void ocd_dbw_fill_briefs(sqlite3 *db, ocd_dbres *r);
int ocd_dbw_load_group(sqlite3 *db, uint64_t group_id, ocd_group_row *g);
int ocd_dbw_group_exists(sqlite3 *db, uint64_t group_id);
ocd_dbres *ocd_dbw_read_cursor_result(sqlite3 *db, uint64_t conn_id, uint64_t user_id,
                                    uint64_t channel_id, uint64_t message_id);
void ocd_dbw_thread_row_from(sqlite3_stmt *st, ocd_thread_row *t);
void ocd_dbw_build_thread_one(sqlite3 *db, uint64_t uid, uint64_t root_id, ocd_dbres *r);

#endif /* OCD_DBWRITER_PRIV_H */
