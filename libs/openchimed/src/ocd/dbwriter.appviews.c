/* The writer: interactions with apps' blocks and their views
 * (docs/details/APPS.md §7.2) -- a button pressed or an option chosen on a
 * message, a modal or the Home tab, made the `block_actions` payload the app
 * is sent; a modal submitted (`view_submission`) or closed (`view_closed`),
 * and what the app's acknowledgement asks (`errors`, `update`, `push`,
 * `clear`); the views.* methods; and the Home tab a person opens. */

#include "ocd/dbwriter.priv.h"
#include "ocd/auth.h"           /* ocd_rand_bytes */
#include "ocd/webapi.h"
#include "oct/blocks.h"
#include "oct/json.h"

#include <ctype.h>

#define STACK_MAX 3             /* modals in a stack, as Slack's */
#define VIEW_KEEP_MS (24ull * 3600ull * 1000ull)   /* a modal left open longer is forgotten */

static const char *col(sqlite3_stmt *st, int i) {
    const char *t = (const char *)sqlite3_column_text(st, i);
    return t ? t : "";
}

/* What an app is to the person it shows to. */
typedef struct {
    uint64_t install, bot;
    char     app_key[64], name[96], delivery[8], url[512], secret_hex[65];
    int      socket, inws;
} app_target;

/* Install `install`, live, and where its interactions go. 0, or -1. */
static int target_of(sqlite3 *db, uint64_t install, uint64_t bot, app_target *t) {
    memset(t, 0, sizeof *t);
    sqlite3_stmt *st = NULL;
    int ok = -1;
    if (sqlite3_prepare_v2(db, "SELECT i.id, i.bot_user_id, i.app_key, i.name, i.delivery, i.interactivity_url, i.signing_secret,"
                               " i.type='in-workspace'"
                               " FROM app_installs i WHERE (?1=0 OR i.id=?1) AND (?2=0 OR i.bot_user_id=?2) AND" OCD_APP_LIVE_INSTALL ";",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)install);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)bot);
        if ((install || bot) && sqlite3_step(st) == SQLITE_ROW) {
            t->install = (uint64_t)sqlite3_column_int64(st, 0);
            t->bot = (uint64_t)sqlite3_column_int64(st, 1);
            snprintf(t->app_key, sizeof t->app_key, "%s", col(st, 2));
            snprintf(t->name, sizeof t->name, "%s", col(st, 3));
            snprintf(t->delivery, sizeof t->delivery, "%s", col(st, 4));
            snprintf(t->url, sizeof t->url, "%s", col(st, 5));
            if (sqlite3_column_bytes(st, 6) == 32) {
                const uint8_t *k = sqlite3_column_blob(st, 6);
                for (int i = 0; i < 32; i++) snprintf(t->secret_hex + 2 * i, 3, "%02x", k[i]);
            }
            t->inws = sqlite3_column_int(st, 7);
            t->socket = t->inws || strcmp(t->delivery, "socket") == 0;   /* the runtime is handed what a socket is */
            ok = 0;
        }
    }
    sqlite3_finalize(st);
    return ok;
}

/* A stored view. */
typedef struct {
    uint64_t id, install, user, root, previous;
    char     type[8], hash[48], *json, *external_id;
} view_row;

static void view_row_free(view_row *v) { free(v->json); free(v->external_id); memset(v, 0, sizeof *v); }

static int view_load(sqlite3 *db, uint64_t id, view_row *v) {
    memset(v, 0, sizeof *v);
    sqlite3_stmt *st = NULL;
    int ok = -1;
    if (sqlite3_prepare_v2(db, "SELECT id, install_id, user_id, root_id, previous_id, type, hash, view, external_id"
                               " FROM app_views WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            v->id = (uint64_t)sqlite3_column_int64(st, 0);
            v->install = (uint64_t)sqlite3_column_int64(st, 1);
            v->user = (uint64_t)sqlite3_column_int64(st, 2);
            v->root = (uint64_t)sqlite3_column_int64(st, 3);
            v->previous = (uint64_t)sqlite3_column_int64(st, 4);
            snprintf(v->type, sizeof v->type, "%s", col(st, 5));
            snprintf(v->hash, sizeof v->hash, "%s", col(st, 6));
            v->json = strdup(col(st, 7));
            if (sqlite3_column_type(st, 8) != SQLITE_NULL) v->external_id = strdup(col(st, 8));
            ok = v->json ? 0 : -1;
        }
    }
    sqlite3_finalize(st);
    if (ok) view_row_free(v);
    return ok;
}

static void new_hash(char out[48]) {
    uint8_t r[6] = { 0 };
    (void)ocd_rand_bytes(r, sizeof r);
    snprintf(out, 48, "%llu.%02x%02x%02x%02x%02x%02x", (unsigned long long)(dbw_now_ms() / 1000), r[0], r[1], r[2], r[3], r[4], r[5]);
}

static void exec_id(sqlite3 *db, const char *sql, uint64_t a) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)a);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
}

/* The view the app is sent: its own JSON with the fields the platform adds
 * -- id, team, state, hash, the stack's root and previous view, the app and
 * its bot. `state` the inputs' values object, or NULL. */
static void view_json(sqlite3 *db, owh_sb *b, const view_row *v, uint64_t bot, const char *state) {
    char team[64];
    ocd_dbw_team_id(db, team, sizeof team);
    ocd_dbw_sb_fmt(b, "{\"id\":\"V%llu\",\"team_id\":", (unsigned long long)v->id);
    ocd_dbw_sb_jstr(b, team);
    ocd_dbw_sb_str(b, ",\"state\":{\"values\":");
    ocd_dbw_sb_str(b, state && state[0] ? state : "{}");
    ocd_dbw_sb_str(b, "},\"hash\":");
    ocd_dbw_sb_jstr(b, v->hash);
    if (v->root) ocd_dbw_sb_fmt(b, ",\"root_view_id\":\"V%llu\"", (unsigned long long)v->root);
    else ocd_dbw_sb_str(b, ",\"root_view_id\":null");
    if (v->previous) ocd_dbw_sb_fmt(b, ",\"previous_view_id\":\"V%llu\"", (unsigned long long)v->previous);
    else ocd_dbw_sb_str(b, ",\"previous_view_id\":null");
    ocd_dbw_sb_fmt(b, ",\"app_id\":\"A%llu\",\"bot_id\":\"B%llu\",\"app_installed_team_id\":", (unsigned long long)v->install,
                   (unsigned long long)bot);
    ocd_dbw_sb_jstr(b, team);
    /* The app's own object, without its brace, and without the fields above
     * it may have echoed. */
    oct_json d;
    int parsed = v->json && oct_json_parse(&d, v->json, strlen(v->json)) == 0;
    if (parsed && d.n > 0 && d.t[0].type == JSMN_OBJECT) {
        int k = 1;
        for (int m = 0; m < d.t[0].size; m++) {
            int val = k + 1;
            char key[32] = "";
            size_t kl = (size_t)(d.t[k].end - d.t[k].start);
            if (kl < sizeof key) { memcpy(key, v->json + d.t[k].start, kl); key[kl] = '\0'; }
            static const char *const OURS[] = { "id", "team_id", "state", "hash", "root_view_id", "previous_view_id", "app_id",
                                                "bot_id", "app_installed_team_id", NULL };
            int ours = 0;
            for (int o = 0; OURS[o]; o++) if (!strcmp(key, OURS[o])) ours = 1;
            if (!ours) {
                /* from the key's opening quote to the value's end (a string's
                 * token ends inside its closing quote) */
                size_t from = (size_t)d.t[k].start - 1;
                size_t to = (size_t)d.t[val].end + (d.t[val].type == JSMN_STRING ? 1 : 0);
                ocd_dbw_sb_str(b, ",");
                ocd_dbw_sb_add(b, v->json + from, to - from);
            }
            k = oct_json_skip(&d, val);
        }
    }
    if (parsed) oct_json_free(&d);
    ocd_dbw_sb_str(b, "}");
}

/* ---- an element's value, as the app reads it -------------------------------------- */

static const oct_bk_option *opt_of(const oct_bk_el *e, const char *value, size_t n) {
    for (size_t k = 0; k < e->n_opts; k++)
        if (e->opts[k].value && strlen(e->opts[k].value) == n && !memcmp(e->opts[k].value, value, n)) return &e->opts[k];
    return NULL;
}

static void option_json(owh_sb *b, const oct_bk_option *o, const char *value, size_t n) {
    ocd_dbw_sb_str(b, "{\"text\":{\"type\":\"plain_text\",\"text\":");
    if (o) ocd_dbw_sb_jstr(b, o->text ? o->text : "");
    else ocd_dbw_sb_json(b, value, n);
    ocd_dbw_sb_str(b, ",\"emoji\":true},\"value\":");
    ocd_dbw_sb_json(b, value, n);
    ocd_dbw_sb_str(b, "}");
}

/* An id as the API writes it: `kinds` its letters (U a person; C, D, G a
 * conversation), digits after. */
static int id_ok(const char *s, size_t n, const char *kinds) {
    if (n < 2 || n > 21 || !strchr(kinds, s[0])) return 0;
    for (size_t i = 1; i < n; i++) if (!isdigit((unsigned char)s[i])) return 0;
    return 1;
}

static int date_ok(const char *s, size_t n) {
    if (n != 10) return 0;
    for (size_t i = 0; i < 10; i++) if (i == 4 || i == 7 ? s[i] != '-' : !isdigit((unsigned char)s[i])) return 0;
    int m = (s[5] - '0') * 10 + (s[6] - '0'), d = (s[8] - '0') * 10 + (s[9] - '0');
    return m >= 1 && m <= 12 && d >= 1 && d <= 31;
}
static int time_ok(const char *s, size_t n) {
    return n == 5 && isdigit((unsigned char)s[0]) && isdigit((unsigned char)s[1]) && s[2] == ':' && isdigit((unsigned char)s[3]) &&
           isdigit((unsigned char)s[4]) && (s[0] - '0') * 10 + (s[1] - '0') < 24 && (s[3] - '0') * 10 + (s[4] - '0') < 60;
}

/* The fields of element `e` set to `value` (values one a line) -- after its
 * `type` and before the rest -- as a block_actions action or a view's state
 * has them. 0, or -1 when the value is not one it can have. */
static int value_fields(owh_sb *b, const oct_bk_el *e, const char *value) {
    const char *v = value ? value : "";
    size_t n = strlen(v);
    switch (e->type) {
    case OCT_EL_BUTTON:
        if (e->value) { ocd_dbw_sb_str(b, ",\"value\":"); ocd_dbw_sb_jstr(b, e->value); }
        ocd_dbw_sb_str(b, ",\"text\":{\"type\":\"plain_text\",\"text\":");
        ocd_dbw_sb_jstr(b, e->text ? e->text : "");
        ocd_dbw_sb_str(b, ",\"emoji\":true}");
        if (e->style == OCT_EL_STYLE_PRIMARY) ocd_dbw_sb_str(b, ",\"style\":\"primary\"");
        if (e->style == OCT_EL_STYLE_DANGER) ocd_dbw_sb_str(b, ",\"style\":\"danger\"");
        return 0;
    case OCT_EL_STATIC_SELECT: case OCT_EL_EXTERNAL_SELECT: case OCT_EL_OVERFLOW:
    case OCT_EL_CHECKBOXES: case OCT_EL_RADIO_BUTTONS: {
        int many = e->multi || e->type == OCT_EL_CHECKBOXES;
        int ext = e->type == OCT_EL_EXTERNAL_SELECT;
        if (!many) {
            if (!n) { ocd_dbw_sb_str(b, ",\"selected_option\":null"); return 0; }
            const oct_bk_option *o = opt_of(e, v, n);
            if (!o && !ext) return -1;
            ocd_dbw_sb_str(b, ",\"selected_option\":");
            option_json(b, o, v, n);
            return 0;
        }
        ocd_dbw_sb_str(b, ",\"selected_options\":[");
        int first = 1;
        size_t count = 0;
        for (const char *p = v; *p; ) {
            const char *eol = strchr(p, '\n');
            size_t k = eol ? (size_t)(eol - p) : strlen(p);
            if (k) {
                const oct_bk_option *o = opt_of(e, p, k);
                if (!o && !ext) return -1;
                if (!first) ocd_dbw_sb_str(b, ",");
                option_json(b, o, p, k);
                first = 0;
                count++;
            }
            if (!eol) break;
            p = eol + 1;
        }
        if (e->max_selected && count > e->max_selected) return -1;
        ocd_dbw_sb_str(b, "]");
        return 0;
    }
    case OCT_EL_USERS_SELECT: case OCT_EL_CONVERSATIONS_SELECT: case OCT_EL_CHANNELS_SELECT: {
        const char *kinds = e->type == OCT_EL_USERS_SELECT ? "U" : e->type == OCT_EL_CHANNELS_SELECT ? "C" : "CDG";
        const char *one = e->type == OCT_EL_USERS_SELECT ? "selected_user" : e->type == OCT_EL_CHANNELS_SELECT ? "selected_channel"
                        : "selected_conversation";
        if (!e->multi) {
            if (n && !id_ok(v, n, kinds)) return -1;
            ocd_dbw_sb_fmt(b, ",\"%s\":", one);
            if (n) ocd_dbw_sb_json(b, v, n);
            else ocd_dbw_sb_str(b, "null");
            return 0;
        }
        ocd_dbw_sb_fmt(b, ",\"%ss\":[", one);
        int first = 1;
        for (const char *p = v; *p; ) {
            const char *eol = strchr(p, '\n');
            size_t k = eol ? (size_t)(eol - p) : strlen(p);
            if (k) {
                if (!id_ok(p, k, kinds)) return -1;
                if (!first) ocd_dbw_sb_str(b, ",");
                ocd_dbw_sb_json(b, p, k);
                first = 0;
            }
            if (!eol) break;
            p = eol + 1;
        }
        ocd_dbw_sb_str(b, "]");
        return 0;
    }
    case OCT_EL_DATEPICKER:
        if (n && !date_ok(v, n)) return -1;
        ocd_dbw_sb_str(b, ",\"selected_date\":");
        if (n) ocd_dbw_sb_json(b, v, n); else ocd_dbw_sb_str(b, "null");
        return 0;
    case OCT_EL_TIMEPICKER:
        if (n && !time_ok(v, n)) return -1;
        ocd_dbw_sb_str(b, ",\"selected_time\":");
        if (n) ocd_dbw_sb_json(b, v, n); else ocd_dbw_sb_str(b, "null");
        return 0;
    case OCT_EL_DATETIMEPICKER:
        for (size_t i = 0; i < n; i++) if (!isdigit((unsigned char)v[i]) || i > 11) return -1;
        ocd_dbw_sb_str(b, ",\"selected_date_time\":");
        if (n) ocd_dbw_sb_add(b, v, n); else ocd_dbw_sb_str(b, "null");
        return 0;
    case OCT_EL_PLAIN_TEXT_INPUT: case OCT_EL_EMAIL_INPUT: case OCT_EL_URL_INPUT: case OCT_EL_NUMBER_INPUT: {
        size_t chars = 0;
        for (size_t i = 0; i < n; i++) if (((unsigned char)v[i] & 0xC0) != 0x80) chars++;
        if ((e->max_length && chars > e->max_length) || (n && e->min_length && chars < e->min_length)) return -1;
        if (e->type == OCT_EL_NUMBER_INPUT && n) {
            char *end = NULL;
            double x = strtod(v, &end);
            if (end != v + n || (!e->decimal && memchr(v, '.', n)) || (e->min && x < strtod(e->min, NULL)) ||
                (e->max && x > strtod(e->max, NULL))) return -1;
        }
        if (e->type == OCT_EL_URL_INPUT && n && strncmp(v, "https://", 8) && strncmp(v, "http://", 7)) return -1;
        if (e->type == OCT_EL_EMAIL_INPUT && n && !memchr(v, '@', n)) return -1;
        ocd_dbw_sb_str(b, ",\"value\":");
        if (n) ocd_dbw_sb_json(b, v, n); else ocd_dbw_sb_str(b, "null");
        return 0;
    }
    case OCT_EL_FILE_INPUT:
        /* Files a person names here are their own uploads, by id. */
        ocd_dbw_sb_str(b, ",\"files\":[");
        {
            int first = 1;
            for (const char *p = v; *p; ) {
                const char *eol = strchr(p, '\n');
                size_t k = eol ? (size_t)(eol - p) : strlen(p);
                if (k) {
                    if (!id_ok(p, k, "F")) return -1;
                    ocd_dbw_sb_str(b, first ? "{\"id\":" : ",{\"id\":");
                    ocd_dbw_sb_json(b, p, k);
                    ocd_dbw_sb_str(b, "}");
                    first = 0;
                }
                if (!eol) break;
                p = eol + 1;
            }
        }
        ocd_dbw_sb_str(b, "]");
        return 0;
    case OCT_EL_FEEDBACK_BUTTONS:
        /* The value of the button pressed: the positive's or the negative's. */
        if (e->disabled) return -1;
        for (size_t i = 0; i < e->n_opts; i++)
            if (e->opts[i].value && strlen(e->opts[i].value) == n && !memcmp(e->opts[i].value, v, n)) {
                ocd_dbw_sb_str(b, ",\"value\":");
                ocd_dbw_sb_json(b, v, n);
                return 0;
            }
        return -1;
    case OCT_EL_ICON_BUTTON:
        /* Its own value; one the client names must be it. */
        if (e->disabled || (n && (!e->value || strlen(e->value) != n || memcmp(e->value, v, n)))) return -1;
        if (e->value) { ocd_dbw_sb_str(b, ",\"value\":"); ocd_dbw_sb_jstr(b, e->value); }
        ocd_dbw_sb_str(b, ",\"text\":{\"type\":\"plain_text\",\"text\":");
        ocd_dbw_sb_jstr(b, e->text ? e->text : "");
        ocd_dbw_sb_str(b, ",\"emoji\":true}");
        return 0;
    case OCT_EL_RICH_TEXT_INPUT:
        /* The words given, as a rich text block of one section. */
        if (e->disabled && n) return -1;
        ocd_dbw_sb_str(b, ",\"rich_text_value\":{\"type\":\"rich_text\",\"elements\":[");
        if (n) {
            ocd_dbw_sb_str(b, "{\"type\":\"rich_text_section\",\"elements\":[{\"type\":\"text\",\"text\":");
            ocd_dbw_sb_json(b, v, n);
            ocd_dbw_sb_str(b, "}]}");
        }
        ocd_dbw_sb_str(b, "]}");
        return 0;
    default:
        return -1;
    }
}

/* A block's id, or the one the platform gives it: its place. */
static void block_id_of(const oct_bk_block *b, size_t i, char *out, size_t cap) {
    if (b->block_id && b->block_id[0]) snprintf(out, cap, "%s", b->block_id);
    else snprintf(out, cap, "b%zu", i);
}
static void action_id_of(const oct_bk_el *e, size_t bi, int el, char *out, size_t cap) {
    if (e->action_id && e->action_id[0]) snprintf(out, cap, "%s", e->action_id);
    else snprintf(out, cap, "a%zu.%d", bi, el);
}

/* Element `el` of top-level block `block` (oct_blocks_el_at: inside a
 * container, a carousel or a layout, counted in reading order), and the
 * block that holds it. */
static const oct_bk_el *el_at(const oct_bk_doc *d, size_t block, int el, const oct_bk_block **holder) {
    return oct_blocks_el_at(d, block, el, holder);
}

/* Whether user `u` may press `e`: an icon button shown only to some is
 * pressed only by them. */
static int may_press(const oct_bk_el *e, uint64_t u) {
    if (!e || e->type != OCT_EL_ICON_BUTTON || !e->n_visible) return 1;
    char id[32];
    snprintf(id, sizeof id, "U%llu", (unsigned long long)u);
    for (size_t i = 0; i < e->n_visible; i++) if (e->visible[i] && !strcmp(e->visible[i], id)) return 1;
    return 0;
}

static void put_team_user(sqlite3 *db, owh_sb *js, uint64_t user, uint64_t install) {
    char team[64], uname[160];
    ocd_dbw_team_id(db, team, sizeof team);
    ocd_dbw_app_handle(db, user, uname, sizeof uname);
    ocd_dbw_sb_str(js, "\"team\":{\"id\":"); ocd_dbw_sb_jstr(js, team);
    ocd_dbw_sb_str(js, ",\"domain\":"); ocd_dbw_sb_jstr(js, team);
    ocd_dbw_sb_fmt(js, "},\"user\":{\"id\":\"U%llu\",\"username\":", (unsigned long long)user);
    ocd_dbw_sb_jstr(js, uname);
    ocd_dbw_sb_str(js, ",\"name\":"); ocd_dbw_sb_jstr(js, uname);
    ocd_dbw_sb_str(js, ",\"team_id\":"); ocd_dbw_sb_jstr(js, team);
    ocd_dbw_sb_fmt(js, "},\"api_app_id\":\"A%llu\",\"token\":\"\",\"is_enterprise_install\":false,\"enterprise\":null", (unsigned long long)install);
}

/* What to deliver: OCD_RES_APP_RUN for `t`, the payload `js` (form-encoded too). */
static ocd_dbres *deliver(const ocd_job *j, const app_target *t, owh_sb *js, uint8_t on, uint64_t response, uint64_t channel, int can_post) {
    owh_sb form = { 0 };
    ocd_dbw_app_form_one(&form, "payload", js->p ? js->p : "");
    if (form.bad || js->bad || !form.p || !js->p) { free(form.p); free(js->p); return ocd_dbw_app_refuse(j, t->bot, "%s could not be reached.", t->name); }
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) { free(form.p); free(js->p); return NULL; }
    r->type = OCD_RES_APP_RUN;
    r->conn_id = j->conn_id;
    r->app_install_id = t->install;
    r->app_bot_id = t->bot;
    r->app_name = strdup(t->name);
    r->app_socket = (uint8_t)t->socket;
    r->app_inws = (uint8_t)t->inws;
    r->app_on = on;
    r->app_json = js->p;
    r->app_form = form.p;
    r->app_redirect = t->socket ? NULL : strdup(t->url);
    r->app_signing_secret = t->socket ? NULL : strdup(t->secret_hex);
    r->user_id = j->user_id;
    r->channel_id = channel;
    r->parent_id = j->parent_id;
    r->message_id = j->message_id;          /* the view, for a view's */
    r->app_response_id = response;
    r->app_can_post = (uint8_t)can_post;
    return r;
}

/* OCD_RES_APP_VIEW for `user`. */
static ocd_dbres *view_res(const ocd_job *j, uint8_t op, uint64_t user, uint64_t view, const app_target *t, char *json, char *errors) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) { free(json); free(errors); return NULL; }
    r->type = OCD_RES_APP_VIEW;
    r->conn_id = j ? j->conn_id : 0;
    r->app_on = op;
    r->user_id = user;
    r->message_id = view;
    r->app_install_id = t ? t->install : 0;
    r->app_bot_id = t ? t->bot : 0;
    r->app_name = strdup(t ? t->name : "");
    r->app_json = json;
    r->app_form = errors;
    return r;
}

static char *errors_one(const char *what) {
    owh_sb b = { 0 };
    ocd_dbw_sb_str(&b, "{\"\":");
    ocd_dbw_sb_jstr(&b, what);
    ocd_dbw_sb_str(&b, "}");
    return b.bad ? (free(b.p), NULL) : b.p;
}

/* ---- block_actions -------------------------------------------------------------- */

ocd_dbres *ocd_dbw_app_action(sqlite3 *db, const ocd_job *j) {
    const int on_view = j->app_surface == OCW_APP_SURFACE_VIEW;
    /* An external select's options asked for (block_suggestion, APPS.md
     * §7.4): the same element found the same way; refusals are the answer's. */
    const int options = j->type == OCD_JOB_APP_OPTIONS;
    app_target t;
    char pfx = 'C', chname[160] = "";
    int pub = 0;
    char *blocks_json = NULL, *msg_text = NULL;
    uint64_t author = 0, msg_at = 0;
    view_row v;
    memset(&v, 0, sizeof v);
    oct_bk_doc d;
    oct_bk_view vw;
    memset(&d, 0, sizeof d);
    memset(&vw, 0, sizeof vw);
    char err[200];

    if (on_view) {
        if (view_load(db, j->message_id, &v) != 0 || v.user != j->user_id || target_of(db, v.install, 0, &t) != 0) {
            view_row_free(&v);
            if (options) return ocd_dbw_app_options_res(j, NULL, "That is no longer open.");
            return view_res(j, OCW_APP_VIEW_CLOSE, j->user_id, j->message_id, NULL, NULL, NULL);   /* gone: closed here too */
        }
        if (oct_blocks_view_parse(v.json, strlen(v.json), 0, &vw, err, sizeof err) != 0) {
            view_row_free(&v);
            if (options) return ocd_dbw_app_options_res(j, NULL, "That is no longer open.");
            return view_res(j, OCW_APP_VIEW_CLOSE, j->user_id, j->message_id, &t, NULL, NULL);
        }
    } else {
        if (ocd_dbw_app_place(db, j->channel_id, j->user_id, &pfx, &pub, chname, sizeof chname) != 0)
            return ocd_dbw_app_refuse(j, 0, "Apps cannot be used here.");
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, "SELECT b.blocks, m.author_id, m.created_at_ms, CAST(m.body AS TEXT) FROM messages m"
                                   " JOIN message_blocks b ON b.message_id=m.id"
                                   " WHERE m.id=?1 AND m.channel_id=?2 AND m.deleted_at_ms IS NULL;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
            if (sqlite3_step(st) == SQLITE_ROW) {
                blocks_json = strdup(col(st, 0));
                author = (uint64_t)sqlite3_column_int64(st, 1);
                msg_at = (uint64_t)sqlite3_column_int64(st, 2);
                msg_text = strdup(col(st, 3));
            }
        }
        sqlite3_finalize(st);
        if (!blocks_json) { free(msg_text); return ocd_dbw_app_refuse(j, 0, "That message has nothing to act on."); }
        if (target_of(db, 0, author, &t) != 0) {
            free(blocks_json); free(msg_text);
            return ocd_dbw_app_refuse(j, 0, "That app is no longer here.");
        }
        if (oct_blocks_parse(blocks_json, strlen(blocks_json), OCT_BK_SURFACE_MESSAGE, 0, &d, err, sizeof err) != 0) {
            free(blocks_json); free(msg_text);
            return ocd_dbw_app_refuse(j, t.bot, "%s's message cannot be acted on.", t.name);
        }
    }
    const oct_bk_doc *doc = on_view ? &vw.doc : &d;
    const oct_bk_block *hb = NULL;
    const oct_bk_el *e = el_at(doc, j->app_block, j->app_el, &hb);
    /* An input's element is part of a submission, unless its block asks for
     * every change (dispatch_action). */
    int acts = e && (oct_blocks_el_interactive(e) || (hb->type == OCT_BK_INPUT && hb->dispatch_action));
    if (e && hb->type == OCT_BK_INPUT && !hb->dispatch_action) acts = 0;
    if (e && hb->type == OCT_BK_CONTEXT) acts = 0;
    if (!may_press(e, j->user_id)) acts = 0;
    /* Options: only an external select's, for as much typed as it asks. */
    if (options) acts = e && e->type == OCT_EL_EXTERNAL_SELECT;   /* an input's too: a modal's form loads them */
    if (options && e && strlen(j->app_text ? j->app_text : "") < e->min_length) acts = 0;
    if (!t.socket && (!t.url[0] || !t.secret_hex[0])) acts = -1;
    owh_sb js = { 0 };
    char bid[260], aid[260];
    if (acts > 0 && options) {
        block_id_of(hb, j->app_block, bid, sizeof bid);
        action_id_of(e, j->app_block, j->app_el, aid, sizeof aid);
        ocd_dbw_sb_str(&js, "{\"type\":\"block_suggestion\",");
        put_team_user(db, &js, j->user_id, t.install);
        ocd_dbw_sb_str(&js, ",\"action_id\":");
        ocd_dbw_sb_jstr(&js, aid);
        ocd_dbw_sb_str(&js, ",\"block_id\":");
        ocd_dbw_sb_jstr(&js, bid);
        ocd_dbw_sb_str(&js, ",\"value\":");
        ocd_dbw_sb_jstr(&js, j->app_text ? j->app_text : "");
    } else if (acts > 0) {
        block_id_of(hb, j->app_block, bid, sizeof bid);
        action_id_of(e, j->app_block, j->app_el, aid, sizeof aid);
        ocd_dbw_sb_str(&js, "{\"type\":\"block_actions\",");
        put_team_user(db, &js, j->user_id, t.install);
        ocd_dbw_sb_str(&js, ",\"trigger_id\":");
        ocd_dbw_sb_jstr(&js, j->app_trigger);
        ocd_dbw_sb_str(&js, ",\"actions\":[{\"type\":");
        ocd_dbw_sb_jstr(&js, oct_blocks_el_name(e));
        ocd_dbw_sb_str(&js, ",\"action_id\":");
        ocd_dbw_sb_jstr(&js, aid);
        ocd_dbw_sb_str(&js, ",\"block_id\":");
        ocd_dbw_sb_jstr(&js, bid);
        if (value_fields(&js, e, j->app_text) != 0) acts = 0;
        ocd_dbw_sb_fmt(&js, ",\"action_ts\":\"%llu.%06llu\"}]", (unsigned long long)(dbw_now_ms() / 1000),
                       (unsigned long long)(dbw_now_ms() % 1000 * 1000));
    }
    if (acts <= 0) {
        free(js.p); free(blocks_json); free(msg_text);
        oct_blocks_free(&d); oct_blocks_view_free(&vw); view_row_free(&v);
        if (options) return ocd_dbw_app_options_res(j, NULL, acts < 0 ? "The app has no address for this." : "That has no options to load.");
        if (on_view) return view_res(j, OCW_APP_VIEW_ERRORS, j->user_id, j->message_id, &t, NULL,
                                     errors_one(acts < 0 ? "The app has no address for this." : "That cannot be chosen."));
        return ocd_dbw_app_refuse(j, t.bot, acts < 0 ? "%s has no address for this." : "%s cannot take that.", t.name);
    }
    uint64_t resp = 0;
    int can_post = 0;
    if (on_view) {
        ocd_dbw_sb_fmt(&js, ",\"container\":{\"type\":\"view\",\"view_id\":\"V%llu\"},\"view\":", (unsigned long long)v.id);
        view_json(db, &js, &v, t.bot, NULL);
        ocd_dbw_sb_str(&js, ",\"state\":{\"values\":{}}}");
    } else {
        char rurl[600] = "", ts[OCD_WEBAPI_TS_MAX];
        if (!options && ocd_dbw_app_mint_response(db, t.install, j, &resp, rurl, sizeof rurl) != 0) {
            free(js.p); free(blocks_json); free(msg_text); oct_blocks_free(&d);
            return ocd_dbw_app_refuse(j, t.bot, "%s could not be reached.", t.name);
        }
        ocd_webapi_ts(ts, msg_at, j->message_id);
        ocd_dbw_sb_str(&js, ",\"container\":{\"type\":\"message\",\"message_ts\":");
        ocd_dbw_sb_jstr(&js, ts);
        ocd_dbw_sb_fmt(&js, ",\"channel_id\":\"%c%llu\",\"is_ephemeral\":false}", pfx, (unsigned long long)j->channel_id);
        ocd_dbw_sb_fmt(&js, ",\"channel\":{\"id\":\"%c%llu\",\"name\":", pfx, (unsigned long long)j->channel_id);
        ocd_dbw_sb_jstr(&js, chname);
        ocd_dbw_sb_fmt(&js, "},\"message\":{\"type\":\"message\",\"subtype\":\"bot_message\",\"user\":\"U%llu\",\"bot_id\":\"B%llu\",\"ts\":",
                       (unsigned long long)author, (unsigned long long)author);
        ocd_dbw_sb_jstr(&js, ts);
        ocd_dbw_sb_str(&js, ",\"text\":");
        ocd_dbw_sb_jstr(&js, msg_text ? msg_text : "");
        ocd_dbw_sb_str(&js, ",\"blocks\":");
        ocd_dbw_sb_str(&js, blocks_json);
        if (options) ocd_dbw_sb_str(&js, "}}");   /* no state, and no response_url: options are answered at once */
        else {
            ocd_dbw_sb_str(&js, "},\"state\":{\"values\":{}},\"response_url\":");
            ocd_dbw_sb_jstr(&js, rurl);
            ocd_dbw_sb_str(&js, "}");
            can_post = ocd_dbw_app_bot_can_post(db, j->channel_id, t.bot, pub);
        }
    }
    free(blocks_json); free(msg_text);
    oct_blocks_free(&d); oct_blocks_view_free(&vw); view_row_free(&v);
    if (options) return deliver(j, &t, &js, OCD_APP_ON_OPTIONS, j->app_request, on_view ? 0 : j->channel_id, 0);
    return deliver(j, &t, &js, OCD_APP_ON_ACTION, resp, on_view ? 0 : j->channel_id, can_post);
}

/* ---- view_submission and view_closed ---------------------------------------------- */

/* The value the client gave for block `b`, element `el`, from the submitted
 * list ("<block>\x1f<el>\x1f<value>" joined by "\x1e"), or NULL. */
static const char *submitted(const char *vals, size_t b, int el, size_t *n) {
    for (const char *p = vals ? vals : ""; *p; ) {
        const char *end = strchr(p, '\x1e');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        char *a = NULL;
        unsigned long bb = strtoul(p, &a, 10);
        if (a && *a == '\x1f') {
            char *c = NULL;
            long ee = strtol(a + 1, &c, 10);
            if (c && *c == '\x1f' && bb == b && ee == el) {
                *n = len - (size_t)(c + 1 - p);
                return c + 1;
            }
        }
        if (!end) break;
        p = end + 1;
    }
    return NULL;
}

/* A view's inputs as state.values, and what is missing or wrong, by block
 * (errors as Slack's: block_id to words). 0, or 1 with `errs` set. */
/* One block's part of a submission's state: its inputs, and the
 * interactive elements of an actions block and a section's accessory. `top`
 * is the top-level block it is in; `base` the index of its first element
 * among top's (its accessory, then its elements), or -2 when it is a
 * top-level block on its own (-1 its accessory, then 0...). */
static void state_one(const oct_bk_block *b, size_t top, int base, const char *vals, owh_sb *state, owh_sb *errs, int *firstb, int *bad) {
    int nel = b->type == OCT_BK_INPUT ? (b->n_els ? 1 : 0) : b->type == OCT_BK_ACTIONS ? (int)b->n_els : 0;
    int has_acc = b->type == OCT_BK_SECTION && b->accessory && oct_blocks_el_interactive(b->accessory) &&
                  b->accessory->type != OCT_EL_BUTTON && b->accessory->type != OCT_EL_OVERFLOW;
    if (!nel && !has_acc) return;
    char bid[260];
    block_id_of(b, top, bid, sizeof bid);
    owh_sb one = { 0 };
    int any = 0;
    for (int k = has_acc ? -1 : 0; k < nel; k++) {
        const oct_bk_el *e = k < 0 ? b->accessory : &b->els[k];
        if (e->type == OCT_EL_BUTTON || e->type == OCT_EL_OVERFLOW) continue;
        /* its index among top's: as it is on its own, or counted from base */
        int at = base == -2 ? k : base + (b->accessory ? 1 : 0) + k;
        size_t n = 0;
        const char *raw = submitted(vals, top, at, &n);
        char *v = raw ? strndup(raw, n) : NULL;
        /* not sent: its initial value stands */
        if (!v && e->n_initial) {
            owh_sb iv = { 0 };
            for (size_t q = 0; q < e->n_initial; q++) { if (q) ocd_dbw_sb_add(&iv, "\n", 1); ocd_dbw_sb_str(&iv, e->initial[q]); }
            v = iv.p ? iv.p : strdup("");
        }
        if (b->type == OCT_BK_INPUT && !b->optional && (!v || !v[0])) {
            if ((*bad)++) ocd_dbw_sb_str(errs, ",");
            ocd_dbw_sb_jstr(errs, bid);
            ocd_dbw_sb_str(errs, ":\"Please fill this in.\"");
            free(v);
            continue;
        }
        char aid[260];
        action_id_of(e, top, at, aid, sizeof aid);
        ocd_dbw_sb_str(&one, any ? "," : "");
        ocd_dbw_sb_jstr(&one, aid);
        ocd_dbw_sb_str(&one, ":{\"type\":");
        ocd_dbw_sb_jstr(&one, oct_blocks_el_name(e));
        if (value_fields(&one, e, v) != 0) {
            if ((*bad)++) ocd_dbw_sb_str(errs, ",");
            ocd_dbw_sb_jstr(errs, bid);
            ocd_dbw_sb_str(errs, ":\"That is not a value this takes.\"");
        }
        ocd_dbw_sb_str(&one, "}");
        any = 1;
        free(v);
    }
    if (any) {
        ocd_dbw_sb_str(state, *firstb ? "" : ",");
        ocd_dbw_sb_jstr(state, bid);
        ocd_dbw_sb_str(state, ":{");
        ocd_dbw_sb_add(state, one.p ? one.p : "", one.n);
        ocd_dbw_sb_str(state, "}");
        *firstb = 0;
    }
    free(one.p);
}

/* The blocks inside b, each in turn, their elements counted from *base. */
static void state_kids(const oct_bk_block *b, size_t top, int *base, const char *vals, owh_sb *state, owh_sb *errs, int *firstb, int *bad) {
    state_one(b, top, *base, vals, state, errs, firstb, bad);
    *base += (int)((b->accessory ? 1 : 0) + b->n_els);
    for (size_t i = 0; i < b->n_kids; i++) state_kids(&b->kids[i], top, base, vals, state, errs, firstb, bad);
}

static int state_of(const oct_bk_doc *d, const char *vals, owh_sb *state, owh_sb *errs) {
    int bad = 0, firstb = 1;
    ocd_dbw_sb_str(state, "{");
    ocd_dbw_sb_str(errs, "{");
    for (size_t i = 0; i < d->n; i++) {
        const oct_bk_block *b = &d->b[i];
        if (!b->n_kids) { state_one(b, i, -2, vals, state, errs, &firstb, &bad); continue; }
        int base = 0;
        state_kids(b, i, &base, vals, state, errs, &firstb, &bad);
    }
    ocd_dbw_sb_str(state, "}");
    ocd_dbw_sb_str(errs, "}");
    return bad ? 1 : 0;
}

/* Views of a stack, from `id` up (the view and those pushed on it), deleted. */
static void pop_from(sqlite3 *db, const view_row *v) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "DELETE FROM app_views WHERE id=?1 OR (type='modal' AND root_id=?2 AND id>?1);", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)v->id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)(v->root ? v->root : v->id));
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
}

ocd_dbres *ocd_dbw_app_view_submit(sqlite3 *db, const ocd_job *j) {
    view_row v;
    app_target t;
    if (view_load(db, j->message_id, &v) != 0 || v.user != j->user_id || strcmp(v.type, "modal") != 0)
        return view_res(j, OCW_APP_VIEW_CLOSE, j->user_id, j->message_id, NULL, NULL, NULL);
    if (target_of(db, v.install, 0, &t) != 0) {
        exec_id(db, "DELETE FROM app_views WHERE root_id=?1 OR id=?1;", v.root ? v.root : v.id);
        view_row_free(&v);
        return view_res(j, OCW_APP_VIEW_CLEAR, j->user_id, j->message_id, NULL, NULL, NULL);
    }
    oct_bk_view vw;
    char err[200];
    if (oct_blocks_view_parse(v.json, strlen(v.json), 0, &vw, err, sizeof err) != 0) memset(&vw, 0, sizeof vw);
    int closed = j->app_on == 1;
    if (closed) {
        /* Closed: gone here; told to the app only when it asked. */
        int clear = vw.clear_on_close, notify = vw.notify_on_close;
        if (clear) exec_id(db, "DELETE FROM app_views WHERE root_id=?1 OR id=?1;", v.root ? v.root : v.id);
        else pop_from(db, &v);
        if (!notify || (!t.socket && (!t.url[0] || !t.secret_hex[0]))) {
            oct_blocks_view_free(&vw);
            view_row_free(&v);
            return view_res(j, clear ? OCW_APP_VIEW_CLEAR : OCW_APP_VIEW_CLOSE, j->user_id, j->message_id, &t, NULL, NULL);
        }
        owh_sb js = { 0 };
        ocd_dbw_sb_str(&js, "{\"type\":\"view_closed\",");
        put_team_user(db, &js, j->user_id, t.install);
        ocd_dbw_sb_str(&js, ",\"view\":");
        view_json(db, &js, &v, t.bot, NULL);
        ocd_dbw_sb_fmt(&js, ",\"is_cleared\":%s}", clear ? "true" : "false");
        oct_blocks_view_free(&vw);
        view_row_free(&v);
        ocd_dbres *r = deliver(j, &t, &js, OCD_APP_ON_CLOSED, 0, 0, 0);
        /* The person's modal goes at once; the app is told after. */
        if (r && r->type == OCD_RES_APP_RUN) r->app_can_post = (uint8_t)(clear ? OCW_APP_VIEW_CLEAR : OCW_APP_VIEW_CLOSE);
        return r;
    }
    owh_sb state = { 0 }, errs = { 0 };
    int missing = state_of(&vw.doc, j->app_text, &state, &errs);
    oct_blocks_view_free(&vw);
    if (missing) {
        free(state.p);
        view_row_free(&v);
        return view_res(j, OCW_APP_VIEW_ERRORS, j->user_id, j->message_id, &t, NULL, errs.p);
    }
    free(errs.p);
    if (!t.socket && (!t.url[0] || !t.secret_hex[0])) {
        free(state.p);
        view_row_free(&v);
        return view_res(j, OCW_APP_VIEW_ERRORS, j->user_id, j->message_id, &t, NULL, errors_one("The app has no address for this."));
    }
    owh_sb js = { 0 };
    ocd_dbw_sb_str(&js, "{\"type\":\"view_submission\",");
    put_team_user(db, &js, j->user_id, t.install);
    ocd_dbw_sb_str(&js, ",\"trigger_id\":");
    ocd_dbw_sb_jstr(&js, j->app_trigger);
    ocd_dbw_sb_str(&js, ",\"view\":");
    view_json(db, &js, &v, t.bot, state.p);
    ocd_dbw_sb_str(&js, ",\"response_urls\":[]}");
    free(state.p);
    view_row_free(&v);
    return deliver(j, &t, &js, OCD_APP_ON_SUBMIT, 0, 0, 0);
}

/* A view the app sends, checked as views.open's is: 0 with it parsed, or -1
 * with Slack's error words, and after a line break what is wrong with its
 * blocks, which fail() gives as Slack does, in response_metadata. */
static int view_check(const char *js, size_t n, const char *want_type, oct_bk_view *out, char *err, size_t cap) {
    if (!js || !n) { snprintf(err, cap, "invalid_arguments"); return -1; }
    char why[200];
    if (n > OCT_BK_JSON_MAX) { snprintf(err, cap, "invalid_arguments\nview: is longer than %u bytes", OCT_BK_JSON_MAX); return -1; }
    if (oct_blocks_view_parse(js, n, 1, out, why, sizeof why) != 0) { snprintf(err, cap, "invalid_arguments\n%s", why); return -1; }
    if (want_type && strcmp(want_type, out->type == OCT_BK_VIEW_MODAL ? "modal" : "home") != 0) {
        oct_blocks_view_free(out);
        snprintf(err, cap, "invalid_arguments");
        return -1;
    }
    return 0;
}

static uint64_t view_insert(sqlite3 *db, uint64_t install, uint64_t user, const char *type, uint64_t root, uint64_t prev,
                            const char *json, size_t n, const char *external_id, char hash[48]) {
    new_hash(hash);
    sqlite3_stmt *st = NULL;
    uint64_t id = 0;
    if (sqlite3_prepare_v2(db, "INSERT INTO app_views(install_id, user_id, type, root_id, previous_id, view, hash, external_id, updated_at_ms)"
                               " VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9);", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)install);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)user);
        sqlite3_bind_text (st, 3, type, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)root);
        sqlite3_bind_int64(st, 5, (sqlite3_int64)prev);
        sqlite3_bind_text (st, 6, json, (int)n, SQLITE_TRANSIENT);
        sqlite3_bind_text (st, 7, hash, -1, SQLITE_STATIC);
        if (external_id && external_id[0]) sqlite3_bind_text(st, 8, external_id, -1, SQLITE_STATIC);
        else sqlite3_bind_null(st, 8);
        sqlite3_bind_int64(st, 9, (sqlite3_int64)dbw_now_ms());
        if (sqlite3_step(st) == SQLITE_DONE) id = (uint64_t)sqlite3_last_insert_rowid(db);
    }
    sqlite3_finalize(st);
    if (id && !root) exec_id(db, "UPDATE app_views SET root_id=id WHERE id=?1 AND type='modal';", id);
    return id;
}

static int view_replace(sqlite3 *db, uint64_t id, const char *json, size_t n, const char *external_id, char hash[48]) {
    new_hash(hash);
    sqlite3_stmt *st = NULL;
    int ok = 0;
    if (sqlite3_prepare_v2(db, "UPDATE app_views SET view=?2, hash=?3, external_id=COALESCE(?4, external_id), updated_at_ms=?5 WHERE id=?1;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        sqlite3_bind_text (st, 2, json, (int)n, SQLITE_TRANSIENT);
        sqlite3_bind_text (st, 3, hash, -1, SQLITE_STATIC);
        if (external_id && external_id[0]) sqlite3_bind_text(st, 4, external_id, -1, SQLITE_STATIC);
        else sqlite3_bind_null(st, 4);
        sqlite3_bind_int64(st, 5, (sqlite3_int64)dbw_now_ms());
        ok = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1;
    }
    sqlite3_finalize(st);
    return ok ? 0 : -1;
}

/* How many modals are in `root`'s stack. */
static int stack_depth(sqlite3 *db, uint64_t root) {
    sqlite3_stmt *st = NULL;
    int n = 0;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM app_views WHERE type='modal' AND root_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)root);
        if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int(st, 0);
    }
    sqlite3_finalize(st);
    return n;
}

/* The top of `user`'s stack of `install`'s modals, or 0. */
static uint64_t stack_top(sqlite3 *db, uint64_t install, uint64_t user, uint64_t *root) {
    sqlite3_stmt *st = NULL;
    uint64_t id = 0;
    if (sqlite3_prepare_v2(db, "SELECT id, root_id FROM app_views WHERE type='modal' AND install_id=?1 AND user_id=?2 ORDER BY id DESC LIMIT 1;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)install);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)user);
        if (sqlite3_step(st) == SQLITE_ROW) { id = (uint64_t)sqlite3_column_int64(st, 0); *root = (uint64_t)sqlite3_column_int64(st, 1); }
    }
    sqlite3_finalize(st);
    return id;
}

/* The app's acknowledgement of a submission: what it asks. */
ocd_dbres *ocd_dbw_app_view_answer(sqlite3 *db, const ocd_job *j) {
    view_row v;
    app_target t;
    if (view_load(db, j->message_id, &v) != 0 || v.user != j->user_id)
        return view_res(j, OCW_APP_VIEW_CLOSE, j->user_id, j->message_id, NULL, NULL, NULL);
    if (target_of(db, v.install, 0, &t) != 0) { view_row_free(&v); return view_res(j, OCW_APP_VIEW_CLEAR, j->user_id, j->message_id, NULL, NULL, NULL); }
    char action[16] = "";
    oct_json d;
    int parsed = j->app_pkg_len && oct_json_parse(&d, (const char *)j->app_pkg, j->app_pkg_len) == 0;
    if (parsed && d.n > 0 && d.t[0].type == JSMN_OBJECT) (void)oct_json_get_str(&d, 0, "response_action", action, sizeof action);
    ocd_dbres *r = NULL;
    if (!strcmp(action, "errors")) {
        int ei = oct_json_get(&d, 0, "errors");
        char *errs = ei >= 0 && d.t[ei].type == JSMN_OBJECT ? strndup((const char *)j->app_pkg + d.t[ei].start, (size_t)(d.t[ei].end - d.t[ei].start)) : NULL;
        r = view_res(j, OCW_APP_VIEW_ERRORS, j->user_id, v.id, &t, NULL, errs ? errs : errors_one("The app found something wrong."));
    } else if (!strcmp(action, "update") || !strcmp(action, "push")) {
        int vi = oct_json_get(&d, 0, "view");
        oct_bk_view nv;
        char why[48];
        const char *vj = vi >= 0 ? (const char *)j->app_pkg + d.t[vi].start : NULL;
        size_t vn = vi >= 0 ? (size_t)(d.t[vi].end - d.t[vi].start) : 0;
        if (vi < 0 || d.t[vi].type != JSMN_OBJECT || view_check(vj, vn, "modal", &nv, why, sizeof why) != 0) {
            r = view_res(j, OCW_APP_VIEW_ERRORS, j->user_id, v.id, &t, NULL, errors_one("The app answered with a view that cannot be shown."));
        } else {
            char hash[48];
            uint64_t id = v.id;
            int push = !strcmp(action, "push");
            if (push && stack_depth(db, v.root ? v.root : v.id) >= STACK_MAX) {
                r = view_res(j, OCW_APP_VIEW_ERRORS, j->user_id, v.id, &t, NULL, errors_one("The app tried to open too many views."));
            } else {
                if (push) id = view_insert(db, v.install, v.user, "modal", v.root ? v.root : v.id, v.id, vj, vn, nv.external_id, hash);
                else if (view_replace(db, v.id, vj, vn, nv.external_id, hash) != 0) id = 0;
                r = id ? view_res(j, push ? OCW_APP_VIEW_PUSH : OCW_APP_VIEW_UPDATE, j->user_id, id, &t, strndup(vj, vn), NULL)
                       : view_res(j, OCW_APP_VIEW_ERRORS, j->user_id, v.id, &t, NULL, errors_one("The app's view could not be kept."));
            }
            oct_blocks_view_free(&nv);
        }
    } else if (!strcmp(action, "clear")) {
        exec_id(db, "DELETE FROM app_views WHERE root_id=?1 OR id=?1;", v.root ? v.root : v.id);
        r = view_res(j, OCW_APP_VIEW_CLEAR, j->user_id, v.id, &t, NULL, NULL);
    } else {
        pop_from(db, &v);
        r = view_res(j, OCW_APP_VIEW_CLOSE, j->user_id, v.id, &t, NULL, NULL);
    }
    if (parsed) oct_json_free(&d);
    view_row_free(&v);
    return r;
}

/* ---- the Home tab ------------------------------------------------------------- */

ocd_dbres *ocd_dbw_app_home(sqlite3 *db, const ocd_job *j) {
    app_target t;
    if (target_of(db, 0, j->target_user_id, &t) != 0)
        return view_res(j, OCW_APP_VIEW_HOME, j->user_id, 0, NULL, strdup(""), NULL);
    sqlite3_stmt *st = NULL;
    uint64_t id = 0;
    char *json = NULL;
    if (sqlite3_prepare_v2(db, "SELECT id, view FROM app_views WHERE type='home' AND install_id=?1 AND user_id=?2;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)t.install);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
        if (sqlite3_step(st) == SQLITE_ROW) { id = (uint64_t)sqlite3_column_int64(st, 0); json = strdup(col(st, 1)); }
    }
    sqlite3_finalize(st);
    int own = ocd_dbw_owh_txn_begin(db);
    ocd_dbw_app_home_opened(db, t.bot, j->user_id, "home");
    ocd_dbw_owh_txn_end(db, own);
    return view_res(j, OCW_APP_VIEW_HOME, j->user_id, id, &t, json ? json : strdup(""), NULL);
}

/* ---- views.open, views.push, views.update, views.publish ---------------------------- */

static int fail(char **answer, const char *error) {
    owh_sb b = { 0 };
    const char *why = strchr(error, '\n');
    char code[64];
    snprintf(code, sizeof code, "%.*s", why ? (int)(why - error) : (int)strlen(error), error);
    ocd_dbw_sb_str(&b, "{\"ok\":false,\"error\":");
    ocd_dbw_sb_jstr(&b, code);
    if (why) {
        char msg[300];
        snprintf(msg, sizeof msg, "[ERROR] %s", why + 1);
        ocd_dbw_sb_str(&b, ",\"response_metadata\":{\"messages\":[");
        ocd_dbw_sb_jstr(&b, msg);
        ocd_dbw_sb_str(&b, "]}");
    }
    ocd_dbw_sb_str(&b, "}");
    *answer = b.p;
    return -1;
}

static int done(sqlite3 *db, uint64_t id, uint64_t bot, char **answer) {
    view_row v;
    if (view_load(db, id, &v) != 0) return fail(answer, "internal_error");
    owh_sb b = { 0 };
    ocd_dbw_sb_str(&b, "{\"ok\":true,\"view\":");
    view_json(db, &b, &v, bot, NULL);
    ocd_dbw_sb_str(&b, "}");
    view_row_free(&v);
    if (b.bad) { free(b.p); return fail(answer, "internal_error"); }
    *answer = b.p;
    return 0;
}

int ocd_dbw_views_call(sqlite3 *db, int method, uint64_t bot, const ocd_webapi_args *args, uint64_t trigger_user,
                       ocd_dbres *r, char **answer) {
    *answer = NULL;
    app_target t;
    if (target_of(db, 0, bot, &t) != 0) return fail(answer, "not_allowed_token_type");
    size_t vn = 0;
    const char *vj = ocd_webapi_get(args, "view", &vn);
    oct_bk_view nv;
    char err[260], hash[48];
    uint64_t id = 0, user = 0;
    uint8_t op = 0;
    /* Modals a person left open a day are forgotten. */
    {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, "DELETE FROM app_views WHERE type='modal' AND updated_at_ms < ?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)(dbw_now_ms() > VIEW_KEEP_MS ? dbw_now_ms() - VIEW_KEEP_MS : 0));
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
    }
    if (method == OCD_WA_VIEWS_OPEN || method == OCD_WA_VIEWS_PUSH) {
        if (!trigger_user) return fail(answer, ocd_webapi_get(args, "trigger_id", NULL) ? "expired_trigger_id" : "invalid_arguments");
        if (view_check(vj, vn, "modal", &nv, err, sizeof err) != 0) return fail(answer, err);
        user = trigger_user;
        if (method == OCD_WA_VIEWS_OPEN) {
            /* A new modal is the only one: what was open goes. */
            exec_id(db, "DELETE FROM app_views WHERE type='modal' AND user_id=?1;", user);
            id = view_insert(db, t.install, user, "modal", 0, 0, vj, vn, nv.external_id, hash);
            op = OCW_APP_VIEW_OPEN;
        } else {
            uint64_t root = 0, top = stack_top(db, t.install, user, &root);
            if (!top) { oct_blocks_view_free(&nv); return fail(answer, "not_found"); }
            if (stack_depth(db, root) >= STACK_MAX) { oct_blocks_view_free(&nv); return fail(answer, "push_limit_reached"); }
            id = view_insert(db, t.install, user, "modal", root, top, vj, vn, nv.external_id, hash);
            op = OCW_APP_VIEW_PUSH;
        }
        oct_blocks_view_free(&nv);
        if (!id) return fail(answer, "duplicate_external_id");
    } else if (method == OCD_WA_VIEWS_UPDATE) {
        size_t n = 0;
        const char *vid = ocd_webapi_get(args, "view_id", &n), *ext = ocd_webapi_get(args, "external_id", NULL);
        view_row v;
        uint64_t want = 0;
        if (vid && ocd_webapi_id(vid, n, 'V', &want) != 0) return fail(answer, "not_found");
        if (!vid && ext) {
            sqlite3_stmt *st = NULL;
            if (sqlite3_prepare_v2(db, "SELECT id FROM app_views WHERE install_id=?1 AND external_id=?2;", -1, &st, NULL) == SQLITE_OK) {
                sqlite3_bind_int64(st, 1, (sqlite3_int64)t.install);
                sqlite3_bind_text (st, 2, ext, -1, SQLITE_STATIC);
                if (sqlite3_step(st) == SQLITE_ROW) want = (uint64_t)sqlite3_column_int64(st, 0);
            }
            sqlite3_finalize(st);
        }
        if (!vid && !ext) return fail(answer, "invalid_arguments");
        if (!want || view_load(db, want, &v) != 0) return fail(answer, "not_found");
        if (v.install != t.install) { view_row_free(&v); return fail(answer, "not_found"); }
        const char *h = ocd_webapi_get(args, "hash", NULL);
        if (h && h[0] && strcmp(h, v.hash) != 0) { view_row_free(&v); return fail(answer, "hash_conflict"); }
        if (view_check(vj, vn, v.type, &nv, err, sizeof err) != 0) { view_row_free(&v); return fail(answer, err); }
        int ok = view_replace(db, v.id, vj, vn, nv.external_id, hash) == 0;
        oct_blocks_view_free(&nv);
        id = v.id;
        user = v.user;
        op = strcmp(v.type, "home") == 0 ? OCW_APP_VIEW_HOME : OCW_APP_VIEW_UPDATE;
        view_row_free(&v);
        if (!ok) return fail(answer, "duplicate_external_id");
    } else if (method == OCD_WA_VIEWS_PUBLISH) {
        if (ocd_webapi_arg_id(args, "user_id", 'U', &user) != 0) return fail(answer, "invalid_arguments");
        sqlite3_stmt *st = NULL;
        int person = 0;
        if (sqlite3_prepare_v2(db, "SELECT 1 FROM users WHERE id=?1 AND disabled=0 AND kind='human';", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)user);
            person = sqlite3_step(st) == SQLITE_ROW;
        }
        sqlite3_finalize(st);
        if (!person) return fail(answer, "user_not_found");
        if (view_check(vj, vn, "home", &nv, err, sizeof err) != 0) return fail(answer, err);
        uint64_t have = 0;
        char have_hash[48] = "";
        st = NULL;
        if (sqlite3_prepare_v2(db, "SELECT id, hash FROM app_views WHERE type='home' AND install_id=?1 AND user_id=?2;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)t.install);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)user);
            if (sqlite3_step(st) == SQLITE_ROW) { have = (uint64_t)sqlite3_column_int64(st, 0); snprintf(have_hash, sizeof have_hash, "%s", col(st, 1)); }
        }
        sqlite3_finalize(st);
        const char *h = ocd_webapi_get(args, "hash", NULL);
        if (have && h && h[0] && strcmp(h, have_hash) != 0) { oct_blocks_view_free(&nv); return fail(answer, "hash_conflict"); }
        if (have) id = view_replace(db, have, vj, vn, nv.external_id, hash) == 0 ? have : 0;
        else id = view_insert(db, t.install, user, "home", 0, 0, vj, vn, nv.external_id, hash);
        oct_blocks_view_free(&nv);
        if (!id) return fail(answer, "duplicate_external_id");
        op = OCW_APP_VIEW_HOME;
    } else return fail(answer, "unknown_method");
    if (done(db, id, t.bot, answer) != 0) return -1;
    r->app_on = op;
    r->message_id = id;
    r->user_id = user;
    r->app_install_id = t.install;
    r->app_bot_id = t.bot;
    free(r->app_name);
    r->app_name = strdup(t.name);
    free(r->app_json);
    r->app_json = strndup(vj, vn);
    return 0;
}
