/*
 * openchimed -- the daemon's configuration (ARCH-26): every environment
 * variable it reads, declared once in the registry (config.table.c), read
 * once at startup by ocd_config_load() into one process-global ocd_config that
 * everything reaches through ocd_config_get(). Nothing else in the daemon
 * calls getenv.
 *
 * The registry is the one source: the loader reads from it, `openchimed
 * --config-reference` prints CONFIG.md's reference from it, `--config-env`
 * prints the packaged environment file from it, and `--check-config` reports
 * the effective value and source of every row. A variable that is not a row
 * does not exist.
 *
 * SMALL. An operator sees settings and feature flags: what to decide, with a
 * value where there is anything to configure. A managed box's rows
 * (OCD_CFG_MANAGED) are refused unless the box is started with its ticket, and
 * the development rows (OCD_CFG_DEV) are refused unless OPENCHIME_MODE is
 * development. What nobody varies is a constant below, in code, not a row.
 *
 * STRICT. A value that does not parse, a value outside its range, a name the
 * registry does not know (a typo, a removed name) or a row that is not this
 * box's to set: each stops the daemon before it opens anything, with one line
 * naming the variable, the value and what is accepted. There is no soft mode;
 * `openchimed --check-config` is how an operator tests a file before a
 * restart. An EMPTY value is unset (the default applies), which is the one
 * leniency, and systemd's own convention.
 *
 * String fields point into the process environment, which the daemon never
 * mutates after loading, or into the loader's own buffers; either is valid for
 * the process lifetime.
 */

#ifndef OCD_CONFIG_H
#define OCD_CONFIG_H

#include <stddef.h>
#include <stdint.h>

#include "ocd/storage.h"    /* ocd_storage_policy */

/* Deployment model (ARCH-76), derived: managed when started with
 * OPENCHIME_MANAGED_TICKET, else self-hosted -- whether or not the box is
 * connected to the OpenChime services, which is each service's own setting. */
typedef enum {
    OCD_DEPLOY_SELF_HOSTED = 0,
    OCD_DEPLOY_MANAGED     = 1,
} ocd_deploy_mode;

/* --- The constants that were once settings -----------------------------------
 * Each is here because nothing in any deployment varies it: the number is the
 * design, and a row would only be a way to get it wrong. */
#define OCD_DEMO_SESSION_TTL_MS (24ull * 60 * 60 * 1000)   /* a demo's sessions: a day */
#define OCD_SESSION_TTL_MS      (30ull * 24 * 60 * 60 * 1000)   /* a session lives 30 days (REQ-181) */
#define OCD_SESSION_IDLE_MS     0ull                            /* and may go unused as long as it lives */
#define OCD_XFER_WORKERS        2       /* threads moving attachment bytes (ARCH-69); each holds a TLS session */
/* How old an object in a managed box's store must be before the sweep may
 * delete it for want of a row naming it: past the replica's 14-day restore
 * window (entrypoint.sh) with room to spare, so no database a restore could
 * bring back still names it. */
#define OCD_BLOB_SWEEP_AGE_MS   (30ull * 24 * 3600 * 1000)
#define OCD_MAX_CONNS_PER_IP    1024    /* connections one address may hold: a large office behind one NAT */
#define OCD_CALL_MAX            10      /* the most people in one call (REQ-305, CALLS.md) */
#define OCD_SEND_RATE_MAX       30u     /* sends one connection may make in SEND_RATE_WINDOW_MS (REQ-190) */
#define OCD_TTS_QUEUE           256     /* renders that may wait */
#define OCD_TTS_IDLE_SECS       300     /* the voice model stays loaded this long with nothing to do */
#define OCD_TTS_GETS_PER_MIN    60      /* AUDIO_GETs one connection may make a minute */
#define OCD_STT_QUEUE           64      /* segments that may wait for the recognizer */
#define OCD_STT_IDLE_SECS       300
#define OCD_STT_SEGS_PER_MIN    60      /* segments one connection may send a minute */
#define OCD_STT_MAX_SECS        30      /* the longest segment: the model's own limit */
#define OCD_STT_WINDOW_SECS     6       /* a longer segment is heard in windows this long at most:
                                        * the model's working memory grows with what it hears at once */
#define OCD_STT_CUT_SEARCH_MS   1500    /* a window ends at the quietest moment this close to its limit */
#define OCD_CLAIM_WAIT_SECS     120     /* how long a managed box's first start waits for central */

/* A direct connection (AUTH.md §8.5), from OPENCHIME_OIDC_CONNECT_<n>:
 * `label=…;issuer=…;client_id=…;secret_file=…;subject=sub|oid;redirect=127.0.0.1|localhost`. */
#define OCD_OIDC_MAX_CONNECT 4
/* Workspace sidebar folders (REQ-234): how many, how many channels each, the
 * longest name, and the longest a folder's setting may be. */
#define OCD_SIDEBAR_FOLDERS          16
#define OCD_SIDEBAR_FOLDER_CHANNELS  64
#define OCD_SIDEBAR_FOLDER_NAME      32
#define OCD_SIDEBAR_FOLDER_SPEC      (OCD_SIDEBAR_FOLDER_NAME + OCD_SIDEBAR_FOLDER_CHANNELS * 66 + 8)

/* OPENCHIME_EMAIL_PROVIDER. */
enum { OCD_EMAIL_NONE = 0, OCD_EMAIL_NULL, OCD_EMAIL_OPENCHIME, OCD_EMAIL_SMTP };

typedef struct {
    char label[64];
    char issuer[256];
    char client_id[256];
    char secret[512];        /* "" for a public client: PKCE alone */
    int  subject_oid;        /* subject=oid: Microsoft's tenant-wide id, as the relay uses */
    int  localhost;          /* redirect=localhost: the provider matches that name */
} ocd_oidc_connect;

enum { OCD_SUMMARY_OFF = 0, OCD_SUMMARY_LOCAL = 1, OCD_SUMMARY_CLOUD = 2 };

/* What the box is for (OPENCHIME_MODE, CONFIG.md "Mode"): the one setting that
 * says a box is not an ordinary deployment. Every build is the same binary. */
typedef enum {
    OCD_MODE_NORMAL      = 0,  /* a deployment: the constants, no development rows */
    OCD_MODE_DEVELOPMENT = 1,  /* the tests and harnesses: the OPENCHIME_DEV_* rows are read */
    OCD_MODE_DEMO        = 2,  /* the public demo workspace */
} ocd_mode;

/* Where the certificate the daemon presents comes from (TLS.md, "Certificates"). */
typedef enum {
    OCD_TLS_SRC_SELF    = 0,   /* its own self-signed certificate, made at first run */
    OCD_TLS_SRC_FILE    = 1,   /* the operator's cert.pem and key.pem in the data directory */
    OCD_TLS_SRC_ACME    = 2,   /* ACME (RFC 8555, TLS-ALPN-01) for the names given */
    OCD_TLS_SRC_CENTRAL = 3,   /* through central, for a name under the service suffix */
} ocd_tls_source;

/* The blob store's S3 backend (ARCH-70), from OPENCHIME_S3; endpoint NULL is
 * local disk. */
typedef struct {
    const char *endpoint, *bucket, *access_key, *secret_key, *region;
    const char *prefix;   /* keys go under <prefix>/ in the bucket; NULL: at its root */
} ocd_s3_config;

typedef struct {
    /* Identity. */
    ocd_mode        mode;                /* OPENCHIME_MODE */
    ocd_deploy_mode deployment_mode;     /* derived (above) */
    const char *workspace_name;         /* "" ⇒ a client derives one from the host */
    const char *demo_terms_url;         /* OPENCHIME_DEMO_TERMS_URL: the demo's terms, "" ⇒ no link */
    int broadcast_mentions;             /* OPENCHIME_BROADCAST_MENTIONS: 0 everyone, 1 admins (and owners), 2 nobody */
    int broadcast_large;                /* OPENCHIME_BROADCAST_LARGE: members from which the rule applies; 0 every channel */
    const char *welcome_message;        /* OPENCHIME_WELCOME_MESSAGE: "" ⇒ none is sent */
    const char *notice_member_joined;   /* OPENCHIME_NOTICE_MEMBER_JOINED: a public channel's name, or "" (off) */
    const char *channel_prefixes;       /* OPENCHIME_CHANNEL_PREFIXES: "prefix:description,...", told to clients; "" (none) */
    const char *notice_channel_created; /* OPENCHIME_NOTICE_CHANNEL_CREATED: likewise */
    int notice_channel_changes;         /* OPENCHIME_NOTICE_CHANNEL_CHANGES: posted in the channel changed */
    const char *default_quiet_hours;    /* OPENCHIME_DEFAULT_QUIET_HOURS: "" ⇒ none (ocd_config_quiet_hours) */
    int read_receipts;                  /* OPENCHIME_READ_RECEIPTS: 0 on, 1 off (REQ-090 seen-by) */
    int members_create_groups;          /* OPENCHIME_MEMBERS_CREATE_GROUPS: members may make groups (REQ-307) */
    const char *workspace_address;      /* OPENCHIME_MANAGED_ADDRESS; "" ⇒ clients keep what they dialled */
    const char *default_channels;       /* OPENCHIME_DEFAULT_CHANNELS: public channel names a new member joins */
    const char *pinned_channels;        /* OPENCHIME_PINNED_CHANNELS: public channel names pinned for everyone */

    /* OPENCHIME_SIDEBAR_FOLDER_<n>: "Name: #a #b", a folder in everyone's
     * sidebar; "" for none. Told to clients resolved (ocd_config_sidebar_folder_set). */
    char        sidebar_folder[OCD_SIDEBAR_FOLDERS][OCD_SIDEBAR_FOLDER_SPEC];
    const char *edit_window;            /* OPENCHIME_EDIT_WINDOW: "" always, "never", or seconds */
    const char *delete_window;          /* OPENCHIME_DELETE_WINDOW: the same, for an author's own delete */

    /* OPENCHIME_DATA_DIR and its layout: everything the daemon keeps, under one
     * directory, at fixed names. */
    const char *data_dir;
    char db_path[1024], blob_dir[1024], tls_cert[1024], tls_key[1024], factor_key_file[1024];

    /* Ports. The call relay's UDP socket is on proto_port too (AUDIO.md §4). */
    int proto_port;
    int health_port;                    /* 0: no plaintext listener */

    /* The audio relay as clients reach it, where a front door maps it
     * (AUDIO.md §4; managed rows). */
    int     audio_advertise_port;       /* 0: the bound one */
    uint8_t audio_token_prefix[16];
    size_t  audio_token_prefix_len;

    int         max_users;              /* OPENCHIME_MANAGED_MAX_USERS; 0 = unlimited */
    const char *trusted_proxies;        /* peers whose PROXY v2 header is believed; NULL = none */
    const char *allowed_networks;       /* client addresses the TLS port serves (REQ-192); NULL or "" = all */
    const char *extra_ca;               /* PEM roots added to the built-in ones; NULL = none */

    ocd_s3_config      s3;               /* endpoint NULL: local disk under data_dir/blobs */
    ocd_storage_policy storage;          /* the maintenance pass's constants */
    uint64_t          sched_tick_ms;    /* the scheduled-send sweep: 15 s */

    /* Auth (OPENCHIME_AUTH): which sources are on. */
    int auth_local, auth_relay;
    int local_mfa;                      /* OPENCHIME_MFA: 0 off, 1 optional, 2 required */
    int custom_emoji_add;               /* OPENCHIME_CUSTOM_EMOJI_ADD: 0 everyone, 1 admins (and owners) */
    struct {
        const char *audience;           /* OPENCHIME_MANAGED_AUDIENCE: registered with central */
        const char *pubkey;             /* OPENCHIME_MANAGED_RELAY_KEY: a pinned floor under the published keys; "" none */
        const char *allow;              /* OPENCHIME_JOIN */
    } oidc;
    ocd_oidc_connect connect[OCD_OIDC_MAX_CONNECT];   /* direct connections, in order */
    int             n_connect;

    /* The OpenChime services (ARCH-84/85): the connection, then each service. */
    struct { const char *url, *ticket; } enroll;
    struct { const char *url; int on; } push;   /* OPENCHIME_PUSH, OPENCHIME_PUSH_URL */
    int invite_mail;                    /* REQ-280; needs an active enrollment, or the smtp provider */
    /* Email (REQ-280, EMAIL.md): the provider, the workspace's two switches, and
     * what a member who chose nothing has -- `delay_min`, `digest_days` (bit 0
     * Sunday) and `digest_min`. With smtp, the relay and how it is signed in to. */
    struct {
        int provider;                   /* OCD_EMAIL_NONE... */
        int mentions, digest, delay, delay_min, digest_days, digest_min;
        const char *digest_days_text, *digest_time_text;   /* as they were written, which clients are told */
        const char *smtp_host, *smtp_user, *smtp_password, *from, *links;
        int smtp_port, smtp_tls;
        int oauth;                      /* 0 none, 1 google, 2 microsoft */
        const char *oauth_client, *oauth_secret;
    } email;
    /* Mail in (EMAIL.md §10). */
    struct {
        int central, external;          /* central receives it; conversations with people outside */
        const char *format, *authserv, *webhook_secret;
        const char *imap_host, *imap_user, *imap_password, *imap_folder, *imap_done;
        int imap_port, imap_tls;
    } mail;
    int webhook_forwarding;             /* webhooks through central (hookfwd.h); needs an active enrollment */

    /* The certificate's source (OPENCHIME_TLS), and for ACME its names, CA and contact. */
    struct {
        ocd_tls_source source;
        int           given;            /* set by the operator, not defaulted */
        const char   *names;            /* comma-separated DNS names, or NULL */
        const char   *directory;        /* the ACME directory URL */
        const char   *email;            /* ACME contact, or NULL */
    } tls_src;

    /* The speech features: built in and on by default (ARCH-111/112); their
     * data is found as every build's is (tts_data.h). */
    struct { int enabled; } tts, stt;
    /* The export of a video message as H.264 + MP3 (ARCH-135), in a build that
     * carries it: OPENCHIME_H264_EXPORT, off unless the operator holds the
     * licence turning it on needs. */
    struct { int enabled; } export_h264;
    /* Recording calls (CALLS.md §8), in a build that carries it: on unless an
     * admin turned it off; recordings kept `days` (0: as long as the call is)
     * and held to `max_mb` megabytes in all (0: no cap). */
    struct { int enabled; int days; uint64_t max_mb; } call_recording;
    /* The MCP endpoint (docs/details/MCP.md): OPENCHIME_MCP, off unless turned
     * on; each agent token's budget, `per_minute` calls refilled continuously
     * up to `burst`. */
    /* connections: people may connect their own AI clients (AUTH.md §8.13). */
    struct { int enabled; int per_minute; int burst; int connections; } mcp;
    /* The HTTP API (docs/details/API.md): OPENCHIME_API, on unless turned off;
     * each agent token's reads, searches and posts a minute, each its own
     * budget, refilled continuously up to a minute's worth. */
    struct { int enabled; int reads; int searches; int posts; } api;
    struct { int runtime; int heap_mb; } apps;     /* in-workspace apps' runtime (apprt.h) */
    /* OPENCHIME_SCIM_TOKEN: the bearer token an identity provider provisions
     * accounts with at /scim/v2/ (AUTH.md §8.14); NULL, the endpoint is off. */
    const char *scim_token;

    /* The web widget (WEB-WIDGET.md): on; the sites allowed to embed it,
     * exact origins separated by spaces or commas; the public channel its
     * chats land in, by name; who answers them, a user group's handle or
     * people's names; "thread", or "channel:<pattern>" for a private channel
     * a chat; the hours it is answered in; the days an idle chat is kept; who
     * may say who a visitor is -- a token's issuer, audience and key set (its
     * path, and once validated the document read from it at start) -- and the
     * webhook that vouches for a name a visitor gave, with its key. */
    struct { int enabled; const char *origins, *channel, *answerers, *landing, *hours; int idle_days;
             const char *jwt_issuer, *jwt_audience, *jwks, *jwks_doc, *verify_url, *verify_secret; } widget;
    /* Send-time data-loss prevention (REQ-277, DLP.md): the endpoint content
     * goes to before it is stored; `url` NULL is off. `central` once validated:
     * the endpoint is at OPENCHIME_ENROLL_URL's origin and the enrollment key
     * signs. `failure` 0 closed, 1 open; `e2e` 0 allow, 1 refuse. */
    struct { const char *url, *secret, *ca; int failure, timeout_ms, file_timeout_ms, max_file_mb, e2e, central; } dlp;
    int retention_days;                 /* OPENCHIME_RETENTION_DAYS: messages older are deleted (REQ-250); 0 keeps them */
    int legal_hold;                     /* OPENCHIME_LEGAL_HOLD: retention and reclaiming suspended, originals kept (REQ-252) */
    int file_recovery_days;             /* OPENCHIME_FILE_RECOVERY_DAYS: a deleted message's files kept to restore (REQ-052) */
    /* Summaries (REQ-310, ARCH-116): OPENCHIME_SUMMARY is off, local or
     * cloud:<url>,<model>; OPENCHIME_SUMMARY_API_KEY is the hosted API's key. */
    struct { int mode; const char *url, *model, *api_key; } summary;
    uint64_t max_video_size;            /* OPENCHIME_MAX_VIDEO_SIZE: a video message's cap, sent to clients (REQ-164) */
    int      heavy_memory_mb;           /* OPENCHIME_HEAVY_MEMORY_MB: the heavy work's budget, 0 for 60% of the machine */
    /* Image previews (ARCH-137): made at upload unless turned off; each rung's
     * box (the longer side, px), and the decode's byte cap, pixel cap and time
     * limit. CONFIG.md, "Image previews". */
    struct { int enabled; int inline_px, expanded_px; uint64_t max_bytes, max_pixels; } previews;

    /* Development mode only (OPENCHIME_DEV_*). In any other mode these are the
     * constants and the variables refuse the start. */
    int call_max;                       /* OCD_CALL_MAX unless OPENCHIME_DEV_CALL_MAX */
    int feed_interval_min;              /* OPENCHIME_FEED_INTERVAL_MIN: a channel's feeds are fetched so often */
    int file_page;                      /* the wire's maximum unless OPENCHIME_DEV_FILE_PAGE */
    int max_conns_per_ip;               /* OCD_MAX_CONNS_PER_IP unless OPENCHIME_DEV_CONNS_PER_IP */
    int send_rate_max;                  /* sends per 3 s per connection; 30 unless OPENCHIME_DEV_SEND_RATE (0: no cap) */
    struct {
        const char *users;              /* OPENCHIME_DEV_USERS: accounts made at first start */
        int         loopback;           /* OPENCHIME_DEV_LOOPBACK: listen on 127.0.0.1 only */
        int         test_hooks;         /* OPENCHIME_DEV_TEST_HOOKS (harness and test builds): answer SYNC */
        uint64_t    harness_wall_ms;    /* OPENCHIME_HARNESS_WALL_MS (harness build): the wall clock held there */
        const char *harness_seed;       /* OPENCHIME_HARNESS_SEED (harness build): what its random bytes are made from */
    } dev;
    /* The harness's stand-ins (harness and test builds, TESTING.md §2.2c):
     * OPENCHIME_DEV_HARNESS_*. Zero and NULL in every other build. */
    struct {
        int         speech;             /* OPENCHIME_DEV_HARNESS_SPEECH: the fixed read-aloud and voice-input engines */
        const char *speech_data;        /* OPENCHIME_DEV_HARNESS_SPEECH_DATA: their data directory */
        const char *stt_say;            /* OPENCHIME_DEV_HARNESS_STT_SAY: what the fixed recognizer hears, '|' between */
        const char *summary_origin;     /* OPENCHIME_DEV_HARNESS_SUMMARY_ORIGIN: where the local model is fetched */
        const char *summary_pins;       /* OPENCHIME_DEV_HARNESS_SUMMARY_PINS: what it is checked against */
        const char *resolve;            /* OPENCHIME_DEV_HARNESS_RESOLVE: name=address,... for the outbound resolver */
        const char *load;               /* OPENCHIME_DEV_HARNESS_LOAD: the machine's load as the summary gate reads it */
        const char *web;                /* OPENCHIME_DEV_HARNESS_WEB: the folder the web client's files are looked for in */
    } harness;
} ocd_config;

/* Why a load stopped, as a kind and the names involved -- what a test or a
 * tool reads, where `err` is the operator's sentence and may be reworded. */
typedef enum {
    OCD_CFGF_OK = 0,
    OCD_CFGF_BAD_VALUE,      /* `name`'s value does not parse, is out of range, or is unusable */
    OCD_CFGF_UNKNOWN,        /* `name` is no row; `other` the nearest row's name, or "" */
    OCD_CFGF_REMOVED,        /* `name` was a setting and is no longer read */
    OCD_CFGF_DEV_ONLY,       /* `name` is a development row and the mode is not development */
    OCD_CFGF_MANAGED_ONLY,   /* `name` is central's, and there is no ticket */
    OCD_CFGF_NEEDS,          /* `name`'s value needs `other` set (or set otherwise) as well */
} ocd_cfg_fault_kind;

typedef struct {
    ocd_cfg_fault_kind kind;
    char name[64];         /* the variable at fault */
    char other[64];        /* the related variable, or "" */
} ocd_cfg_fault;

/* The last ocd_config_load's fault: kind OCD_CFGF_OK after a load that succeeded. */
const ocd_cfg_fault *ocd_config_fault(void);

/* Load the daemon config from the environment into the process-global singleton.
 * Returns 0 on success; on any misconfiguration returns -1 and writes the
 * reason into `err` (up to `errcap`): the variable, the value and what is
 * accepted. Call once, early in main(), before any subsystem reads
 * ocd_config_get(). Loading again replaces the previous load. */
int ocd_config_load(char *err, size_t errcap);

/* The loaded config. Valid after a successful ocd_config_load(); before that, all
 * fields are zero (deployment_mode = self-hosted, pointers NULL). */
const ocd_config *ocd_config_get(void);

/* "self-hosted" | "managed" -- for logs. */
const char *ocd_deploy_mode_name(ocd_deploy_mode m);

/* "normal" | "development" | "demo" -- for logs and --check-config. */
const char *ocd_mode_name(ocd_mode m);

/* --- The command line's views of the registry (main.c) --------------------- */

/* Apply a systemd-style EnvironmentFile (NAME=value lines, `#` comments, single
 * or double quotes stripped, no expansion) to this process's environment, so a
 * following ocd_config_load() reads it. Returns 0, or -1 with `err` set, which
 * names the line. Records which names the file set, for the report. */
int ocd_config_apply_env_file(const char *path, char *err, size_t errcap);

/* Print every row's effective value and its source (default, environment, file)
 * to `out`, after a load; secrets are shown as `(set)`. */
void ocd_config_report(void *out /* FILE* */);
/* The workspace settings clients are told (OCD_CFG_VISIBLE rows), read-only: the
 * i-th one's key and effective value. Returns 1, or 0 past the last. */
int ocd_config_visible(size_t i, char *key, size_t kcap, char *val, size_t vcap);
/* OPENCHIME_PINNED_CHANNELS as clients are told it: the channels' ids,
 * comma-separated, in order, resolved once at start (the writer's). */
#define OCD_PINNED_MAX 12
void ocd_config_pinned_ids_set(const char *ids);
/* A message window's value (OPENCHIME_EDIT_WINDOW's form) in milliseconds: -1
 * for always, 0 for never, else the window. */
int64_t ocd_config_window_ms(const char *v);
/* An OPENCHIME_DEFAULT_QUIET_HOURS value, read: 1 and its OCW_DND_* mode and
 * allowed window in minutes from midnight, or 0 when it is empty or malformed.
 * The clients read the same value, told it as `default_quiet_hours`. */
int ocd_config_quiet_hours(const char *v, int *mode, int *start_min, int *end_min);

/* CONFIG.md's reference section, as markdown, from the registry. */
void ocd_config_print_reference(void *out /* FILE* */);

/* The packaged environment file, from the registry: every operator row,
 * commented, at its default. */
void ocd_config_print_env_template(void *out /* FILE* */);

/* Folder `i` (0-based) as clients are told it, "Name:id,id,...", once the
 * writer has resolved its channels at start; "" when it has none. */
void ocd_config_sidebar_folder_set(int i, const char *resolved);

/* Whether two http(s) URLs share an origin: scheme, host (any case) and port. */
int ocd_cfg_same_origin(const char *a, const char *b);

#endif /* OCD_CONFIG_H */
