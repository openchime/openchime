/* The configuration registry's row (config.h): one per environment variable
 * the daemon reads. The table itself is in config.table.c; config.c reads it,
 * and main.c's --config-reference / --config-env / --check-config print it. */
#ifndef OCD_CONFIG_PRIV_H
#define OCD_CONFIG_PRIV_H

#include <stddef.h>
#include <stdint.h>

#include "ocd/config.h"

typedef enum {
    OCD_CFG_STR,      /* any string; stored as const char* (NULL when unset and no default) */
    OCD_CFG_PATH,     /* a path; OCD_CFG_MUST_EXIST makes it refuse when unreadable */
    OCD_CFG_INT,      /* an integer in [min, max]; stored as int */
    OCD_CFG_U64,      /* an unsigned integer in [min, max]; stored as uint64_t */
    OCD_CFG_BOOL,     /* 1 0 on off true false yes no; stored as int */
    OCD_CFG_ENUM,     /* one of `enums` ("a|b|c"); stored as int, the index */
    OCD_CFG_CUSTOM,   /* `parse` reads it (structured values) */
} ocd_cfg_kind;

typedef enum {
    OCD_CFG_OPERATOR, /* a setting or feature flag an operator decides: the reference's first part */
    OCD_CFG_MANAGED,  /* a managed box's, set only with its ticket; refused without it */
    OCD_CFG_DEV,      /* a development input; refused unless OPENCHIME_MODE=development */
} ocd_cfg_class;

enum {
    OCD_CFG_MUST_EXIST = 1,   /* PATH: must be readable when set */
    OCD_CFG_SECRET     = 2,   /* never printed: a key, a token */
    OCD_CFG_CLIENT     = 4,   /* read by the clients, not the daemon: known so the
                           * name is not "unknown" in a shared environment, and
                           * documented; never stored */
    OCD_CFG_PATTERN    = 8,   /* `name` carries %d; instances 1..`count` */
    OCD_CFG_VISIBLE    = 16,  /* a workspace setting the clients are told, read-only,
                           * on WORKSPACE_SETTINGS: its key is the name without
                           * OPENCHIME_, lower-cased; never with OCD_CFG_SECRET */
};

typedef struct ocd_cfg_row ocd_cfg_row;
struct ocd_cfg_row {
    const char *name;     /* OPENCHIME_… (a printf pattern with %d when OCD_CFG_PATTERN) */
    ocd_cfg_kind    kind;
    ocd_cfg_class   cls;
    const char *group;    /* the reference's heading */
    const char *dflt;     /* as a string, the way an operator would write it; NULL = unset */
    const char *doc;      /* one line */
    int64_t     min, max; /* INT / U64 */
    const char *enums;    /* ENUM: "a|b|c" */
    size_t      off;      /* offset into ocd_config of the stored field */
    int       (*parse)(ocd_config *c, const ocd_cfg_row *r, const char *name, const char *v,
                       char *err, size_t errcap);   /* CUSTOM */
    unsigned    flags;
    int         count;    /* PATTERN: instances 1..count */
};

/* The registry, terminated by a row with a NULL name. */
/* The parsers of the rows that take more than one value (config.c). */
int ocd_cfg_parse_auth(ocd_config *c, const ocd_cfg_row *r, const char *name, const char *v, char *err, size_t errcap);
int ocd_cfg_parse_tls(ocd_config *c, const ocd_cfg_row *r, const char *name, const char *v, char *err, size_t errcap);
int ocd_cfg_parse_s3(ocd_config *c, const ocd_cfg_row *r, const char *name, const char *v, char *err, size_t errcap);
int ocd_cfg_parse_s3_file(ocd_config *c, const ocd_cfg_row *r, const char *name, const char *v, char *err, size_t errcap);
int ocd_cfg_parse_summary(ocd_config *c, const ocd_cfg_row *r, const char *name, const char *v, char *err, size_t errcap);
int ocd_cfg_parse_scim_token(ocd_config *c, const ocd_cfg_row *r, const char *name, const char *v, char *err, size_t errcap);
int ocd_cfg_parse_connect(ocd_config *c, const ocd_cfg_row *r, const char *name, const char *v, char *err, size_t errcap);
int ocd_cfg_parse_sidebar_folder(ocd_config *c, const ocd_cfg_row *r, const char *name, const char *v, char *err, size_t errcap);
int ocd_cfg_parse_token_prefix(ocd_config *c, const ocd_cfg_row *r, const char *name, const char *v, char *err, size_t errcap);
int ocd_cfg_parse_trusted_proxies(ocd_config *c, const ocd_cfg_row *r, const char *name, const char *v, char *err, size_t errcap);
int ocd_cfg_parse_allowed_networks(ocd_config *c, const ocd_cfg_row *r, const char *name, const char *v, char *err, size_t errcap);
int ocd_cfg_parse_window(ocd_config *c, const ocd_cfg_row *r, const char *name, const char *v, char *err, size_t errcap);
int ocd_cfg_parse_quiet(ocd_config *c, const ocd_cfg_row *r, const char *name, const char *v, char *err, size_t errcap);
int ocd_cfg_parse_widget_landing(ocd_config *c, const ocd_cfg_row *r, const char *name, const char *v, char *err, size_t errcap);
int ocd_cfg_parse_widget_hours(ocd_config *c, const ocd_cfg_row *r, const char *name, const char *v, char *err, size_t errcap);
int ocd_cfg_parse_mail_format(ocd_config *c, const ocd_cfg_row *r, const char *name, const char *v, char *err, size_t errcap);
int ocd_cfg_parse_digest_days(ocd_config *c, const ocd_cfg_row *r, const char *name, const char *v, char *err, size_t errcap);
int ocd_cfg_parse_digest_time(ocd_config *c, const ocd_cfg_row *r, const char *name, const char *v, char *err, size_t errcap);

extern const ocd_cfg_row ocd_cfg_table[];

/* Names that were read once and are not any more, each with what to do instead;
 * terminated by a NULL name. Set, they refuse the start with the message. */
typedef struct { const char *name, *instead; } ocd_cfg_removed;
extern const ocd_cfg_removed ocd_cfg_removed_table[];

#endif /* OCD_CONFIG_PRIV_H */
