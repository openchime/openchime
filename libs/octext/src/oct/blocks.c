/* Block Kit: the one reader (blocks.h). */
#include "oct/blocks.h"
#include "oct/json.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- the reader's state ------------------------------------------------------ */

typedef struct {
    const oct_json *d;
    int    strict, surface;
    char  *err;
    size_t cap;
    int    failed;
    char   path[256];
    size_t plen;
    char **ids;            /* block_ids and action_ids seen, each unique */
    size_t n_ids, cap_ids;
} rd;

static void fail(rd *r, const char *fmt, ...) {
    if (r->failed) return;
    r->failed = 1;
    if (!r->err || !r->cap) return;
    int k = snprintf(r->err, r->cap, "%s%s", r->path, r->plen ? ": " : "");
    if (k < 0 || (size_t)k >= r->cap) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r->err + k, r->cap - (size_t)k, fmt, ap);
    va_end(ap);
}

/* The path grows by ".name" or "[i]"; pop puts it back. */
static size_t push(rd *r, const char *fmt, ...) {
    size_t was = r->plen;
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(r->path + r->plen, sizeof r->path - r->plen, fmt, ap);
    va_end(ap);
    if (k > 0) r->plen += (size_t)k < sizeof r->path - r->plen ? (size_t)k : sizeof r->path - r->plen - 1;
    return was;
}
static void pop(rd *r, size_t was) { r->plen = was; r->path[was] = '\0'; }

static size_t utf8_chars(const char *s) {
    size_t n = 0;
    for (; *s; s++) if (((unsigned char)*s & 0xC0) != 0x80) n++;
    return n;
}

/* The string at token `i`, on the heap, or NULL (failed when strict, or when
 * it is not a string at all). At most `max` characters, 0 for no limit. */
static char *str_at(rd *r, int i, size_t max, const char *name) {
    const oct_json *d = r->d;
    if (i < 0 || d->t[i].type != JSMN_STRING) {
        size_t was = push(r, ".%s", name);
        fail(r, "must be a string");
        pop(r, was);
        return NULL;
    }
    size_t cap = (size_t)(d->t[i].end - d->t[i].start) + 1;
    char *s = malloc(cap);
    if (!s || oct_json_str(d, i, s, cap) != 0) {
        free(s);
        size_t was = push(r, ".%s", name);
        fail(r, "is not a readable string");
        pop(r, was);
        return NULL;
    }
    if (max && utf8_chars(s) > max && r->strict) {
        size_t was = push(r, ".%s", name);
        fail(r, "at most %zu characters", max);
        pop(r, was);
        free(s);
        return NULL;
    }
    return s;
}

/* An optional string field `key` of `obj`: NULL when absent. */
static char *opt_str(rd *r, int obj, const char *key, size_t max) {
    int i = oct_json_get(r->d, obj, key);
    return i < 0 ? NULL : str_at(r, i, max, key);
}
/* A required one. */
static char *req_str(rd *r, int obj, const char *key, size_t max) {
    int i = oct_json_get(r->d, obj, key);
    if (i < 0) {
        size_t was = push(r, ".%s", key);
        if (r->strict) fail(r, "is required");
        pop(r, was);
        return NULL;
    }
    char *s = str_at(r, i, max, key);
    if (s && !*s && r->strict) {
        size_t was = push(r, ".%s", key);
        fail(r, "must not be empty");
        pop(r, was);
        free(s);
        return NULL;
    }
    return s;
}

static int is_true(rd *r, int obj, const char *key) {
    int i = oct_json_get(r->d, obj, key);
    return i >= 0 && r->d->t[i].type == JSMN_PRIMITIVE && r->d->js[r->d->t[i].start] == 't';
}

static int tok_is(rd *r, int i, const char *s) {
    size_t n = strlen(s);
    return i >= 0 && r->d->t[i].type == JSMN_STRING && (size_t)(r->d->t[i].end - r->d->t[i].start) == n &&
           memcmp(r->d->js + r->d->t[i].start, s, n) == 0;
}

/* The `type` of object `obj`, copied into `out`. */
static int type_of(rd *r, int obj, char *out, size_t cap) {
    out[0] = '\0';
    if (obj < 0 || r->d->t[obj].type != JSMN_OBJECT) { fail(r, "must be an object"); return -1; }
    if (oct_json_get_str(r->d, obj, "type", out, cap) != 0) { fail(r, "needs a type"); return -1; }
    return 0;
}

/* An id unique across the whole: 0, or -1 failed. */
static int unique(rd *r, const char *what, const char *id) {
    if (!id || !*id || !r->strict) return 0;    /* a client reads what the daemon checked */
    for (size_t i = 0; i < r->n_ids; i++)
        if (!strcmp(r->ids[i], id)) {
            if (r->strict) { fail(r, "%s \"%s\" is used twice", what, id); return -1; }
            return 0;
        }
    if (r->n_ids == r->cap_ids) {
        size_t nc = r->cap_ids ? r->cap_ids * 2 : 16;
        char **n = realloc(r->ids, nc * sizeof *n);
        if (!n) return 0;
        r->ids = n;
        r->cap_ids = nc;
    }
    r->ids[r->n_ids++] = (char *)id;   /* borrowed: the block or element owns it */
    return 0;
}

/* A text object {type, text}: its text, and whether it is mrkdwn. `plain`
 * when only plain_text is allowed. */
static char *text_obj(rd *r, int i, const char *name, size_t max, int plain, uint8_t *mrkdwn) {
    size_t was = name[0] ? push(r, ".%s", name) : r->plen;
    char *out = NULL;
    char t[16];
    if (i < 0 || r->d->t[i].type != JSMN_OBJECT) {
        if (r->strict) fail(r, "must be a text object");
    } else if (oct_json_get_str(r->d, i, "type", t, sizeof t) != 0 ||
               (strcmp(t, "plain_text") != 0 && strcmp(t, "mrkdwn") != 0)) {
        if (r->strict) fail(r, "type must be plain_text or mrkdwn");
    } else if (plain && strcmp(t, "plain_text") != 0) {
        if (r->strict) fail(r, "must be plain_text");
    } else {
        if (mrkdwn) *mrkdwn = (uint8_t)(strcmp(t, "mrkdwn") == 0);
        out = req_str(r, i, "text", max);
    }
    pop(r, was);
    return out;
}
static char *opt_text(rd *r, int obj, const char *key, size_t max, int plain) {
    int i = oct_json_get(r->d, obj, key);
    return i < 0 ? NULL : text_obj(r, i, key, max, plain, NULL);
}

static int https_url(const char *u) { return u && !strncmp(u, "https://", 8) && u[8]; }

/* ---- elements ----------------------------------------------------------------- */

static void el_free(oct_bk_el *e) {
    if (!e) return;
    free(e->action_id); free(e->text); free(e->value); free(e->url); free(e->image_url); free(e->alt);
    for (size_t i = 0; i < e->n_opts; i++) {
        free(e->opts[i].text); free(e->opts[i].value); free(e->opts[i].description); free(e->opts[i].url);
    }
    free(e->opts);
    for (size_t i = 0; i < e->n_initial; i++) free(e->initial[i]);
    free(e->initial);
    if (e->confirm) {
        free(e->confirm->title); free(e->confirm->text); free(e->confirm->confirm); free(e->confirm->deny);
        free(e->confirm);
    }
    free(e->min); free(e->max);
}

static void add_initial(oct_bk_el *e, char *v) {
    if (!v) return;
    char **n = realloc(e->initial, (e->n_initial + 1) * sizeof *n);
    if (!n) { free(v); return; }
    e->initial = n;
    e->initial[e->n_initial++] = v;
}

static int read_option(rd *r, int o, oct_bk_option *out, size_t text_max, size_t value_max) {
    memset(out, 0, sizeof *out);
    if (o < 0 || r->d->t[o].type != JSMN_OBJECT) { fail(r, "must be an option object"); return -1; }
    out->text = text_obj(r, oct_json_get(r->d, o, "text"), "text", text_max, 0, NULL);
    out->value = opt_str(r, o, "value", value_max);
    if (r->strict && !out->value && oct_json_get(r->d, o, "url") < 0) {
        size_t was = push(r, ".value");
        fail(r, "is required");
        pop(r, was);
    }
    out->description = opt_text(r, o, "description", 75, 0);
    out->url = opt_str(r, o, "url", 3000);
    if (r->strict && out->url && !https_url(out->url)) fail(r, "url must be https");
    return r->failed ? -1 : 0;
}

/* options[] (and option_groups[].options[]): appended to e->opts. */
static void read_options(rd *r, int obj, oct_bk_el *e, size_t min, size_t max) {
    int ops = oct_json_get(r->d, obj, "options");
    int grp = oct_json_get(r->d, obj, "option_groups");
    size_t n = 0;
    int lists[101], nl = 0;
    if (ops >= 0) {
        if (r->d->t[ops].type != JSMN_ARRAY) { size_t w = push(r, ".options"); fail(r, "must be an array"); pop(r, w); return; }
        lists[nl++] = ops;
    }
    if (grp >= 0 && r->d->t[grp].type == JSMN_ARRAY) {
        int g = grp + 1;
        for (int k = 0; k < r->d->t[grp].size && nl < 100; k++) {
            int go = oct_json_get(r->d, g, "options");
            if (go >= 0 && r->d->t[go].type == JSMN_ARRAY) lists[nl++] = go;
            g = oct_json_skip(r->d, g);
        }
    }
    for (int l = 0; l < nl; l++) n += (size_t)r->d->t[lists[l]].size;
    if (r->strict && (n < min || n > max)) { fail(r, "needs %zu to %zu options", min, max); return; }
    if (!n) return;
    e->opts = calloc(n, sizeof *e->opts);
    if (!e->opts) return;
    for (int l = 0; l < nl && !r->failed; l++) {
        int o = lists[l] + 1;
        for (int k = 0; k < r->d->t[lists[l]].size && !r->failed; k++) {
            size_t w = push(r, ".options[%d]", k);
            read_option(r, o, &e->opts[e->n_opts], e->type == OCT_EL_CHECKBOXES || e->type == OCT_EL_RADIO_BUTTONS ? 150 : 75, 150);
            e->n_opts++;
            pop(r, w);
            o = oct_json_skip(r->d, o);
        }
    }
}

static void read_confirm(rd *r, int obj, oct_bk_el *e) {
    int c = oct_json_get(r->d, obj, "confirm");
    if (c < 0) return;
    size_t w = push(r, ".confirm");
    if (r->d->t[c].type != JSMN_OBJECT) { fail(r, "must be an object"); pop(r, w); return; }
    e->confirm = calloc(1, sizeof *e->confirm);
    if (e->confirm) {
        e->confirm->title = text_obj(r, oct_json_get(r->d, c, "title"), "title", 100, 1, NULL);
        e->confirm->text = text_obj(r, oct_json_get(r->d, c, "text"), "text", 300, 0, NULL);
        e->confirm->confirm = text_obj(r, oct_json_get(r->d, c, "confirm"), "confirm", 30, 1, NULL);
        e->confirm->deny = text_obj(r, oct_json_get(r->d, c, "deny"), "deny", 30, 1, NULL);
        char st[16] = "";
        if (oct_json_get_str(r->d, c, "style", st, sizeof st) == 0) e->confirm->danger = (uint8_t)!strcmp(st, "danger");
    }
    pop(r, w);
}

static uint32_t opt_u32(rd *r, int obj, const char *key, uint32_t max) {
    int i = oct_json_get(r->d, obj, key);
    uint64_t v = 0;
    if (i < 0) return 0;
    if (oct_json_u64(r->d, i, &v) != 0 || v > max) {
        size_t w = push(r, ".%s", key);
        if (r->strict) fail(r, "must be a whole number up to %u", max);
        pop(r, w);
        return 0;
    }
    return (uint32_t)v;
}

/* A number written as JSON (a number input's bounds): as text, or NULL. */
static char *num_text(rd *r, int obj, const char *key) {
    int i = oct_json_get(r->d, obj, key);
    if (i < 0) return NULL;
    const jsmntok_t *t = &r->d->t[i];
    size_t n = (size_t)(t->end - t->start);
    char *s = malloc(n + 1);
    if (!s) return NULL;
    memcpy(s, r->d->js + t->start, n);
    s[n] = '\0';
    char *end = NULL;
    (void)strtod(s, &end);
    if (!n || !end || *end) {
        size_t w = push(r, ".%s", key);
        if (r->strict) fail(r, "must be a number");
        pop(r, w);
        free(s);
        return NULL;
    }
    return s;
}

static int date_ok(const char *s) {
    return s && strlen(s) == 10 && s[4] == '-' && s[7] == '-' &&
           strspn(s, "0123456789-") == 10;
}
static int time_ok(const char *s) {
    return s && strlen(s) == 5 && s[2] == ':' && strspn(s, "0123456789:") == 5 &&
           (s[0] - '0') * 10 + (s[1] - '0') < 24 && (s[3] - '0') * 10 + (s[4] - '0') < 60;
}

static const struct { const char *name; uint8_t type, multi; } EL_NAMES[] = {
    { "plain_text", OCT_EL_TEXT, 0 }, { "mrkdwn", OCT_EL_TEXT, 0 }, { "image", OCT_EL_IMAGE, 0 },
    { "button", OCT_EL_BUTTON, 0 },
    { "static_select", OCT_EL_STATIC_SELECT, 0 }, { "multi_static_select", OCT_EL_STATIC_SELECT, 1 },
    { "external_select", OCT_EL_EXTERNAL_SELECT, 0 }, { "multi_external_select", OCT_EL_EXTERNAL_SELECT, 1 },
    { "users_select", OCT_EL_USERS_SELECT, 0 }, { "multi_users_select", OCT_EL_USERS_SELECT, 1 },
    { "conversations_select", OCT_EL_CONVERSATIONS_SELECT, 0 }, { "multi_conversations_select", OCT_EL_CONVERSATIONS_SELECT, 1 },
    { "channels_select", OCT_EL_CHANNELS_SELECT, 0 }, { "multi_channels_select", OCT_EL_CHANNELS_SELECT, 1 },
    { "overflow", OCT_EL_OVERFLOW, 0 },
    { "datepicker", OCT_EL_DATEPICKER, 0 }, { "timepicker", OCT_EL_TIMEPICKER, 0 }, { "datetimepicker", OCT_EL_DATETIMEPICKER, 0 },
    { "checkboxes", OCT_EL_CHECKBOXES, 0 }, { "radio_buttons", OCT_EL_RADIO_BUTTONS, 0 },
    { "plain_text_input", OCT_EL_PLAIN_TEXT_INPUT, 0 }, { "email_text_input", OCT_EL_EMAIL_INPUT, 0 },
    { "url_text_input", OCT_EL_URL_INPUT, 0 }, { "number_input", OCT_EL_NUMBER_INPUT, 0 },
    { "file_input", OCT_EL_FILE_INPUT, 0 },
};

const char *oct_blocks_el_name(const oct_bk_el *e) {
    if (!e) return "";
    for (size_t i = 0; i < sizeof EL_NAMES / sizeof *EL_NAMES; i++)
        if (EL_NAMES[i].type == e->type && EL_NAMES[i].multi == e->multi &&
            (e->type != OCT_EL_TEXT || (!strcmp(EL_NAMES[i].name, "mrkdwn")) == (e->mrkdwn != 0)))
            return EL_NAMES[i].name;
    return "element";
}

/* Which elements a place takes, as bits of 1u << OCT_EL_*. */
#define B(x) (1u << (x))
#define EL_SELECTS (B(OCT_EL_STATIC_SELECT) | B(OCT_EL_EXTERNAL_SELECT) | B(OCT_EL_USERS_SELECT) | \
                    B(OCT_EL_CONVERSATIONS_SELECT) | B(OCT_EL_CHANNELS_SELECT))
#define EL_PICKERS (B(OCT_EL_DATEPICKER) | B(OCT_EL_TIMEPICKER) | B(OCT_EL_DATETIMEPICKER))
#define EL_INPUTS  (B(OCT_EL_PLAIN_TEXT_INPUT) | B(OCT_EL_EMAIL_INPUT) | B(OCT_EL_URL_INPUT) | \
                    B(OCT_EL_NUMBER_INPUT) | B(OCT_EL_FILE_INPUT))
#define FOR_ACCESSORY (B(OCT_EL_BUTTON) | EL_SELECTS | B(OCT_EL_OVERFLOW) | EL_PICKERS | \
                       B(OCT_EL_CHECKBOXES) | B(OCT_EL_RADIO_BUTTONS) | B(OCT_EL_IMAGE))
#define FOR_ACTIONS   (B(OCT_EL_BUTTON) | EL_SELECTS | B(OCT_EL_OVERFLOW) | EL_PICKERS | \
                       B(OCT_EL_CHECKBOXES) | B(OCT_EL_RADIO_BUTTONS))
#define FOR_INPUT     (EL_SELECTS | EL_PICKERS | B(OCT_EL_CHECKBOXES) | B(OCT_EL_RADIO_BUTTONS) | EL_INPUTS)
#define FOR_CONTEXT   (B(OCT_EL_TEXT) | B(OCT_EL_IMAGE))

/* Element at token `o` into `e`, which must be one of `allowed`. */
static int read_el(rd *r, int o, oct_bk_el *e, uint32_t allowed) {
    memset(e, 0, sizeof *e);
    char t[40];
    if (type_of(r, o, t, sizeof t) != 0) return -1;
    size_t k = 0;
    for (; k < sizeof EL_NAMES / sizeof *EL_NAMES; k++) if (!strcmp(EL_NAMES[k].name, t)) break;
    if (k == sizeof EL_NAMES / sizeof *EL_NAMES || !(allowed & B(EL_NAMES[k].type))) {
        if (r->strict || k == sizeof EL_NAMES / sizeof *EL_NAMES) fail(r, "%s is not allowed here", t);
        return -1;
    }
    e->type = EL_NAMES[k].type;
    e->multi = EL_NAMES[k].multi;
    const oct_json *d = r->d;
    if (e->type == OCT_EL_TEXT) {
        e->mrkdwn = (uint8_t)!strcmp(t, "mrkdwn");
        e->text = req_str(r, o, "text", 3000);
        return r->failed ? -1 : 0;
    }
    if (e->type == OCT_EL_IMAGE) {
        e->image_url = req_str(r, o, "image_url", 3000);
        e->alt = req_str(r, o, "alt_text", 2000);
        if (r->strict && e->image_url && !https_url(e->image_url)) fail(r, "image_url must be https");
        return r->failed ? -1 : 0;
    }
    e->action_id = opt_str(r, o, "action_id", 255);
    unique(r, "action_id", e->action_id);
    read_confirm(r, o, e);
    switch (e->type) {
    case OCT_EL_BUTTON: {
        e->text = text_obj(r, oct_json_get(d, o, "text"), "text", 75, 1, NULL);
        e->value = opt_str(r, o, "value", 2000);
        e->url = opt_str(r, o, "url", 3000);
        if (r->strict && e->url && !https_url(e->url)) fail(r, "url must be https");
        char st[16] = "";
        if (oct_json_get_str(d, o, "style", st, sizeof st) == 0) {
            if (!strcmp(st, "primary")) e->style = OCT_EL_STYLE_PRIMARY;
            else if (!strcmp(st, "danger")) e->style = OCT_EL_STYLE_DANGER;
            else if (r->strict) fail(r, "style must be primary or danger");
        }
        break;
    }
    case OCT_EL_STATIC_SELECT:
        e->text = opt_text(r, o, "placeholder", 150, 1);
        read_options(r, o, e, 1, 100);
        goto initial_options;
    case OCT_EL_OVERFLOW:
        read_options(r, o, e, 1, 5);
        break;
    case OCT_EL_CHECKBOXES: case OCT_EL_RADIO_BUTTONS:
        read_options(r, o, e, 1, 10);
    initial_options: {
        /* initial_option(s): by value, each one of the options. */
        int io = oct_json_get(d, o, e->multi || e->type == OCT_EL_CHECKBOXES ? "initial_options" : "initial_option");
        if (io >= 0) {
            int one = d->t[io].type == JSMN_OBJECT;
            int n = one ? 1 : d->t[io].type == JSMN_ARRAY ? d->t[io].size : 0;
            int x = one ? io : io + 1;
            for (int q = 0; q < n && !r->failed; q++) {
                char v[160] = "";
                if (oct_json_get_str(d, x, "value", v, sizeof v) == 0) {
                    size_t m = 0;
                    for (; m < e->n_opts; m++) if (e->opts[m].value && !strcmp(e->opts[m].value, v)) break;
                    if (m == e->n_opts && r->strict) fail(r, "an initial option is not one of its options");
                    else add_initial(e, strdup(v));
                }
                x = oct_json_skip(d, x);
            }
        }
        e->max_selected = opt_u32(r, o, "max_selected_items", 100);
        break;
    }
    case OCT_EL_EXTERNAL_SELECT:
        e->text = opt_text(r, o, "placeholder", 150, 1);
        e->max_selected = opt_u32(r, o, "max_selected_items", 100);
        /* As the convention has it: 3 characters typed before it asks. */
        e->min_length = oct_json_get(d, o, "min_query_length") >= 0 ? opt_u32(r, o, "min_query_length", 100) : 3;
        break;
    case OCT_EL_USERS_SELECT: case OCT_EL_CONVERSATIONS_SELECT: case OCT_EL_CHANNELS_SELECT: {
        e->text = opt_text(r, o, "placeholder", 150, 1);
        e->max_selected = opt_u32(r, o, "max_selected_items", 100);
        static const char *const INIT[3][2] = { { "initial_user", "initial_users" },
                                                { "initial_conversation", "initial_conversations" },
                                                { "initial_channel", "initial_channels" } };
        const char *key = INIT[e->type - OCT_EL_USERS_SELECT][e->multi];
        int io = oct_json_get(d, o, key);
        if (io >= 0 && d->t[io].type == JSMN_STRING) add_initial(e, str_at(r, io, 32, key));
        else if (io >= 0 && d->t[io].type == JSMN_ARRAY) {
            int x = io + 1;
            for (int q = 0; q < d->t[io].size && !r->failed; q++) { add_initial(e, str_at(r, x, 32, key)); x = oct_json_skip(d, x); }
        }
        if (e->type == OCT_EL_CONVERSATIONS_SELECT) {
            int f = oct_json_get(d, o, "filter");
            int inc = f >= 0 ? oct_json_get(d, f, "include") : -1;
            if (inc >= 0 && d->t[inc].type == JSMN_ARRAY) {
                int x = inc + 1;
                for (int q = 0; q < d->t[inc].size; q++) {
                    e->conversation_filter |= (uint8_t)(tok_is(r, x, "public") ? 1 : tok_is(r, x, "private") ? 2 :
                                                        tok_is(r, x, "im") ? 4 : tok_is(r, x, "mpim") ? 8 : 0);
                    x = oct_json_skip(d, x);
                }
            }
        }
        break;
    }
    case OCT_EL_DATEPICKER: {
        e->text = opt_text(r, o, "placeholder", 150, 1);
        char *v = opt_str(r, o, "initial_date", 10);
        if (v && !date_ok(v) && r->strict) { fail(r, "initial_date must be YYYY-MM-DD"); free(v); v = NULL; }
        add_initial(e, v);
        break;
    }
    case OCT_EL_TIMEPICKER: {
        e->text = opt_text(r, o, "placeholder", 150, 1);
        char *v = opt_str(r, o, "initial_time", 5);
        if (v && !time_ok(v) && r->strict) { fail(r, "initial_time must be HH:mm"); free(v); v = NULL; }
        add_initial(e, v);
        break;
    }
    case OCT_EL_DATETIMEPICKER:
        add_initial(e, num_text(r, o, "initial_date_time"));
        break;
    case OCT_EL_PLAIN_TEXT_INPUT: case OCT_EL_EMAIL_INPUT: case OCT_EL_URL_INPUT: case OCT_EL_NUMBER_INPUT:
        e->text = opt_text(r, o, "placeholder", 150, 1);
        add_initial(e, opt_str(r, o, "initial_value", 3000));
        if (e->type == OCT_EL_PLAIN_TEXT_INPUT) {
            e->multiline = (uint8_t)is_true(r, o, "multiline");
            e->min_length = opt_u32(r, o, "min_length", 3000);
            e->max_length = opt_u32(r, o, "max_length", 3000);
            if (r->strict && e->max_length && e->min_length > e->max_length) fail(r, "min_length is more than max_length");
        }
        if (e->type == OCT_EL_NUMBER_INPUT) {
            int di = oct_json_get(d, o, "is_decimal_allowed");
            if (di < 0 && r->strict) { size_t w = push(r, ".is_decimal_allowed"); fail(r, "is required"); pop(r, w); }
            e->decimal = (uint8_t)is_true(r, o, "is_decimal_allowed");
            e->min = num_text(r, o, "min_value");
            e->max = num_text(r, o, "max_value");
        }
        break;
    case OCT_EL_FILE_INPUT: {
        e->max_files = opt_u32(r, o, "max_files", 10);
        break;
    }
    default:
        break;
    }
    return r->failed ? -1 : 0;
}

/* An elements[] array of `min`..`max` into b->els. */
static void read_els(rd *r, int obj, oct_bk_block *b, uint32_t allowed, size_t min, size_t max) {
    int a = oct_json_get(r->d, obj, "elements");
    size_t w = push(r, ".elements");
    if (a < 0 || r->d->t[a].type != JSMN_ARRAY) { if (r->strict) fail(r, "must be an array"); pop(r, w); return; }
    size_t n = (size_t)r->d->t[a].size;
    if (r->strict && (n < min || n > max)) { fail(r, "needs %zu to %zu elements", min, max); pop(r, w); return; }
    b->els = n ? calloc(n, sizeof *b->els) : NULL;
    int x = a + 1;
    for (size_t k = 0; k < n && b->els && !r->failed; k++) {
        size_t w2 = push(r, "[%zu]", k);
        if (read_el(r, x, &b->els[b->n_els], allowed) == 0) b->n_els++;
        else if (!r->strict) { el_free(&b->els[b->n_els]); r->failed = 0; }
        pop(r, w2);
        x = oct_json_skip(r->d, x);
    }
    pop(r, w);
}

/* ---- rich text: its words, as text ------------------------------------------------ */

typedef struct { char *p; size_t n, cap; int bad; } sbuf;
static void sb_put(sbuf *s, const char *t, size_t n) {
    if (s->bad || !n) return;
    if (s->n + n + 1 > s->cap) {
        size_t nc = (s->n + n + 1) * 2;
        char *q = realloc(s->p, nc);
        if (!q) { s->bad = 1; return; }
        s->p = q;
        s->cap = nc;
    }
    memcpy(s->p + s->n, t, n);
    s->n += n;
    s->p[s->n] = '\0';
}
static void sb_str(sbuf *s, const char *t) { if (t) sb_put(s, t, strlen(t)); }
static void sb_fmt(sbuf *s, const char *fmt, ...) {
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (k > 0) sb_put(s, tmp, (size_t)k < sizeof tmp ? (size_t)k : sizeof tmp - 1);
}
static char *sb_take(sbuf *s) {
    if (s->bad) { free(s->p); return NULL; }
    if (!s->p) return strdup("");
    return s->p;
}

/* One rich-text element's words: text, a link's text or address, a person,
 * a conversation, an emoji, a broadcast, a date, a group. */
static void rt_leaf(rd *r, int o, sbuf *s) {
    char t[24] = "", v[3001] = "";
    const oct_json *d = r->d;
    if (oct_json_get_str(d, o, "type", t, sizeof t) != 0) return;
    if (!strcmp(t, "text")) { if (oct_json_get_str(d, o, "text", v, sizeof v) == 0) sb_str(s, v); }
    else if (!strcmp(t, "link")) {
        if (oct_json_get_str(d, o, "text", v, sizeof v) == 0 && v[0]) sb_str(s, v);
        else if (oct_json_get_str(d, o, "url", v, sizeof v) == 0) sb_str(s, v);
    }
    else if (!strcmp(t, "user")) { if (oct_json_get_str(d, o, "user_id", v, 64) == 0) sb_fmt(s, "<@%s>", v); }
    else if (!strcmp(t, "channel")) { if (oct_json_get_str(d, o, "channel_id", v, 64) == 0) sb_fmt(s, "<#%s>", v); }
    else if (!strcmp(t, "usergroup")) { if (oct_json_get_str(d, o, "usergroup_id", v, 64) == 0) sb_fmt(s, "<!subteam^%s>", v); }
    else if (!strcmp(t, "emoji")) { if (oct_json_get_str(d, o, "name", v, 128) == 0) sb_fmt(s, ":%s:", v); }
    else if (!strcmp(t, "broadcast")) { if (oct_json_get_str(d, o, "range", v, 32) == 0) sb_fmt(s, "@%s", v); }
    else if (!strcmp(t, "date")) { if (oct_json_get_str(d, o, "fallback", v, sizeof v) == 0) sb_str(s, v); }
    else if (!strcmp(t, "color")) { if (oct_json_get_str(d, o, "value", v, 32) == 0) sb_str(s, v); }
}

static void rt_words(rd *r, int arr, sbuf *s, int depth) {
    const oct_json *d = r->d;
    if (arr < 0 || d->t[arr].type != JSMN_ARRAY || depth > 4) return;
    int x = arr + 1;
    for (int k = 0; k < d->t[arr].size; k++) {
        char t[32] = "";
        if (d->t[x].type == JSMN_OBJECT && oct_json_get_str(d, x, "type", t, sizeof t) == 0) {
            if (!strcmp(t, "rich_text_section") || !strcmp(t, "rich_text_quote") || !strcmp(t, "rich_text_preformatted")) {
                if (s->n && s->p[s->n - 1] != '\n') sb_str(s, "\n");
                if (!strcmp(t, "rich_text_quote")) sb_str(s, "> ");
                rt_words(r, oct_json_get(d, x, "elements"), s, depth + 1);
            } else if (!strcmp(t, "rich_text_list")) {
                char style[16] = "";
                (void)oct_json_get_str(d, x, "style", style, sizeof style);
                int items = oct_json_get(d, x, "elements");
                if (items >= 0 && d->t[items].type == JSMN_ARRAY) {
                    int y = items + 1;
                    for (int q = 0; q < d->t[items].size; q++) {
                        if (s->n && s->p[s->n - 1] != '\n') sb_str(s, "\n");
                        if (!strcmp(style, "ordered")) sb_fmt(s, "%d. ", q + 1);
                        else sb_str(s, "- ");
                        rt_words(r, oct_json_get(d, y, "elements"), s, depth + 1);
                        y = oct_json_skip(d, y);
                    }
                }
            } else {
                rt_leaf(r, x, s);
            }
        }
        x = oct_json_skip(d, x);
    }
}

/* ---- blocks ------------------------------------------------------------------------- */

static const char *const BK_NAMES[] = {
    "", "section", "header", "divider", "context", "actions", "input",
    "image", "rich_text", "markdown", "table", "file", "video"
};

const char *oct_blocks_type_name(int type) {
    return type > 0 && (size_t)type < sizeof BK_NAMES / sizeof *BK_NAMES ? BK_NAMES[type] : "block";
}

static void block_free(oct_bk_block *b) {
    free(b->raw_type); free(b->block_id); free(b->text);
    for (size_t i = 0; i < b->n_fields; i++) free(b->fields[i]);
    free(b->fields);
    if (b->accessory) { el_free(b->accessory); free(b->accessory); }
    for (size_t i = 0; i < b->n_els; i++) el_free(&b->els[i]);
    free(b->els);
    free(b->label); free(b->hint); free(b->image_url); free(b->alt); free(b->url);
    for (size_t i = 0; i < b->rows; i++) {
        for (size_t c = 0; c < b->cols; c++) free(b->cells[i][c]);
        free(b->cells[i]);
    }
    free(b->cells);
    memset(b, 0, sizeof *b);
}

static void read_table(rd *r, int o, oct_bk_block *b) {
    const oct_json *d = r->d;
    int rows = oct_json_get(d, o, "rows");
    size_t w = push(r, ".rows");
    if (rows < 0 || d->t[rows].type != JSMN_ARRAY) { if (r->strict) fail(r, "must be an array"); pop(r, w); return; }
    size_t nr = (size_t)d->t[rows].size, nc = 0;
    if (r->strict && (nr < 1 || nr > 100)) { fail(r, "needs 1 to 100 rows"); pop(r, w); return; }
    int x = rows + 1;
    for (size_t i = 0; i < nr; i++) {
        if (d->t[x].type == JSMN_ARRAY && (size_t)d->t[x].size > nc) nc = (size_t)d->t[x].size;
        x = oct_json_skip(d, x);
    }
    if (r->strict && nc > 20) { fail(r, "at most 20 cells in a row"); pop(r, w); return; }
    b->cells = nr ? calloc(nr, sizeof *b->cells) : NULL;
    if (!b->cells) { pop(r, w); return; }
    b->cols = nc;
    x = rows + 1;
    for (size_t i = 0; i < nr; i++) {
        b->cells[i] = calloc(nc ? nc : 1, sizeof **b->cells);
        if (!b->cells[i]) break;
        b->rows++;
        int y = x + 1;
        for (int c = 0; d->t[x].type == JSMN_ARRAY && c < d->t[x].size; c++) {
            char t[24] = "";
            if (d->t[y].type == JSMN_OBJECT && oct_json_get_str(d, y, "type", t, sizeof t) == 0) {
                if (!strcmp(t, "raw_text")) b->cells[i][c] = opt_str(r, y, "text", 3000);
                else if (!strcmp(t, "rich_text")) {
                    sbuf s = { 0 };
                    rt_words(r, oct_json_get(d, y, "elements"), &s, 0);
                    b->cells[i][c] = sb_take(&s);
                }
            }
            if (!b->cells[i][c]) b->cells[i][c] = strdup("");
            y = oct_json_skip(d, y);
        }
        for (size_t c = (size_t)(d->t[x].type == JSMN_ARRAY ? d->t[x].size : 0); c < nc; c++) b->cells[i][c] = strdup("");
        x = oct_json_skip(d, x);
    }
    pop(r, w);
}

static int read_block(rd *r, int o, oct_bk_block *b) {
    memset(b, 0, sizeof *b);
    char t[32];
    if (type_of(r, o, t, sizeof t) != 0) return -1;
    b->raw_type = strdup(t);
    size_t k = 1;
    for (; k < sizeof BK_NAMES / sizeof *BK_NAMES; k++) if (!strcmp(BK_NAMES[k], t)) break;
    const oct_json *d = r->d;
    b->block_id = opt_str(r, o, "block_id", 255);
    unique(r, "block_id", b->block_id);
    if (k == sizeof BK_NAMES / sizeof *BK_NAMES) {
        if (r->strict) { fail(r, "%s is not a block this workspace knows", t); return -1; }
        /* Shown by its text, when it has one. */
        int ti = oct_json_get(d, o, "text");
        if (ti >= 0 && d->t[ti].type == JSMN_OBJECT) b->text = opt_str(r, ti, "text", 0);
        else if (ti >= 0 && d->t[ti].type == JSMN_STRING) b->text = str_at(r, ti, 0, "text");
        b->type = OCT_BK_UNKNOWN;
        return 0;
    }
    b->type = (uint8_t)k;
    switch (b->type) {
    case OCT_BK_SECTION: {
        int ti = oct_json_get(d, o, "text"), fi = oct_json_get(d, o, "fields");
        if (ti >= 0) b->text = text_obj(r, ti, "text", 3000, 0, &b->mrkdwn);
        if (fi >= 0) {
            size_t w = push(r, ".fields");
            if (d->t[fi].type != JSMN_ARRAY || (r->strict && d->t[fi].size > 10)) fail(r, "at most 10 fields");
            else if (d->t[fi].size > 0) {
                b->fields = calloc((size_t)d->t[fi].size, sizeof *b->fields);
                int x = fi + 1;
                for (int q = 0; b->fields && q < d->t[fi].size && !r->failed; q++) {
                    size_t w2 = push(r, "[%d]", q);
                    uint8_t md = 0;
                    char *f = text_obj(r, x, "", 2000, 0, &md);
                    if (f) {
                        if (md && b->n_fields < 32) b->fields_mrkdwn |= 1u << b->n_fields;
                        b->fields[b->n_fields++] = f;
                    }
                    pop(r, w2);
                    x = oct_json_skip(d, x);
                }
            }
            pop(r, w);
        }
        if (r->strict && ti < 0 && fi < 0) fail(r, "needs text or fields");
        int ai = oct_json_get(d, o, "accessory");
        if (ai >= 0 && !r->failed) {
            size_t w = push(r, ".accessory");
            b->accessory = calloc(1, sizeof *b->accessory);
            if (b->accessory && read_el(r, ai, b->accessory, FOR_ACCESSORY) != 0) {
                el_free(b->accessory); free(b->accessory); b->accessory = NULL;
                if (!r->strict) r->failed = 0;
            }
            pop(r, w);
        }
        break;
    }
    case OCT_BK_HEADER:
        b->text = text_obj(r, oct_json_get(d, o, "text"), "text", 150, 1, NULL);
        break;
    case OCT_BK_DIVIDER:
        break;
    case OCT_BK_CONTEXT:
        read_els(r, o, b, FOR_CONTEXT, 1, 10);
        break;
    case OCT_BK_ACTIONS:
        read_els(r, o, b, FOR_ACTIONS, 1, 25);
        break;
    case OCT_BK_INPUT: {
        b->label = text_obj(r, oct_json_get(d, o, "label"), "label", 2000, 1, NULL);
        b->hint = opt_text(r, o, "hint", 2000, 1);
        b->optional = (uint8_t)is_true(r, o, "optional");
        b->dispatch_action = (uint8_t)is_true(r, o, "dispatch_action");
        int ei = oct_json_get(d, o, "element");
        size_t w = push(r, ".element");
        if (ei < 0) { if (r->strict) fail(r, "is required"); }
        else {
            b->els = calloc(1, sizeof *b->els);
            if (b->els && read_el(r, ei, b->els, FOR_INPUT) == 0) b->n_els = 1;
            else if (b->els) { el_free(b->els); if (!r->strict) r->failed = 0; }
        }
        pop(r, w);
        break;
    }
    case OCT_BK_IMAGE:
        b->image_url = req_str(r, o, "image_url", 3000);
        b->alt = req_str(r, o, "alt_text", 2000);
        b->text = opt_text(r, o, "title", 2000, 1);
        if (r->strict && b->image_url && !https_url(b->image_url)) fail(r, "image_url must be https");
        break;
    case OCT_BK_RICH_TEXT: {
        sbuf s = { 0 };
        int ei = oct_json_get(d, o, "elements");
        if (r->strict && (ei < 0 || d->t[ei].type != JSMN_ARRAY)) { size_t w = push(r, ".elements"); fail(r, "must be an array"); pop(r, w); }
        rt_words(r, ei, &s, 0);
        b->text = sb_take(&s);
        if (b->text && b->text[0] == '\n') memmove(b->text, b->text + 1, strlen(b->text));
        break;
    }
    case OCT_BK_MARKDOWN:
        b->text = req_str(r, o, "text", 12000);
        b->mrkdwn = 1;
        break;
    case OCT_BK_TABLE:
        read_table(r, o, b);
        break;
    case OCT_BK_FILE: {
        b->url = req_str(r, o, "external_id", 255);
        char *src = opt_str(r, o, "source", 16);
        if (r->strict && src && strcmp(src, "remote") != 0) fail(r, "source must be remote");
        free(src);
        break;
    }
    case OCT_BK_VIDEO:
        b->text = text_obj(r, oct_json_get(d, o, "title"), "title", 200, 1, NULL);
        b->url = req_str(r, o, "video_url", 3000);
        b->image_url = req_str(r, o, "thumbnail_url", 3000);
        b->alt = req_str(r, o, "alt_text", 2000);
        if (r->strict && ((b->url && !https_url(b->url)) || (b->image_url && !https_url(b->image_url))))
            fail(r, "its addresses must be https");
        break;
    default:
        break;
    }
    /* Input blocks belong in forms: a modal, the Home tab, or a message that
     * dispatches them. */
    return r->failed ? -1 : 0;
}

static int read_doc(rd *r, int arr, oct_bk_doc *out) {
    const oct_json *d = r->d;
    memset(out, 0, sizeof *out);
    size_t w = push(r, "blocks");
    if (arr < 0 || d->t[arr].type != JSMN_ARRAY) { fail(r, "must be an array"); pop(r, w); return -1; }
    size_t n = (size_t)d->t[arr].size;
    size_t max = r->surface == OCT_BK_SURFACE_MESSAGE ? OCT_BK_MAX_MESSAGE : OCT_BK_MAX_VIEW;
    if (n > max) { fail(r, "at most %zu blocks", max); pop(r, w); return -1; }
    out->b = n ? calloc(n, sizeof *out->b) : NULL;
    if (n && !out->b) { fail(r, "out of memory"); pop(r, w); return -1; }
    int x = arr + 1;
    for (size_t k = 0; k < n && !r->failed; k++) {
        size_t w2 = push(r, "[%zu]", k);
        if (read_block(r, x, &out->b[out->n]) == 0) out->n++;
        else {
            block_free(&out->b[out->n]);
            if (!r->strict) r->failed = 0;
        }
        pop(r, w2);
        x = oct_json_skip(d, x);
    }
    pop(r, w);
    if (r->failed) { oct_blocks_free(out); return -1; }
    return 0;
}

int oct_blocks_parse(const char *js, size_t len, int surface, int strict, oct_bk_doc *out, char *err, size_t cap) {
    memset(out, 0, sizeof *out);
    if (err && cap) err[0] = '\0';
    if (!js || len > OCT_BK_JSON_MAX) {
        if (err && cap) snprintf(err, cap, "blocks: at most %u bytes", OCT_BK_JSON_MAX);
        return -1;
    }
    oct_json d;
    if (oct_json_parse(&d, js, len) != 0 || d.n < 1) {
        if (err && cap) snprintf(err, cap, "blocks: not JSON");
        return -1;
    }
    rd r = { &d, strict, surface, err, cap, 0, "", 0, NULL, 0, 0 };
    int rc = read_doc(&r, 0, out);
    free(r.ids);
    oct_json_free(&d);
    return rc;
}

int oct_blocks_options_parse(const char *js, size_t len, int strict, oct_bk_el *out, char *err, size_t cap) {
    memset(out, 0, sizeof *out);
    out->type = OCT_EL_STATIC_SELECT;
    if (err && cap) err[0] = '\0';
    if (!js || len > OCT_BK_JSON_MAX) {
        if (err && cap) snprintf(err, cap, "options: at most %u bytes", OCT_BK_JSON_MAX);
        return -1;
    }
    oct_json d;
    if (oct_json_parse(&d, js, len) != 0 || d.n < 1 || d.t[0].type != JSMN_OBJECT) {
        if (err && cap) snprintf(err, cap, "options: not a JSON object");
        oct_json_free(&d);
        return -1;
    }
    rd r = { &d, strict, OCT_BK_SURFACE_MESSAGE, err, cap, 0, "", 0, NULL, 0, 0 };
    int ops = oct_json_get(&d, 0, "options"), grp = oct_json_get(&d, 0, "option_groups");
    if (grp >= 0 && d.t[grp].type != JSMN_ARRAY) fail(&r, "option_groups: must be an array");
    else if (grp >= 0 && d.t[grp].size > OCT_BK_OPTIONS_MAX) fail(&r, "option_groups: at most %d", OCT_BK_OPTIONS_MAX);
    else if (ops >= 0 || grp >= 0) read_options(&r, 0, out, 0, OCT_BK_OPTIONS_MAX);
    else if (strict) fail(&r, "options: needs options or option_groups");
    free(r.ids);
    oct_json_free(&d);
    if (r.failed) { oct_blocks_el_free(out); out->type = OCT_EL_STATIC_SELECT; return -1; }
    return 0;
}

void oct_blocks_el_free(oct_bk_el *e) {
    if (!e) return;
    el_free(e);
    memset(e, 0, sizeof *e);
}

void oct_blocks_free(oct_bk_doc *d) {
    if (!d) return;
    for (size_t i = 0; i < d->n; i++) block_free(&d->b[i]);
    free(d->b);
    d->b = NULL;
    d->n = 0;
}

int oct_blocks_view_parse(const char *js, size_t len, int strict, oct_bk_view *out, char *err, size_t cap) {
    memset(out, 0, sizeof *out);
    if (err && cap) err[0] = '\0';
    if (!js || len > OCT_BK_JSON_MAX) {
        if (err && cap) snprintf(err, cap, "view: at most %u bytes", OCT_BK_JSON_MAX);
        return -1;
    }
    oct_json d;
    if (oct_json_parse(&d, js, len) != 0 || d.n < 1 || d.t[0].type != JSMN_OBJECT) {
        if (err && cap) snprintf(err, cap, "view: not a JSON object");
        oct_json_free(&d);
        return -1;
    }
    char t[16] = "";
    rd r = { &d, strict, OCT_BK_SURFACE_MODAL, err, cap, 0, "", 0, NULL, 0, 0 };
    if (oct_json_get_str(&d, 0, "type", t, sizeof t) != 0 || (strcmp(t, "modal") != 0 && strcmp(t, "home") != 0)) {
        fail(&r, "view: type must be modal or home");
    } else {
        out->type = !strcmp(t, "modal") ? OCT_BK_VIEW_MODAL : OCT_BK_VIEW_HOME;
        r.surface = out->type == OCT_BK_VIEW_MODAL ? OCT_BK_SURFACE_MODAL : OCT_BK_SURFACE_HOME;
        size_t w = push(&r, "view");
        if (out->type == OCT_BK_VIEW_MODAL) {
            out->title = text_obj(&r, oct_json_get(&d, 0, "title"), "title", 24, 1, NULL);
            out->submit = opt_text(&r, 0, "submit", 24, 1);
            out->close = opt_text(&r, 0, "close", 24, 1);
        }
        out->callback_id = opt_str(&r, 0, "callback_id", 255);
        out->private_metadata = opt_str(&r, 0, "private_metadata", 3000);
        out->external_id = opt_str(&r, 0, "external_id", 255);
        out->clear_on_close = (uint8_t)is_true(&r, 0, "clear_on_close");
        out->notify_on_close = (uint8_t)is_true(&r, 0, "notify_on_close");
        pop(&r, w);
        if (!r.failed) {
            int bi = oct_json_get(&d, 0, "blocks");
            w = push(&r, "view.");
            if (read_doc(&r, bi, &out->doc) == 0 && strict && out->type == OCT_BK_VIEW_MODAL && !out->submit) {
                /* A modal with an input needs a submit button to send it. */
                for (size_t i = 0; i < out->doc.n; i++)
                    if (out->doc.b[i].type == OCT_BK_INPUT) { fail(&r, "a modal with inputs needs submit"); break; }
            }
            pop(&r, w);
        }
    }
    free(r.ids);
    oct_json_free(&d);
    if (r.failed) { oct_blocks_view_free(out); return -1; }
    return 0;
}

void oct_blocks_view_free(oct_bk_view *v) {
    if (!v) return;
    free(v->title); free(v->submit); free(v->close); free(v->callback_id); free(v->private_metadata); free(v->external_id);
    oct_blocks_free(&v->doc);
    memset(v, 0, sizeof *v);
}

/* ---- text forms (TUIKIT.md §Blocks) ----------------------------------------------- */

int oct_blocks_el_interactive(const oct_bk_el *e) {
    if (!e) return 0;
    switch (e->type) {
    case OCT_EL_BUTTON: case OCT_EL_STATIC_SELECT: case OCT_EL_EXTERNAL_SELECT: case OCT_EL_USERS_SELECT:
    case OCT_EL_CONVERSATIONS_SELECT: case OCT_EL_CHANNELS_SELECT: case OCT_EL_OVERFLOW:
    case OCT_EL_DATEPICKER: case OCT_EL_TIMEPICKER: case OCT_EL_DATETIMEPICKER:
    case OCT_EL_CHECKBOXES: case OCT_EL_RADIO_BUTTONS:
        return 1;
    default:
        return 0;
    }
}

static int is_on(const oct_bk_el *e, const char *value) {
    for (size_t i = 0; value && i < e->n_initial; i++) if (e->initial[i] && !strcmp(e->initial[i], value)) return 1;
    return 0;
}

static void el_text(sbuf *s, const oct_bk_el *e) {
    switch (e->type) {
    case OCT_EL_TEXT: sb_str(s, e->text); break;
    case OCT_EL_IMAGE: sb_fmt(s, "[image: %.200s]", e->alt ? e->alt : ""); break;
    case OCT_EL_BUTTON: sb_fmt(s, "[%.80s]", e->text ? e->text : "Button"); break;
    case OCT_EL_STATIC_SELECT: case OCT_EL_EXTERNAL_SELECT: case OCT_EL_USERS_SELECT:
    case OCT_EL_CONVERSATIONS_SELECT: case OCT_EL_CHANNELS_SELECT: {
        /* What is chosen, else the placeholder: "[Pick a colour v]". */
        sb_str(s, "[");
        if (e->n_initial) {
            for (size_t i = 0; i < e->n_initial; i++) {
                const char *shown = e->initial[i];
                for (size_t k = 0; k < e->n_opts; k++)
                    if (e->opts[k].value && !strcmp(e->opts[k].value, e->initial[i])) shown = e->opts[k].text;
                if (i) sb_str(s, ", ");
                sb_str(s, shown);
            }
        } else sb_str(s, e->text ? e->text : "Choose");
        sb_str(s, " v]");
        break;
    }
    case OCT_EL_OVERFLOW: sb_str(s, "[...]"); break;
    case OCT_EL_DATEPICKER: sb_fmt(s, "[date: %.40s]", e->n_initial ? e->initial[0] : e->text ? e->text : "none"); break;
    case OCT_EL_TIMEPICKER: sb_fmt(s, "[time: %.40s]", e->n_initial ? e->initial[0] : e->text ? e->text : "none"); break;
    case OCT_EL_DATETIMEPICKER: {
        char when[40] = "none";
        if (e->n_initial) oct_blocks_datetime_text(e->initial[0], when, sizeof when);
        sb_fmt(s, "[date and time: %s]", when);
        break;
    }
    case OCT_EL_CHECKBOXES: case OCT_EL_RADIO_BUTTONS:
        for (size_t k = 0; k < e->n_opts; k++) {
            if (k) sb_str(s, "\n");
            int on = is_on(e, e->opts[k].value);
            if (e->type == OCT_EL_CHECKBOXES) sb_str(s, on ? "[x] " : "[ ] ");
            else sb_str(s, on ? "(*) " : "( ) ");
            sb_str(s, e->opts[k].text);
        }
        break;
    case OCT_EL_PLAIN_TEXT_INPUT: case OCT_EL_EMAIL_INPUT: case OCT_EL_URL_INPUT: case OCT_EL_NUMBER_INPUT:
        sb_fmt(s, "[%.200s]", e->n_initial && e->initial[0] && e->initial[0][0] ? e->initial[0] : e->text ? e->text : "");
        break;
    case OCT_EL_FILE_INPUT: sb_str(s, "[file]"); break;
    default: break;
    }
}

static void block_text(sbuf *s, const oct_bk_block *b) {
    switch (b->type) {
    case OCT_BK_SECTION:
        if (b->text) { sb_str(s, b->text); sb_str(s, "\n"); }
        for (size_t i = 0; i < b->n_fields; i++) { sb_str(s, b->fields[i]); sb_str(s, "\n"); }
        if (b->accessory) { el_text(s, b->accessory); sb_str(s, "\n"); }
        break;
    case OCT_BK_HEADER: sb_str(s, b->text); sb_str(s, "\n"); break;
    case OCT_BK_DIVIDER: sb_str(s, "----\n"); break;
    case OCT_BK_CONTEXT:
        for (size_t i = 0; i < b->n_els; i++) { if (i) sb_str(s, " | "); el_text(s, &b->els[i]); }
        sb_str(s, "\n");
        break;
    case OCT_BK_ACTIONS:
        for (size_t i = 0; i < b->n_els; i++) {
            if (i) sb_str(s, b->els[i].type == OCT_EL_CHECKBOXES || b->els[i].type == OCT_EL_RADIO_BUTTONS ? "\n" : " ");
            el_text(s, &b->els[i]);
        }
        sb_str(s, "\n");
        break;
    case OCT_BK_INPUT:
        sb_fmt(s, "%.200s%s: ", b->label ? b->label : "", b->optional ? " (optional)" : "");
        if (b->n_els) {
            if (b->els[0].type == OCT_EL_CHECKBOXES || b->els[0].type == OCT_EL_RADIO_BUTTONS) sb_str(s, "\n");
            el_text(s, &b->els[0]);
        }
        sb_str(s, "\n");
        if (b->hint) { sb_str(s, b->hint); sb_str(s, "\n"); }
        break;
    case OCT_BK_IMAGE:
        sb_fmt(s, "[image: %.200s]%s%.200s\n", b->alt ? b->alt : "", b->text ? " " : "", b->text ? b->text : "");
        break;
    case OCT_BK_RICH_TEXT: case OCT_BK_MARKDOWN:
        if (b->text && b->text[0]) { sb_str(s, b->text); sb_str(s, "\n"); }
        break;
    case OCT_BK_TABLE:
        for (size_t i = 0; i < b->rows; i++) {
            for (size_t c = 0; c < b->cols; c++) { if (c) sb_str(s, " | "); sb_str(s, b->cells[i][c]); }
            sb_str(s, "\n");
        }
        break;
    case OCT_BK_FILE: sb_str(s, "[file]\n"); break;
    case OCT_BK_VIDEO:
        sb_fmt(s, "[video: %.200s] ", b->text ? b->text : "");
        sb_str(s, b->url);
        sb_str(s, "\n");
        break;
    default:
        if (b->text && b->text[0]) { sb_str(s, b->text); sb_str(s, "\n"); }
        else sb_fmt(s, "[%.40s block]\n", b->raw_type ? b->raw_type : "unknown");
        break;
    }
}

char *oct_blocks_block_text(const oct_bk_block *b) {
    sbuf s = { 0 };
    if (b) block_text(&s, b);
    return sb_take(&s);
}

char *oct_blocks_el_text(const oct_bk_el *e) {
    sbuf s = { 0 };
    if (e) el_text(&s, e);
    return sb_take(&s);
}

char *oct_blocks_text(const oct_bk_doc *d) {
    sbuf s = { 0 };
    for (size_t i = 0; d && i < d->n; i++) block_text(&s, &d->b[i]);
    return sb_take(&s);
}

size_t oct_blocks_choices(const oct_bk_doc *d, oct_bk_choice *out, size_t cap) {
    size_t n = 0;
    for (size_t i = 0; d && i < d->n && n < cap; i++) {
        const oct_bk_block *b = &d->b[i];
        if (b->accessory && oct_blocks_el_interactive(b->accessory)) out[n++] = (oct_bk_choice){ i, -1, b->accessory };
        if (b->type != OCT_BK_ACTIONS && b->type != OCT_BK_INPUT) continue;
        for (size_t k = 0; k < b->n_els && n < cap; k++)
            if (oct_blocks_el_interactive(&b->els[k]) || b->type == OCT_BK_INPUT)
                out[n++] = (oct_bk_choice){ i, (int)k, &b->els[k] };
    }
    return n;
}

char *oct_blocks_mrkdwn(const char *s) {
    sbuf o = { 0 };
    if (!s) return strdup("");
    for (const char *p = s; *p; ) {
        if (*p == '&') {
            if (!strncmp(p, "&amp;", 5)) { sb_put(&o, "&", 1); p += 5; continue; }
            if (!strncmp(p, "&lt;", 4))  { sb_put(&o, "<", 1); p += 4; continue; }
            if (!strncmp(p, "&gt;", 4))  { sb_put(&o, ">", 1); p += 4; continue; }
        }
        if (*p == '<') {
            const char *e = strchr(p + 1, '>');
            const char *nl = strchr(p + 1, '\n');
            if (e && (!nl || nl > e) && e > p + 1) {
                size_t n = (size_t)(e - p - 1);
                const char *in = p + 1, *bar = memchr(in, '|', n);
                size_t un = bar ? (size_t)(bar - in) : n;
                if (memchr(in, ' ', un)) { sb_put(&o, p, 1); p++; continue; }   /* a plain "<": not a reference */
                if (in[0] == '@') {                       /* a person: the format's own */
                    sb_put(&o, p, (size_t)(e - p) + 1);
                } else if (in[0] == '!') {
                    const char *k = in + 1;
                    size_t kn = un - 1;
                    if ((kn == 4 && !strncmp(k, "here", 4)) || (kn == 7 && !strncmp(k, "channel", 7)) || (kn == 8 && !strncmp(k, "everyone", 8))) {
                        sb_put(&o, "@", 1);
                        sb_put(&o, k, kn);
                    } else if (bar) sb_put(&o, bar + 1, (size_t)(e - bar - 1));
                    else sb_put(&o, p, (size_t)(e - p) + 1);
                } else if (in[0] == '#') {
                    if (bar) { sb_put(&o, "#", 1); sb_put(&o, bar + 1, (size_t)(e - bar - 1)); }
                    else sb_put(&o, p, (size_t)(e - p) + 1);
                } else if (bar) {
                    sb_put(&o, "[", 1);
                    sb_put(&o, bar + 1, (size_t)(e - bar - 1));
                    sb_put(&o, "](", 2);
                    sb_put(&o, in, un);
                    sb_put(&o, ")", 1);
                } else {
                    sb_put(&o, in, un);
                }
                p = e + 1;
                continue;
            }
        }
        sb_put(&o, p, 1);
        p++;
    }
    return sb_take(&o);
}

void oct_blocks_datetime_text(const char *secs, char *out, size_t cap) {
    if (!cap) return;
    char *end = NULL;
    long long t = secs ? strtoll(secs, &end, 10) : 0;
    if (!secs || end == secs || *end || t < 0) { snprintf(out, cap, "%s", secs ? secs : ""); return; }
    long long days = t / 86400, rem = t % 86400;
    /* civil from days (Howard Hinnant's), from 1970-01-01 */
    long long z = days + 719468, era = z / 146097;
    long long doe = z - era * 146097, yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long long y = yoe + era * 400, doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    long long d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9;
    if (m <= 2) y++;
    snprintf(out, cap, "%04lld-%02lld-%02lld %02lld:%02lld UTC", y, m, d, rem / 3600, (rem / 60) % 60);
}

/* Whether `v` (values one a line) holds `want`. */
static int has_line(const char *v, const char *want) {
    if (!v || !want) return 0;
    size_t n = strlen(want);
    for (const char *p = v; *p; ) {
        const char *e = strchr(p, '\n');
        size_t k = e ? (size_t)(e - p) : strlen(p);
        if (k == n && !memcmp(p, want, n)) return 1;
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

int oct_blocks_chosen(const oct_bk_el *e, const char *value, size_t k) {
    if (!e || k >= e->n_opts) return 0;
    const char *v = e->opts[k].value;
    if (value) return has_line(value, v);
    for (size_t i = 0; i < e->n_initial; i++)
        if (v && !strcmp(e->initial[i], v)) return 1;
    return 0;
}

char *oct_blocks_toggle(const oct_bk_el *e, const char *value, int opt) {
    if (!e || opt < 0 || (size_t)opt >= e->n_opts) return strdup(value ? value : "");
    int many = e->multi || e->type == OCT_EL_CHECKBOXES;
    if (!many) return strdup(e->opts[opt].value ? e->opts[opt].value : "");
    size_t cap = 1;
    for (size_t k = 0; k < e->n_opts; k++) cap += (e->opts[k].value ? strlen(e->opts[k].value) : 0) + 1;
    char *o = malloc(cap);
    if (!o) return NULL;
    size_t n = 0;
    for (size_t k = 0; k < e->n_opts; k++) {
        int on = oct_blocks_chosen(e, value, k);
        if ((int)k == opt) on = !on;
        if (!on || !e->opts[k].value) continue;
        if (n) o[n++] = '\n';
        size_t l = strlen(e->opts[k].value);
        memcpy(o + n, e->opts[k].value, l);
        n += l;
    }
    o[n] = '\0';
    return o;
}

const char *oct_blocks_prompt(const oct_bk_el *e) {
    switch (e ? e->type : 0) {
    case OCT_EL_DATEPICKER:           return "Date (YYYY-MM-DD)";
    case OCT_EL_TIMEPICKER:           return "Time (HH:MM)";
    case OCT_EL_DATETIMEPICKER:       return "Date and time (YYYY-MM-DD HH:MM)";
    case OCT_EL_EMAIL_INPUT:          return "Email address";
    case OCT_EL_URL_INPUT:            return "Address (https://...)";
    case OCT_EL_NUMBER_INPUT:         return "Number";
    case OCT_EL_USERS_SELECT:         return "Person's name";
    case OCT_EL_CONVERSATIONS_SELECT: return "Conversation's name";
    case OCT_EL_CHANNELS_SELECT:      return "Channel's name";
    case OCT_EL_EXTERNAL_SELECT:      return "Search";
    case OCT_EL_FILE_INPUT:           return "Shared files' ids (F...), separated by commas";
    default:                          return "Text";
    }
}

static int ans_digits(const char *s, int n) {
    for (int i = 0; i < n; i++) if (s[i] < '0' || s[i] > '9') return 0;
    return 1;
}
static int ans_num(const char *s, int n) {
    int v = 0;
    for (int i = 0; i < n; i++) v = v * 10 + (s[i] - '0');
    return v;
}
static int ans_date(const char *s, int *y, int *m, int *d) {
    if (strlen(s) < 10 || !ans_digits(s, 4) || s[4] != '-' || !ans_digits(s + 5, 2) || s[7] != '-' || !ans_digits(s + 8, 2)) return 0;
    *y = ans_num(s, 4); *m = ans_num(s + 5, 2); *d = ans_num(s + 8, 2);
    static const int mdays[] = { 31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (*m < 1 || *m > 12 || *d < 1 || *d > mdays[*m - 1]) return 0;
    if (*m == 2 && *d == 29 && !((*y % 4 == 0 && *y % 100 != 0) || *y % 400 == 0)) return 0;
    return 1;
}
static int ans_time(const char *s, int *h, int *mi) {
    if (strlen(s) < 5 || !ans_digits(s, 2) || s[2] != ':' || !ans_digits(s + 3, 2)) return 0;
    *h = ans_num(s, 2); *mi = ans_num(s + 3, 2);
    return *h < 24 && *mi < 60;
}
/* Days from 1970-01-01 to y-m-d (Howard Hinnant's days_from_civil). */
static long long ans_days(int y, int m, int d) {
    y -= m <= 2;
    long long era = (y >= 0 ? y : y - 399) / 400;
    long long yoe = y - era * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static size_t chars(const char *s) {
    size_t n = 0;
    for (; *s; s++) if (((unsigned char)*s & 0xC0) != 0x80) n++;
    return n;
}

int oct_blocks_answer(const oct_bk_el *e, const char *in, int tz_min, char *out, size_t cap, char *err, size_t ecap) {
    char t[512];
    size_t n = 0;
    /* Trimmed, but for text, whose spaces are the person's. */
    const char *p = in ? in : "";
    int text = e && e->type == OCT_EL_PLAIN_TEXT_INPUT;
    if (!text) while (*p == ' ' || *p == '\t') p++;
    snprintf(t, sizeof t, "%s", p);
    n = strlen(t);
    if (!text) while (n && (t[n - 1] == ' ' || t[n - 1] == '\t')) t[--n] = '\0';
    err[0] = '\0';
    if (!e) { snprintf(err, ecap, "nothing to answer"); return -1; }
    int y, m, d, h, mi;
    switch (e->type) {
    case OCT_EL_DATEPICKER:
        if (strlen(t) != 10 || !ans_date(t, &y, &m, &d)) { snprintf(err, ecap, "a date is written YYYY-MM-DD"); return -1; }
        snprintf(out, cap, "%s", t);
        return 0;
    case OCT_EL_TIMEPICKER:
        if (strlen(t) != 5 || !ans_time(t, &h, &mi)) { snprintf(err, ecap, "a time is written HH:MM, 00:00 to 23:59"); return -1; }
        snprintf(out, cap, "%s", t);
        return 0;
    case OCT_EL_DATETIMEPICKER: {
        if (strlen(t) != 16 || !ans_date(t, &y, &m, &d) || t[10] != ' ' || !ans_time(t + 11, &h, &mi)) {
            snprintf(err, ecap, "a date and time is written YYYY-MM-DD HH:MM");
            return -1;
        }
        long long secs = ans_days(y, m, d) * 86400 + h * 3600 + mi * 60 - (long long)tz_min * 60;
        snprintf(out, cap, "%lld", secs);
        return 0;
    }
    case OCT_EL_NUMBER_INPUT: {
        char *end = NULL;
        if (!t[0]) break;
        double v = strtod(t, &end);
        if (end == t || *end) { snprintf(err, ecap, "a number, like 3%s", e->decimal ? " or 2.5" : ""); return -1; }
        if (!e->decimal && strchr(t, '.')) { snprintf(err, ecap, "a whole number"); return -1; }
        if (e->min && v < strtod(e->min, NULL)) { snprintf(err, ecap, "at least %s", e->min); return -1; }
        if (e->max && v > strtod(e->max, NULL)) { snprintf(err, ecap, "at most %s", e->max); return -1; }
        snprintf(out, cap, "%s", t);
        return 0;
    }
    case OCT_EL_EMAIL_INPUT: {
        const char *at = strchr(t, '@');
        if (t[0] && (!at || at == t || !strchr(at, '.') || strchr(t, ' ') || at[1] == '.')) { snprintf(err, ecap, "an email address, like ada@example.com"); return -1; }
        break;
    }
    case OCT_EL_FILE_INPUT: {
        /* Files already shared, by their ids: one a line. */
        size_t o = 0, count = 0;
        for (const char *q = t; ; ) {
            while (*q == ' ' || *q == ',') q++;
            if (!*q) break;
            const char *s0 = q;
            while (*q && *q != ',' && *q != ' ') q++;
            size_t k = (size_t)(q - s0);
            int ok = k >= 2 && k < 24 && s0[0] == 'F';
            for (size_t i = 1; ok && i < k; i++) ok = s0[i] >= '0' && s0[i] <= '9';
            if (!ok) { snprintf(err, ecap, "a file's id is F and its number"); return -1; }
            if (e->max_files && ++count > e->max_files) { snprintf(err, ecap, "at most %u files", (unsigned)e->max_files); return -1; }
            if (o + k + 2 > cap) { snprintf(err, ecap, "too many files"); return -1; }
            if (o) out[o++] = '\n';
            memcpy(out + o, s0, k);
            o += k;
        }
        out[o] = '\0';
        return 0;
    }
    case OCT_EL_URL_INPUT:
        if (t[0] && (strncmp(t, "https://", 8) && strncmp(t, "http://", 7))) { snprintf(err, ecap, "an address starting https://"); return -1; }
        if (t[0] && strchr(t, ' ')) { snprintf(err, ecap, "an address has no spaces"); return -1; }
        break;
    default:
        break;
    }
    if (e->type == OCT_EL_PLAIN_TEXT_INPUT || e->type == OCT_EL_EMAIL_INPUT || e->type == OCT_EL_URL_INPUT || e->type == OCT_EL_NUMBER_INPUT) {
        size_t c = chars(t);
        if (e->min_length && c < e->min_length) { snprintf(err, ecap, "at least %u characters", (unsigned)e->min_length); return -1; }
        if (e->max_length && c > e->max_length) { snprintf(err, ecap, "at most %u characters", (unsigned)e->max_length); return -1; }
    }
    snprintf(out, cap, "%s", t);
    return 0;
}

int oct_blocks_errors(const char *json, const oct_bk_doc *d, char (*lines)[200], int cap) {
    oct_json j;
    if (!json || !json[0] || cap <= 0 || oct_json_parse(&j, json, strlen(json)) != 0) return 0;
    int n = 0;
    if (j.n > 0 && j.t[0].type == JSMN_OBJECT)
        for (int i = 1; i < j.n && n < cap; ) {
            char key[256], msg[160];
            int v = i + 1;
            if (v < j.n && oct_json_str(&j, i, key, sizeof key) == 0 && oct_json_str(&j, v, msg, sizeof msg) == 0) {
                const char *label = NULL;
                for (size_t b = 0; key[0] && d && b < d->n && !label; b++)
                    if (d->b[b].block_id && !strcmp(d->b[b].block_id, key))
                        label = d->b[b].label ? d->b[b].label : d->b[b].block_id;
                if (label) snprintf(lines[n++], 200, "%s: %s", label, msg);
                else snprintf(lines[n++], 200, "%s", msg);
            }
            i = v < j.n ? oct_json_skip(&j, v) : j.n;
        }
    oct_json_free(&j);
    return n;
}
