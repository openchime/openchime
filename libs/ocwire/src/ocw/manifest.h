/*
 * An app's manifest (docs/details/APPS.md §3): the one definition of an app,
 * JSON in OpenChime's own schema, whose master is
 * docs/details/app-manifest.schema.json. This is the daemon's validator of it,
 * here because every program of ours reads a manifest: the daemon at install
 * and update, `openchimed --check-app` for a developer, and the clients when
 * they show what an app asks for. It refuses a field it does not know rather
 * than ignore it, and every refusal names the field at fault in words a
 * developer can act on. A change to a rule changes the schema, the cases every
 * validator is held to (tests/test/data/app_manifest_cases.json) and this,
 * together.
 *
 * The event catalog lives here too, with the scope each event needs, so the
 * validator and the daemon's delivery filter (APPS.md §5) read one table.
 */
#ifndef OCW_MANIFEST_H
#define OCW_MANIFEST_H

#include <stddef.h>
#include <stdint.h>

#define OCW_MANIFEST_SCHEMA     1
#define OCW_MANIFEST_MAX_BYTES  (48u * 1024u)   /* a manifest larger is refused unread; it fits one frame */
#define OCW_MANIFEST_ERR_MAX    256             /* room for any refusal's message */

#define OCW_APP_ID_MAX          32
#define OCW_APP_MAX_COMMANDS    25
#define OCW_APP_MAX_SHORTCUTS   10
#define OCW_APP_MAX_EVENTS      32
#define OCW_APP_MAX_REDIRECTS   8
#define OCW_APP_MAX_HOSTS       32
#define OCW_APP_MAX_SECRETS     32
#define OCW_APP_MAX_SCHEDULES   16
#define OCW_APP_MAX_PROVIDERS   8
#define OCW_APP_MAX_DOMAINS     16
#define OCW_APP_SCHEDULE_MIN_S  60              /* the shortest `every` */

typedef enum { OCW_APP_EXTERNAL = 1, OCW_APP_IN_WORKSPACE = 2 } ocw_app_type;
typedef enum { OCW_DELIVERY_NONE = 0, OCW_DELIVERY_HTTP = 1, OCW_DELIVERY_SOCKET = 2 } ocw_app_delivery;

typedef struct {
    char *name;            /* "standup", without the slash */
    char *description;
    char *usage_hint;      /* "" when absent */
    int   channel;         /* 1: resolves only where the app is a member; 0: anywhere */
} ocw_app_command;

typedef struct {
    char *callback_id;
    char *name;
    char *description;
    int   message;         /* 1: from a message's menu; 0: global, from the composer's */
} ocw_app_shortcut;

typedef struct {
    char *name;            /* "PAGER_KEY" */
    char *description;
} ocw_app_secret;

typedef struct {
    char    *name;
    uint32_t every_s;      /* an interval, or 0 for a calendar expression */
    char    *cron;         /* five fields, or NULL */
} ocw_app_schedule;

typedef struct {
    char *id;
    char *name;
    char *authorize_url;
    char *token_url;
    char *scopes;          /* the provider's own scopes, space-separated; "" when none */
} ocw_app_provider;

typedef struct {
    int              schema;
    char            *id;
    char            *name;
    char            *description;
    char            *icon;          /* a path in the package, or NULL */
    char            *version;
    char            *dev_name;
    char            *dev_url;       /* NULL when absent */
    char            *dev_email;     /* NULL when absent */
    ocw_app_type     type;
    char            *scopes;        /* the bot's, normalized: the catalog's order, space-separated */
    char            *user_scopes;   /* oauth_config.scopes.user, normalized: what the app may do as a person who
                                     * approves it (a user token, APPS.md §4); "" when none */
    ocw_app_command  commands[OCW_APP_MAX_COMMANDS];
    int              n_commands;
    ocw_app_shortcut shortcuts[OCW_APP_MAX_SHORTCUTS];
    int              n_shortcuts;
    char            *events[OCW_APP_MAX_EVENTS];
    int              n_events;
    ocw_app_delivery delivery;
    char            *url_events;         /* NULL when absent */
    char            *url_interactivity;
    char            *url_commands;
    char            *redirects[OCW_APP_MAX_REDIRECTS];
    int              n_redirects;
    char            *entry;              /* in-workspace: the module's path */
    char            *hosts[OCW_APP_MAX_HOSTS];
    int              n_hosts;
    ocw_app_secret   secrets[OCW_APP_MAX_SECRETS];
    int              n_secrets;
    ocw_app_schedule schedules[OCW_APP_MAX_SCHEDULES];
    int              n_schedules;
    int              inbound_webhook;
    ocw_app_provider providers[OCW_APP_MAX_PROVIDERS];
    int              n_providers;
    char            *domains[OCW_APP_MAX_DOMAINS];
    int              n_domains;
    char            *blocks;             /* "2026-10", or NULL */
    int              token_rotation;     /* external: its OAuth bot tokens expire and are refreshed */
} ocw_manifest;

/* Check `len` bytes of manifest JSON being brought in (an upload, --check-app,
 * --sign-app) against the schema, and read them into `m`. 0, or -1 with the
 * reason in `err` (naming the field, as "`commands[1].scope` must be ..."),
 * and `m` left empty. On success `m` owns its strings: ocw_manifest_free. */
int  ocw_manifest_check(const char *js, size_t len, ocw_manifest *m, char *err, size_t errcap);
/* The same, of a manifest already stored (an install's, an upload's that is
 * waiting). Three rules came after some of those were taken, and it does not
 * hold them to these, so an app in place goes on working: the text is JSON to
 * the comma, an address has a host name or an IP address, and an email a
 * whole domain. All that ocw_manifest_check takes, this takes. */
int  ocw_manifest_parse(const char *js, size_t len, ocw_manifest *m, char *err, size_t errcap);
void ocw_manifest_free(ocw_manifest *m);

/* The event catalog (APPS.md §5.1). */
size_t      ocw_app_event_count(void);
const char *ocw_app_event_at(size_t i);
int         ocw_app_event_known(const char *name);
/* Whether a token holding `scopes` (space-separated) may receive `event`:
 * its scope is among them, or it needs none. For `message` and the channel
 * events, `kind` narrows it: 'C' a public channel, 'G' a private one, 'D' a
 * DM or group DM, 0 any of them. 1 or 0. */
int         ocw_app_event_allowed(const char *event, char kind, const char *scopes);

/* A five-field calendar expression (minute hour day month weekday; each a
 * `*`, a number, a range, a list, or any of them `/` a step) inside its
 * bounds. 1 or 0. */
int         ocw_cron_valid(const char *expr);

#endif /* OCW_MANIFEST_H */
