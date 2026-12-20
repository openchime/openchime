/* The HTTP API's pure parts: see webapi.h. */

#include "ocd/webapi.h"

#include "ocd/jwt.h"     /* ocd_base64url_encode / _decode */
#include "oct/json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef OC_TEST_SEAMS
#include <stdatomic.h>
#endif

/* --- a message's ts --------------------------------------------------------- */

size_t ocd_webapi_ts(char out[OCD_WEBAPI_TS_MAX], uint64_t created_ms, uint64_t id) {
    int n = snprintf(out, OCD_WEBAPI_TS_MAX, "%llu.%06llu", (unsigned long long)(created_ms / 1000u),
                     (unsigned long long)id);
    return n > 0 && n < OCD_WEBAPI_TS_MAX ? (size_t)n : 0;
}

/* Up to 20 digits at `s`, as a number: the count read, or -1 for none, too
 * many, or a value past 64 bits. */
static int digits(const char *s, size_t len, uint64_t *v) {
    size_t i = 0;
    uint64_t x = 0;
    while (i < len && s[i] >= '0' && s[i] <= '9') {
        uint64_t d = (uint64_t)(s[i] - '0');
        if (i == 20 || x > (UINT64_MAX - d) / 10u) return -1;
        x = x * 10u + d;
        i++;
    }
    if (i == 0) return -1;
    *v = x;
    return (int)i;
}

int ocd_webapi_ts_parse(const char *s, size_t len, uint64_t *sec, uint64_t *frac, int *frac_digits) {
    if (!s) return -1;
    uint64_t whole = 0, part = 0;
    int a = digits(s, len, &whole);
    if (a < 0) return -1;
    int b = 0;
    if ((size_t)a < len) {
        if (s[a] != '.') return -1;
        b = digits(s + a + 1, len - (size_t)a - 1, &part);
        if (b < 0 || (size_t)a + 1 + (size_t)b != len) return -1;
    }
    *sec = whole;
    *frac = part;
    *frac_digits = b;
    return 0;
}

int ocd_webapi_ts_names(uint64_t sec, uint64_t frac, int frac_digits, uint64_t id, uint64_t created_ms) {
    return frac_digits >= 6 && frac == id && sec == created_ms / 1000u;
}

/* --- ids -------------------------------------------------------------------- */

int ocd_webapi_id(const char *s, size_t len, char kind, uint64_t *id) {
    if (!s || len < 2 || s[0] != kind) return -1;
    uint64_t v = 0;
    int n = digits(s + 1, len - 1, &v);
    if (n < 0 || (size_t)n != len - 1 || v == 0) return -1;   /* no row is 0 */
    *id = v;
    return 0;
}

/* --- the arguments ---------------------------------------------------------- */

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Percent-decode a form's part ('+' a space) into a new string: NULL when it
 * is malformed, holds a NUL, or memory runs out. */
static char *form_decode(const char *s, size_t n, size_t *outlen) {
    char *o = malloc(n + 1);
    if (!o) return NULL;
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '+') c = ' ';
        else if (c == '%') {
            if (i + 2 >= n) { free(o); return NULL; }
            int h = hexval(s[i + 1]), l = hexval(s[i + 2]);
            if (h < 0 || l < 0) { free(o); return NULL; }
            c = (char)(h * 16 + l);
            i += 2;
        }
        if (c == '\0') { free(o); return NULL; }
        o[k++] = c;
    }
    o[k] = '\0';
    if (outlen) *outlen = k;
    return o;
}

static int has_arg(const ocd_webapi_args *a, const char *name) {
    for (size_t i = 0; i < a->n; i++)
        if (strcmp(a->a[i].name, name) == 0) return 1;
    return 0;
}

/* Add `name` = `value` (both taken), keeping a first value: 0, or -1 when the
 * table is full (both freed). */
static int add_arg(ocd_webapi_args *a, char *name, char *value, size_t vlen) {
    if (has_arg(a, name)) { free(name); free(value); return 0; }
    if (a->n == OCD_WEBAPI_ARGS_MAX) { free(name); free(value); return -1; }
    a->a[a->n].name = name;
    a->a[a->n].value = value;
    a->a[a->n].value_len = vlen;
    a->n++;
    return 0;
}

static int read_form(const char *s, size_t n, ocd_webapi_args *out) {
    size_t i = 0;
    while (i < n) {
        size_t e = i;
        while (e < n && s[e] != '&') e++;
        if (e > i) {
            size_t eq = i;
            while (eq < e && s[eq] != '=') eq++;
            size_t nl = 0, vl = 0;
            char *name = form_decode(s + i, eq - i, &nl);
            char *value = form_decode(eq < e ? s + eq + 1 : "", eq < e ? e - eq - 1 : 0, &vl);
            if (!name || !value || !nl) { free(name); free(value); return -1; }
            if (add_arg(out, name, value, vl) != 0) return -1;
        }
        i = e + 1;
    }
    return 0;
}

static int read_json(const char *s, size_t n, ocd_webapi_args *out) {
    oct_json d;
    if (oct_json_parse(&d, s, n) != 0) return -1;
    int rc = -1;
    if (d.n < 1 || d.t[0].type != JSMN_OBJECT) goto done;
    for (int i = 1; i < d.n;) {
        if (d.t[i].type != JSMN_STRING || i + 1 >= d.n) goto done;
        size_t kraw = (size_t)(d.t[i].end - d.t[i].start);
        char *name = malloc(kraw + 1);
        if (!name || oct_json_str(&d, i, name, kraw + 1) != 0 || !name[0]) { free(name); goto done; }
        int v = i + 1;
        const jsmntok_t *t = &d.t[v];
        size_t raw = (size_t)(t->end - t->start);
        char *value = malloc(raw + 1);
        size_t vl = 0;
        if (!value) { free(name); goto done; }
        if (t->type == JSMN_STRING) {
            long u = oct_json_unescape(s + t->start, raw, value, raw + 1);
            if (u < 0 || memchr(value, '\0', (size_t)u)) { free(name); free(value); goto done; }
            vl = (size_t)u;
        } else {
            memcpy(value, s + t->start, raw);
            vl = raw;
        }
        value[vl] = '\0';
        if (add_arg(out, name, value, vl) != 0) goto done;
        i = oct_json_skip(&d, v);
    }
    rc = 0;
done:
    oct_json_free(&d);
    return rc;
}

int ocd_webapi_args_read(const char *query, size_t qlen, const char *body, size_t blen, int is_json, int is_form,
                        ocd_webapi_args *out) {
    memset(out, 0, sizeof *out);
    if (query && qlen && read_form(query, qlen, out) != 0) return -1;
    if (!body || !blen) return 0;
    if (is_json) return read_json(body, blen, out);
    if (is_form) return read_form(body, blen, out);
    return -1;
}

void ocd_webapi_args_free(ocd_webapi_args *a) {
    for (size_t i = 0; i < a->n; i++) { free(a->a[i].name); free(a->a[i].value); }
    a->n = 0;
}

#ifdef OC_TEST_SEAMS
typedef void (*seam_read_fn)(const char *, void *);
typedef void (*seam_answered_fn)(const char *, const char *, size_t, void *);
typedef void (*seam_sent_fn)(const char *, const char *, void *);
static _Atomic seam_read_fn g_seam_read;
static void *_Atomic g_seam_read_ctx;

void ocd_webapi_seam_on_read(void (*fn)(const char *name, void *ctx), void *ctx) {
    atomic_store(&g_seam_read_ctx, ctx);
    atomic_store(&g_seam_read, fn);
}

static _Atomic seam_answered_fn g_seam_answered;
static _Atomic seam_sent_fn g_seam_sent;
static void *_Atomic g_seam_traffic_ctx;

void ocd_webapi_seam_on_traffic(void (*answered)(const char *method, const char *body, size_t len, void *ctx),
                                void (*sent)(const char *kind, const char *body, void *ctx), void *ctx) {
    atomic_store(&g_seam_traffic_ctx, ctx);
    atomic_store(&g_seam_answered, answered);
    atomic_store(&g_seam_sent, sent);
}
void ocd_webapi_seam_answered(const char *method, const char *body, size_t len) {
    seam_answered_fn fn = atomic_load(&g_seam_answered);
    if (fn) fn(method, body, len, atomic_load(&g_seam_traffic_ctx));
}
void ocd_webapi_seam_sent(const char *kind, const char *body) {
    seam_sent_fn fn = atomic_load(&g_seam_sent);
    if (fn) fn(kind, body, atomic_load(&g_seam_traffic_ctx));
}
#endif

const char *ocd_webapi_get(const ocd_webapi_args *a, const char *name, size_t *len) {
#ifdef OC_TEST_SEAMS
    seam_read_fn fn = atomic_load(&g_seam_read);
    if (fn) fn(name, atomic_load(&g_seam_read_ctx));
#endif
    for (size_t i = 0; i < a->n; i++)
        if (strcmp(a->a[i].name, name) == 0) {
            if (len) *len = a->a[i].value_len;
            return a->a[i].value;
        }
    return NULL;
}

int ocd_webapi_arg_u64(const ocd_webapi_args *a, const char *name, uint64_t *v) {
    size_t n = 0;
    const char *s = ocd_webapi_get(a, name, &n);
    if (!s) return 1;
    uint64_t x = 0;
    int k = digits(s, n, &x);
    if (k < 0 || (size_t)k != n) return -1;
    *v = x;
    return 0;
}

int ocd_webapi_arg_bool(const ocd_webapi_args *a, const char *name, int dflt) {
    const char *s = ocd_webapi_get(a, name, NULL);
    if (!s) return dflt;
    if (!strcmp(s, "true") || !strcmp(s, "1")) return 1;
    if (!strcmp(s, "false") || !strcmp(s, "0")) return 0;
    return -1;
}

int ocd_webapi_arg_id(const ocd_webapi_args *a, const char *name, char kind, uint64_t *id) {
    size_t n = 0;
    const char *s = ocd_webapi_get(a, name, &n);
    if (!s) return 1;
    return ocd_webapi_id(s, n, kind, id) == 0 ? 0 : -1;
}

/* --- the methods ------------------------------------------------------------ */

#define R OCD_WEBAPI_READ
#define S OCD_WEBAPI_SEARCH
#define P OCD_WEBAPI_POST
#define F OCD_WEBAPI_FREE

/* Each method's arguments, as its handler reads them (ocd_webapi_argdef). */
static const ocd_webapi_argdef A_AUTH_TEST[] = {
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_API_TEST[] = {
    { "error", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "An error to be answered with instead" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CHAT_POST[] = {
    { "channel", OCD_WA_ARG_ID, "CDU", 1, "channel_not_found", "channel_not_found", "Where: a channel (C…), or for a bot a DM (D…) or a person (U…)" },
    { "text", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "The message's text, in the convention's markup" },
    { "blocks", OCD_WA_ARG_JSON, NULL, 0, NULL, NULL, "Block Kit blocks, a JSON array" },
    { "thread_ts", OCD_WA_ARG_TS, NULL, 0, NULL, "thread_not_found", "Reply in the thread of this message" },
    { "reply_broadcast", OCD_WA_ARG_BOOL, NULL, 0, NULL, "invalid_arguments", "A reply also sent to the channel" },
    { "username", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "A bot's name for this message" },
    { "icon_emoji", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "A bot's icon for this message, an emoji's :name:" },
    { "icon_url", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "A bot's icon for this message, an address" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CHAT_UPDATE[] = {
    { "channel", OCD_WA_ARG_ID, "CD", 1, "channel_not_found", "channel_not_found", "The conversation: a channel (C…), or a bot's DM (D…)" },
    { "ts", OCD_WA_ARG_TS, NULL, 1, "invalid_arguments", "message_not_found", "The message" },
    { "text", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "The message's text, in the convention's markup" },
    { "blocks", OCD_WA_ARG_JSON, NULL, 0, NULL, NULL, "Block Kit blocks, a JSON array" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CHAT_DELETE[] = {
    { "channel", OCD_WA_ARG_ID, "CD", 1, "channel_not_found", "channel_not_found", "The conversation: a channel (C…), or a bot's DM (D…)" },
    { "ts", OCD_WA_ARG_TS, NULL, 1, "invalid_arguments", "message_not_found", "The message" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CHAT_EPHEMERAL[] = {
    { "channel", OCD_WA_ARG_ID, "CD", 1, "channel_not_found", "channel_not_found", "The conversation: a channel (C…), or a bot's DM (D…)" },
    { "user", OCD_WA_ARG_ID, "U", 1, "user_not_found", "user_not_found", "The person (U…)" },
    { "text", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "The message's text, in the convention's markup" },
    { "blocks", OCD_WA_ARG_JSON, NULL, 0, NULL, NULL, "Block Kit blocks, a JSON array" },
    { "thread_ts", OCD_WA_ARG_TS, NULL, 0, NULL, "thread_not_found", "Show it in the thread of this message" },
    { "username", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "A bot's name for this message" },
    { "icon_emoji", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "A bot's icon for this message, an emoji's :name:" },
    { "icon_url", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "A bot's icon for this message, an address" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CHAT_SCHEDULE[] = {
    { "channel", OCD_WA_ARG_ID, "C", 1, "channel_not_found", "channel_not_found", "The channel (C…)" },
    { "post_at", OCD_WA_ARG_INT, NULL, 1, "invalid_time", "invalid_time", "When, in Unix seconds" },
    { "text", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "The message's text, in the convention's markup" },
    { "thread_ts", OCD_WA_ARG_TS, NULL, 0, NULL, "thread_not_found", "Reply in the thread of this message" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CHAT_UNSCHEDULE[] = {
    { "channel", OCD_WA_ARG_ID, "C", 1, "channel_not_found", "channel_not_found", "The channel (C…)" },
    { "scheduled_message_id", OCD_WA_ARG_STRING, NULL, 1, "invalid_scheduled_message_id", NULL, "The scheduled message (Q…)" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CHAT_SCHEDULED_LIST[] = {
    { "channel", OCD_WA_ARG_ID, "C", 0, NULL, "channel_not_found", "Only those in this channel (C…)" },
    { "limit", OCD_WA_ARG_INT, NULL, 0, NULL, "invalid_limit", "At most this many on a page" },
    { "cursor", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "The next_cursor of the page before" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CHAT_PERMALINK[] = {
    { "channel", OCD_WA_ARG_ID, "C", 1, "channel_not_found", "channel_not_found", "The channel (C…)" },
    { "message_ts", OCD_WA_ARG_TS, NULL, 1, "message_not_found", "message_not_found", "The message" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CONV_LIST[] = {
    { "types", OCD_WA_ARG_LIST, NULL, 0, NULL, NULL, "Which: public_channel, private_channel, im, mpim" },
    { "exclude_archived", OCD_WA_ARG_BOOL, NULL, 0, NULL, "invalid_arguments", "Leave archived channels out" },
    { "limit", OCD_WA_ARG_INT, NULL, 0, NULL, "invalid_limit", "At most this many on a page" },
    { "cursor", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "The next_cursor of the page before" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CONV_INFO[] = {
    { "channel", OCD_WA_ARG_ID, "CD", 1, "channel_not_found", "channel_not_found", "The conversation: a channel (C…), or a bot's DM (D…)" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CONV_MEMBERS[] = {
    { "channel", OCD_WA_ARG_ID, "CD", 1, "channel_not_found", "channel_not_found", "The conversation: a channel (C…), or a bot's DM (D…)" },
    { "limit", OCD_WA_ARG_INT, NULL, 0, NULL, "invalid_limit", "At most this many on a page" },
    { "cursor", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "The next_cursor of the page before" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_USERS_CONVERSATIONS[] = {
    { "user", OCD_WA_ARG_ID, "U", 0, NULL, "user_not_found", "The person (U…); the caller when absent" },
    { "types", OCD_WA_ARG_LIST, NULL, 0, NULL, NULL, "Which: public_channel, private_channel, im, mpim" },
    { "exclude_archived", OCD_WA_ARG_BOOL, NULL, 0, NULL, "invalid_arguments", "Leave archived channels out" },
    { "limit", OCD_WA_ARG_INT, NULL, 0, NULL, "invalid_limit", "At most this many on a page" },
    { "cursor", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "The next_cursor of the page before" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CONV_HISTORY[] = {
    { "channel", OCD_WA_ARG_ID, "CD", 1, "channel_not_found", "channel_not_found", "The conversation: a channel (C…), or a bot's DM (D…)" },
    { "oldest", OCD_WA_ARG_TS, NULL, 0, NULL, NULL, "Only messages after this ts or time" },
    { "latest", OCD_WA_ARG_TS, NULL, 0, NULL, NULL, "Only messages before this ts or time" },
    { "inclusive", OCD_WA_ARG_BOOL, NULL, 0, NULL, "invalid_arguments", "Include the messages at oldest and latest" },
    { "limit", OCD_WA_ARG_INT, NULL, 0, NULL, "invalid_limit", "At most this many on a page" },
    { "cursor", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "The next_cursor of the page before" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CONV_REPLIES[] = {
    { "channel", OCD_WA_ARG_ID, "CD", 1, "channel_not_found", "channel_not_found", "The conversation: a channel (C…), or a bot's DM (D…)" },
    { "ts", OCD_WA_ARG_TS, NULL, 1, "thread_not_found", "thread_not_found", "The thread's first message" },
    { "oldest", OCD_WA_ARG_TS, NULL, 0, NULL, NULL, "Only messages after this ts or time" },
    { "latest", OCD_WA_ARG_TS, NULL, 0, NULL, NULL, "Only messages before this ts or time" },
    { "limit", OCD_WA_ARG_INT, NULL, 0, NULL, "invalid_limit", "At most this many on a page" },
    { "cursor", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "The next_cursor of the page before" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_SEARCH_MESSAGES[] = {
    { "query", OCD_WA_ARG_STRING, NULL, 1, "no_query", NULL, "What to find, with the search's filters" },
    { "count", OCD_WA_ARG_INT, NULL, 0, NULL, "invalid_limit", "At most this many (as limit)" },
    { "limit", OCD_WA_ARG_INT, NULL, 0, NULL, "invalid_limit", "At most this many on a page" },
    { "sort", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "score or timestamp" },
    { "sort_dir", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "asc or desc" },
    { "cursor", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "The next_cursor of the page before" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CONV_INVITE[] = {
    { "channel", OCD_WA_ARG_ID, "C", 1, "channel_not_found", "channel_not_found", "The channel (C…)" },
    { "users", OCD_WA_ARG_LIST, NULL, 0, NULL, NULL, "People, comma-separated U… ids" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CONV_KICK[] = {
    { "channel", OCD_WA_ARG_ID, "C", 1, "channel_not_found", "channel_not_found", "The channel (C…)" },
    { "user", OCD_WA_ARG_ID, "U", 1, "user_not_found", "user_not_found", "The person (U…)" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CONV_LEAVE[] = {
    { "channel", OCD_WA_ARG_ID, "C", 1, "channel_not_found", "channel_not_found", "The channel (C…)" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CONV_RENAME[] = {
    { "channel", OCD_WA_ARG_ID, "C", 1, "channel_not_found", "channel_not_found", "The channel (C…)" },
    { "name", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "Its new name" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CONV_ARCHIVE[] = {
    { "channel", OCD_WA_ARG_ID, "C", 1, "channel_not_found", "channel_not_found", "The channel (C…)" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CONV_UNARCHIVE[] = {
    { "channel", OCD_WA_ARG_ID, "C", 1, "channel_not_found", "channel_not_found", "The channel (C…)" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CONV_TOPIC[] = {
    { "channel", OCD_WA_ARG_ID, "C", 1, "channel_not_found", "channel_not_found", "The channel (C…)" },
    { "topic", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "The topic" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CONV_PURPOSE[] = {
    { "channel", OCD_WA_ARG_ID, "C", 1, "channel_not_found", "channel_not_found", "The channel (C…)" },
    { "purpose", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "The description" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CONV_MARK[] = {
    { "channel", OCD_WA_ARG_ID, "C", 1, "channel_not_found", "channel_not_found", "The channel (C…)" },
    { "ts", OCD_WA_ARG_TS, NULL, 1, "invalid_arguments", "message_not_found", "The message" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_USERS_INFO[] = {
    { "user", OCD_WA_ARG_ID, "U", 1, "user_not_found", "user_not_found", "The person (U…)" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_USERS_LIST[] = {
    { "limit", OCD_WA_ARG_INT, NULL, 0, NULL, "invalid_limit", "At most this many on a page" },
    { "cursor", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "The next_cursor of the page before" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_USERS_PRESENCE[] = {
    { "user", OCD_WA_ARG_ID, "U", 0, NULL, "user_not_found", "The person (U…); the caller when absent" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_USERS_BY_EMAIL[] = {
    { "email", OCD_WA_ARG_STRING, NULL, 1, "users_not_found", NULL, "Their address" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_USERS_PROFILE[] = {
    { "user", OCD_WA_ARG_ID, "U", 0, NULL, "user_not_found", "The person (U…); the caller when absent" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_UG_LIST[] = {
    { "include_users", OCD_WA_ARG_BOOL, NULL, 0, NULL, "invalid_arguments", "With each group's people" },
    { "include_disabled", OCD_WA_ARG_BOOL, NULL, 0, NULL, "invalid_arguments", "With disabled groups" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_UG_USERS_LIST[] = {
    { "usergroup", OCD_WA_ARG_ID, "S", 1, "no_such_subteam", "no_such_subteam", "The user group (S…)" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_UG_CREATE[] = {
    { "name", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "Its name" },
    { "handle", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "Its handle, as people mention it" },
    { "description", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "What it is for" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_UG_UPDATE[] = {
    { "usergroup", OCD_WA_ARG_ID, "S", 1, "no_such_subteam", "no_such_subteam", "The user group (S…)" },
    { "name", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "Its name" },
    { "handle", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "Its handle, as people mention it" },
    { "description", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "What it is for" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_UG_DISABLE[] = {
    { "usergroup", OCD_WA_ARG_ID, "S", 1, "no_such_subteam", "no_such_subteam", "The user group (S…)" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_UG_ENABLE[] = {
    { "usergroup", OCD_WA_ARG_ID, "S", 1, "no_such_subteam", "no_such_subteam", "The user group (S…)" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_UG_USERS_UPDATE[] = {
    { "usergroup", OCD_WA_ARG_ID, "S", 1, "no_such_subteam", "no_such_subteam", "The user group (S…)" },
    { "users", OCD_WA_ARG_LIST, NULL, 0, NULL, NULL, "People, comma-separated U… ids" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_DND_INFO[] = {
    { "user", OCD_WA_ARG_ID, "U", 0, NULL, "user_not_found", "The person (U…); the caller when absent" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_DND_TEAM[] = {
    { "users", OCD_WA_ARG_LIST, NULL, 1, "invalid_arguments", NULL, "People, comma-separated U… ids" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_REACT_GET[] = {
    { "channel", OCD_WA_ARG_ID, "C", 1, "channel_not_found", "channel_not_found", "The channel (C…)" },
    { "timestamp", OCD_WA_ARG_TS, NULL, 1, "message_not_found", "message_not_found", "The message" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_REACT_LIST[] = {
    { "user", OCD_WA_ARG_ID, "U", 0, NULL, "user_not_found", "The person (U…); the caller when absent" },
    { "limit", OCD_WA_ARG_INT, NULL, 0, NULL, "invalid_limit", "At most this many on a page" },
    { "cursor", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "The next_cursor of the page before" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_REACT_ADD[] = {
    { "channel", OCD_WA_ARG_ID, "C", 1, "channel_not_found", "channel_not_found", "The channel (C…)" },
    { "timestamp", OCD_WA_ARG_TS, NULL, 1, "invalid_arguments", "message_not_found", "The message" },
    { "name", OCD_WA_ARG_STRING, NULL, 1, "invalid_name", NULL, "The emoji's name" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_REACT_REMOVE[] = {
    { "channel", OCD_WA_ARG_ID, "C", 1, "channel_not_found", "channel_not_found", "The channel (C…)" },
    { "timestamp", OCD_WA_ARG_TS, NULL, 1, "invalid_arguments", "message_not_found", "The message" },
    { "name", OCD_WA_ARG_STRING, NULL, 1, "invalid_name", NULL, "The emoji's name" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_PINS_LIST[] = {
    { "channel", OCD_WA_ARG_ID, "C", 1, "channel_not_found", "channel_not_found", "The channel (C…)" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_PINS_ADD[] = {
    { "channel", OCD_WA_ARG_ID, "C", 1, "channel_not_found", "channel_not_found", "The channel (C…)" },
    { "timestamp", OCD_WA_ARG_TS, NULL, 1, "invalid_arguments", "message_not_found", "The message" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_PINS_REMOVE[] = {
    { "channel", OCD_WA_ARG_ID, "C", 1, "channel_not_found", "channel_not_found", "The channel (C…)" },
    { "timestamp", OCD_WA_ARG_TS, NULL, 1, "invalid_arguments", "message_not_found", "The message" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_BM_LIST[] = {
    { "channel_id", OCD_WA_ARG_ID, "C", 1, "channel_not_found", "channel_not_found", "The channel (C…)" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_BM_ADD[] = {
    { "channel_id", OCD_WA_ARG_ID, "C", 1, "channel_not_found", "channel_not_found", "The channel (C…)" },
    { "title", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "Its title" },
    { "type", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "link, the one kind" },
    { "link", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "Its address" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_BM_EDIT[] = {
    { "channel_id", OCD_WA_ARG_ID, "C", 1, "channel_not_found", "channel_not_found", "The channel (C…)" },
    { "bookmark_id", OCD_WA_ARG_STRING, NULL, 1, "invalid_bookmark_id", NULL, "The bookmark (Bk…)" },
    { "title", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "Its title" },
    { "link", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "Its address" },
    { "type", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "link, the one kind" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_BM_REMOVE[] = {
    { "channel_id", OCD_WA_ARG_ID, "C", 1, "channel_not_found", "channel_not_found", "The channel (C…)" },
    { "bookmark_id", OCD_WA_ARG_STRING, NULL, 1, "invalid_bookmark_id", NULL, "The bookmark (Bk…)" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_FILES_LIST[] = {
    { "channel", OCD_WA_ARG_ID, "C", 0, NULL, "channel_not_found", "Only this channel's (C…)" },
    { "user", OCD_WA_ARG_ID, "U", 0, NULL, "user_not_found", "Only this person's (U…)" },
    { "ts_from", OCD_WA_ARG_INT, NULL, 0, NULL, "invalid_arguments", "Only after this, in Unix seconds" },
    { "ts_to", OCD_WA_ARG_INT, NULL, 0, NULL, "invalid_arguments", "Only before this, in Unix seconds" },
    { "types", OCD_WA_ARG_LIST, NULL, 0, NULL, NULL, "Which kinds of file" },
    { "count", OCD_WA_ARG_INT, NULL, 0, NULL, "invalid_arguments", "At most this many on a page" },
    { "page", OCD_WA_ARG_INT, NULL, 0, NULL, "invalid_arguments", "Which page, from 1" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_FILES_INFO[] = {
    { "file", OCD_WA_ARG_ID, "F", 1, "invalid_arguments", "file_not_found", "The file (F…)" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_FILES_UPLOAD_URL[] = {
    { "filename", OCD_WA_ARG_STRING, NULL, 1, "invalid_arguments", NULL, "Its name" },
    { "length", OCD_WA_ARG_INT, NULL, 1, "invalid_arguments", "invalid_arguments", "Its size in bytes" },
    { "alt_txt", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "A description of an image, for those who cannot see it" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_FILES_COMPLETE[] = {
    { "files", OCD_WA_ARG_JSON, NULL, 1, "invalid_arguments", NULL, "The files, a JSON array of {id, title}" },
    { "channel_id", OCD_WA_ARG_ID, "C", 0, NULL, "channel_not_found", "Share them in this channel (C…)" },
    { "channels", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "Share them in this channel; the older name for channel_id" },
    { "initial_comment", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "A message to share them with" },
    { "thread_ts", OCD_WA_ARG_TS, NULL, 0, NULL, "thread_not_found", "Share them in the thread of this message" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_FILES_DELETE[] = {
    { "file", OCD_WA_ARG_ID, "F", 1, "invalid_arguments", "file_not_found", "The file (F…)" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_TEAM_INFO[] = {
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_EMOJI_LIST[] = {
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CONV_OPEN[] = {
    { "channel", OCD_WA_ARG_ID, "D", 0, NULL, "channel_not_found", "A DM (D…) to open again" },
    { "users", OCD_WA_ARG_LIST, NULL, 0, NULL, NULL, "People, comma-separated U… ids" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CONV_CLOSE[] = {
    { "channel", OCD_WA_ARG_ID, "CD", 1, "channel_not_found", "channel_not_found", "The DM (D…)" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CONV_JOIN[] = {
    { "channel", OCD_WA_ARG_ID, "C", 1, "channel_not_found", "channel_not_found", "The channel (C…)" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CONV_CREATE[] = {
    { "name", OCD_WA_ARG_STRING, NULL, 1, "invalid_name_required", NULL, "Its name" },
    { "is_private", OCD_WA_ARG_BOOL, NULL, 0, NULL, "invalid_arguments", "Make it private" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_APPS_CONN_OPEN[] = {
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_VIEWS_OPEN[] = {
    { "trigger_id", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "The trigger_id an interaction gave" },
    { "view", OCD_WA_ARG_JSON, NULL, 0, NULL, NULL, "The modal, a JSON object" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_VIEWS_PUSH[] = {
    { "trigger_id", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "The trigger_id an interaction gave" },
    { "view", OCD_WA_ARG_JSON, NULL, 0, NULL, NULL, "The modal, a JSON object" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_VIEWS_UPDATE[] = {
    { "view", OCD_WA_ARG_JSON, NULL, 0, NULL, NULL, "The view, a JSON object" },
    { "view_id", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "The view (V…)" },
    { "external_id", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "The view, by the id the app gave it" },
    { "hash", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "The hash of the view this changes" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_VIEWS_PUBLISH[] = {
    { "user_id", OCD_WA_ARG_ID, "U", 0, NULL, NULL, "The person (U…)" },
    { "view", OCD_WA_ARG_JSON, NULL, 0, NULL, NULL, "The Home tab, a JSON object" },
    { "hash", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "The hash of the view this changes" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_BOTS_INFO[] = {
    { "bot", OCD_WA_ARG_ID, "B", 0, NULL, "bot_not_found", "The bot (B…); the caller's own when absent" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_CHAT_ME[] = {
    { "channel", OCD_WA_ARG_ID, "CD", 1, "channel_not_found", "channel_not_found", "The conversation: a channel (C…), or a bot's DM (D…)" },
    { "text", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "The message's text, in the convention's markup" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_AUTH_REVOKE[] = {
    { "test", OCD_WA_ARG_BOOL, NULL, 0, NULL, "invalid_arguments", "Only say whether it would be revoked" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_REM_ADD[] = {
    { "text", OCD_WA_ARG_STRING, NULL, 1, "no_text", NULL, "What to be reminded of" },
    { "time", OCD_WA_ARG_INT, NULL, 1, "cannot_parse", "cannot_parse", "When: a Unix time, or seconds from now (at most a day)" },
    { "user", OCD_WA_ARG_ID, "U", 0, NULL, "user_not_found", "Whom to remind (U…); the caller when absent" },
    { "recurrence", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL,
      "How it repeats: daily, weekdays, weekly or monthly, or the convention's {\"frequency\":…} object" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_REM_ONE[] = {
    { "reminder", OCD_WA_ARG_STRING, NULL, 1, "not_found", NULL, "The reminder (Rm…)" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_REM_LIST[] = {
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_TODO_ADD[] = {
    { "text", OCD_WA_ARG_STRING, NULL, 1, "no_text", NULL, "The to-do" },
    { "due", OCD_WA_ARG_INT, NULL, 0, NULL, "invalid_arguments", "When it is due, in Unix seconds" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_TODO_LIST[] = {
    { "include_done", OCD_WA_ARG_BOOL, NULL, 0, NULL, "invalid_arguments", "With those done in the last 30 days" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_TODO_EDIT[] = {
    { "todo", OCD_WA_ARG_STRING, NULL, 1, "not_found", NULL, "The to-do (Td…)" },
    { "text", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "Its text, changed" },
    { "due", OCD_WA_ARG_INT, NULL, 0, NULL, "invalid_arguments", "When it is due, in Unix seconds; 0 for no time" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_TODO_COMPLETE[] = {
    { "todo", OCD_WA_ARG_STRING, NULL, 1, "not_found", NULL, "The to-do (Td…)" },
    { "done", OCD_WA_ARG_BOOL, NULL, 0, NULL, "invalid_arguments", "Done (the default), or not done again" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_TODO_DELETE[] = {
    { "todo", OCD_WA_ARG_STRING, NULL, 1, "not_found", NULL, "The to-do (Td…)" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_USERS_SET_PRESENCE[] = {
    { "presence", OCD_WA_ARG_STRING, NULL, 1, "invalid_presence", NULL, "auto or away" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};
static const ocd_webapi_argdef A_USERS_PROFILE_SET[] = {
    { "profile", OCD_WA_ARG_JSON, NULL, 0, NULL, NULL,
      "The fields to change, a JSON object: real_name, title, phone, pronouns, status_text, status_emoji, status_expiration" },
    { "name", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "One field to change, by its name, or a custom field's id (Xf…)" },
    { "value", OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, "...and its value" },
    { NULL, OCD_WA_ARG_STRING, NULL, 0, NULL, NULL, NULL },
};

static const ocd_webapi_method METHODS[] = {
    { "auth.test", OCD_WA_AUTH_TEST, NULL, NULL, F, A_AUTH_TEST, "AuthTest",
      "Who the token is: the workspace, the user or bot, and its address" },
    { "api.test", OCD_WA_API_TEST, NULL, NULL, F, A_API_TEST, "ApiTest",
      "The arguments sent, back; or the error asked for" },
    { "chat.postMessage", OCD_WA_CHAT_POST, "chat:write", NULL, P, A_CHAT_POST, "ChatPostMessage",
      "Post a message" },
    { "chat.update", OCD_WA_CHAT_UPDATE, "chat:write", NULL, P, A_CHAT_UPDATE, "ChatUpdate",
      "Edit a message" },
    { "chat.delete", OCD_WA_CHAT_DELETE, "chat:write", NULL, P, A_CHAT_DELETE, "ChatDelete",
      "Delete a message" },
    { "chat.postEphemeral", OCD_WA_CHAT_EPHEMERAL, "chat:write", NULL, P, A_CHAT_EPHEMERAL, "ChatPostEphemeral",
      "Show a message in a channel to one person alone" },
    { "chat.scheduleMessage", OCD_WA_CHAT_SCHEDULE, "chat:write", NULL, P, A_CHAT_SCHEDULE, "ChatScheduleMessage",
      "Post a message later" },
    { "chat.deleteScheduledMessage", OCD_WA_CHAT_UNSCHEDULE, "chat:write", NULL, P, A_CHAT_UNSCHEDULE, "Ok",
      "Cancel a scheduled message" },
    { "chat.scheduledMessages.list", OCD_WA_CHAT_SCHEDULED_LIST, "chat:write", NULL, R, A_CHAT_SCHEDULED_LIST, "ChatScheduledMessagesList",
      "The caller's scheduled messages" },
    { "chat.getPermalink", OCD_WA_CHAT_PERMALINK, NULL, NULL, R, A_CHAT_PERMALINK, "ChatGetPermalink",
      "A message's address" },
    { "conversations.list", OCD_WA_CONV_LIST, "channels:read", "groups:read", R, A_CONV_LIST, "ConversationsList",
      "The conversations the caller is in" },
    { "conversations.info", OCD_WA_CONV_INFO, "channels:read", "groups:read", R, A_CONV_INFO, "ConversationsInfo",
      "A conversation" },
    { "conversations.members", OCD_WA_CONV_MEMBERS, "channels:read", "groups:read", R, A_CONV_MEMBERS, "ConversationsMembers",
      "Who is in a conversation" },
    { "users.conversations", OCD_WA_USERS_CONVERSATIONS, "channels:read", "groups:read", R, A_USERS_CONVERSATIONS, "ConversationsList",
      "The conversations a person is in that the caller is in too" },
    { "conversations.history", OCD_WA_CONV_HISTORY, "channels:history", "groups:history", R, A_CONV_HISTORY, "ConversationsHistory",
      "A conversation's messages, newest first" },
    { "conversations.replies", OCD_WA_CONV_REPLIES, "channels:history", "groups:history", R, A_CONV_REPLIES, "ConversationsReplies",
      "A thread: its first message and its replies" },
    { "search.messages", OCD_WA_SEARCH_MESSAGES, "channels:history", "groups:history", S, A_SEARCH_MESSAGES, NULL,
      "Messages that match a query, in the channels the caller is in" },
    { "conversations.invite", OCD_WA_CONV_INVITE, "channels:manage", "groups:write", P, A_CONV_INVITE, "ConversationsChannel",
      "Add people to a channel" },
    { "conversations.kick", OCD_WA_CONV_KICK, "channels:manage", "groups:write", P, A_CONV_KICK, "Ok",
      "Take someone out of a channel" },
    { "conversations.leave", OCD_WA_CONV_LEAVE, "channels:manage", "groups:write", P, A_CONV_LEAVE, "Ok",
      "Leave a channel" },
    { "conversations.rename", OCD_WA_CONV_RENAME, "channels:manage", "groups:write", P, A_CONV_RENAME, "ConversationsChannel",
      "Rename a channel" },
    { "conversations.archive", OCD_WA_CONV_ARCHIVE, "channels:manage", "groups:write", P, A_CONV_ARCHIVE, "Ok",
      "Archive a channel" },
    { "conversations.unarchive", OCD_WA_CONV_UNARCHIVE, "channels:manage", "groups:write", P, A_CONV_UNARCHIVE, "Ok",
      "Bring an archived channel back" },
    { "conversations.setTopic", OCD_WA_CONV_TOPIC, "channels:manage", "groups:write", P, A_CONV_TOPIC, "ConversationsChannel",
      "Set a channel's topic" },
    { "conversations.setPurpose", OCD_WA_CONV_PURPOSE, "channels:manage", "groups:write", P, A_CONV_PURPOSE, "ConversationsChannel",
      "Set a channel's description" },
    { "conversations.mark", OCD_WA_CONV_MARK, "channels:manage", "groups:write", P, A_CONV_MARK, "Ok",
      "Mark a channel read up to a message" },
    { "users.info", OCD_WA_USERS_INFO, "users:read", NULL, R, A_USERS_INFO, "UsersInfo",
      "A person" },
    { "users.list", OCD_WA_USERS_LIST, "users:read", NULL, R, A_USERS_LIST, "UsersList",
      "The workspace's people, agents and bots" },
    { "users.getPresence", OCD_WA_USERS_PRESENCE, "users:read", NULL, R, A_USERS_PRESENCE, "UsersGetPresence",
      "Whether someone is connected" },
    { "users.lookupByEmail", OCD_WA_USERS_BY_EMAIL, "users:read.email", NULL, R, A_USERS_BY_EMAIL, "UsersInfo",
      "A person, by their address" },
    { "users.profile.get", OCD_WA_USERS_PROFILE, "users.profile:read", NULL, R, A_USERS_PROFILE, "UsersProfile",
      "A person's profile" },
    { "usergroups.list", OCD_WA_UG_LIST, "usergroups:read", NULL, R, A_UG_LIST, NULL,
      "The workspace's user groups" },
    { "usergroups.users.list", OCD_WA_UG_USERS_LIST, "usergroups:read", NULL, R, A_UG_USERS_LIST, NULL,
      "A user group's people" },
    { "usergroups.create", OCD_WA_UG_CREATE, "usergroups:write", NULL, P, A_UG_CREATE, NULL,
      "Make a user group" },
    { "usergroups.update", OCD_WA_UG_UPDATE, "usergroups:write", NULL, P, A_UG_UPDATE, NULL,
      "Change a user group" },
    { "usergroups.disable", OCD_WA_UG_DISABLE, "usergroups:write", NULL, P, A_UG_DISABLE, NULL,
      "Disable a user group" },
    { "usergroups.enable", OCD_WA_UG_ENABLE, "usergroups:write", NULL, P, A_UG_ENABLE, NULL,
      "Enable a user group again" },
    { "usergroups.users.update", OCD_WA_UG_USERS_UPDATE, "usergroups:write", NULL, P, A_UG_USERS_UPDATE, NULL,
      "Set a user group's people" },
    { "dnd.info", OCD_WA_DND_INFO, "dnd:read", NULL, R, A_DND_INFO, NULL,
      "Whether someone's notifications are paused" },
    { "dnd.teamInfo", OCD_WA_DND_TEAM, "dnd:read", NULL, R, A_DND_TEAM, NULL,
      "Whether several people's notifications are paused" },
    { "reactions.get", OCD_WA_REACT_GET, "reactions:read", NULL, R, A_REACT_GET, NULL,
      "A message's reactions" },
    { "reactions.list", OCD_WA_REACT_LIST, "reactions:read", NULL, R, A_REACT_LIST, NULL,
      "The messages someone reacted to" },
    { "reactions.add", OCD_WA_REACT_ADD, "reactions:write", NULL, P, A_REACT_ADD, NULL,
      "React to a message" },
    { "reactions.remove", OCD_WA_REACT_REMOVE, "reactions:write", NULL, P, A_REACT_REMOVE, NULL,
      "Take a reaction back" },
    { "pins.list", OCD_WA_PINS_LIST, "pins:read", NULL, R, A_PINS_LIST, NULL,
      "A channel's pinned messages" },
    { "pins.add", OCD_WA_PINS_ADD, "pins:write", NULL, P, A_PINS_ADD, NULL,
      "Pin a message" },
    { "pins.remove", OCD_WA_PINS_REMOVE, "pins:write", NULL, P, A_PINS_REMOVE, NULL,
      "Unpin a message" },
    { "bookmarks.list", OCD_WA_BM_LIST, "bookmarks:read", NULL, R, A_BM_LIST, NULL,
      "A channel's bookmarks" },
    { "bookmarks.add", OCD_WA_BM_ADD, "bookmarks:write", NULL, P, A_BM_ADD, NULL,
      "Add a bookmark to a channel" },
    { "bookmarks.edit", OCD_WA_BM_EDIT, "bookmarks:write", NULL, P, A_BM_EDIT, NULL,
      "Change a bookmark" },
    { "bookmarks.remove", OCD_WA_BM_REMOVE, "bookmarks:write", NULL, P, A_BM_REMOVE, NULL,
      "Take a bookmark away" },
    { "files.list", OCD_WA_FILES_LIST, "files:read", NULL, R, A_FILES_LIST, NULL,
      "Files in the conversations the caller is in" },
    { "files.info", OCD_WA_FILES_INFO, "files:read", NULL, R, A_FILES_INFO, NULL,
      "A file" },
    { "files.getUploadURLExternal", OCD_WA_FILES_UPLOAD_URL, "files:write", NULL, P, A_FILES_UPLOAD_URL, NULL,
      "An address to upload a file's bytes to" },
    { "files.completeUploadExternal", OCD_WA_FILES_COMPLETE, "files:write", NULL, P, A_FILES_COMPLETE, NULL,
      "Finish uploads, and share them" },
    { "files.delete", OCD_WA_FILES_DELETE, "files:write", NULL, P, A_FILES_DELETE, NULL,
      "Delete a file" },
    { "team.info", OCD_WA_TEAM_INFO, "team:read", NULL, R, A_TEAM_INFO, NULL,
      "The workspace" },
    { "emoji.list", OCD_WA_EMOJI_LIST, "emoji:read", NULL, R, A_EMOJI_LIST, NULL,
      "The workspace's custom emoji" },
    { "conversations.open", OCD_WA_CONV_OPEN, "im:write", "mpim:write", P, A_CONV_OPEN, "ConversationsOpen",
      "Open a DM with people, or name one open already" },
    { "conversations.close", OCD_WA_CONV_CLOSE, "im:write", "mpim:write", P, A_CONV_CLOSE, "Ok",
      "Close a DM" },
    { "conversations.join", OCD_WA_CONV_JOIN, "channels:join", NULL, P, A_CONV_JOIN, "ConversationsJoin",
      "Join a public channel" },
    { "conversations.create", OCD_WA_CONV_CREATE, "channels:manage", "groups:write", P, A_CONV_CREATE, "ConversationsChannel",
      "Make a channel" },
    { "apps.connections.open", OCD_WA_APPS_CONN_OPEN, NULL, NULL, R, A_APPS_CONN_OPEN, NULL,
      "An address to open a Socket Mode connection at, with an app-level token" },
    { "views.open", OCD_WA_VIEWS_OPEN, NULL, NULL, P, A_VIEWS_OPEN, NULL,
      "Open a modal" },
    { "views.push", OCD_WA_VIEWS_PUSH, NULL, NULL, P, A_VIEWS_PUSH, NULL,
      "Push a modal onto the one open" },
    { "views.update", OCD_WA_VIEWS_UPDATE, NULL, NULL, P, A_VIEWS_UPDATE, NULL,
      "Change a view that is open" },
    { "views.publish", OCD_WA_VIEWS_PUBLISH, NULL, NULL, P, A_VIEWS_PUBLISH, NULL,
      "Set a person's Home tab" },
    { "bots.info", OCD_WA_BOTS_INFO, "users:read", NULL, R, A_BOTS_INFO, NULL,
      "An app's bot" },
    { "chat.meMessage", OCD_WA_CHAT_ME, "chat:write", NULL, P, A_CHAT_ME, "ChatMeMessage",
      "Post a /me message" },
    { "auth.revoke", OCD_WA_AUTH_REVOKE, NULL, NULL, P, A_AUTH_REVOKE, "AuthRevoke",
      "End the user token the call is made with" },
    { "reminders.add", OCD_WA_REM_ADD, "reminders:write", NULL, P, A_REM_ADD, "Reminder",
      "Set a reminder, for the caller or another person" },
    { "reminders.info", OCD_WA_REM_INFO, "reminders:read", NULL, R, A_REM_ONE, "Reminder",
      "One of the caller's reminders" },
    { "reminders.list", OCD_WA_REM_LIST, "reminders:read", NULL, R, A_REM_LIST, "RemindersList",
      "The reminders the caller set" },
    { "reminders.complete", OCD_WA_REM_COMPLETE, "reminders:write", NULL, P, A_REM_ONE, "Ok",
      "Mark a reminder done: it does not come" },
    { "reminders.delete", OCD_WA_REM_DELETE, "reminders:write", NULL, P, A_REM_ONE, "Ok",
      "Delete a reminder" },
    { "todos.add", OCD_WA_TODO_ADD, "todos:write", NULL, P, A_TODO_ADD, "Todo",
      "Add to the caller's to-do list (OpenChime's own)" },
    { "todos.list", OCD_WA_TODO_LIST, "todos:read", NULL, R, A_TODO_LIST, "TodosList",
      "The caller's to-do list (OpenChime's own)" },
    { "todos.edit", OCD_WA_TODO_EDIT, "todos:write", NULL, P, A_TODO_EDIT, "Todo",
      "Change a to-do's text or when it is due (OpenChime's own)" },
    { "todos.complete", OCD_WA_TODO_COMPLETE, "todos:write", NULL, P, A_TODO_COMPLETE, "Todo",
      "Mark a to-do done, or not done (OpenChime's own)" },
    { "todos.delete", OCD_WA_TODO_DELETE, "todos:write", NULL, P, A_TODO_DELETE, "Ok",
      "Delete a to-do (OpenChime's own)" },
    { "users.setPresence", OCD_WA_USERS_SET_PRESENCE, "users:write", NULL, P, A_USERS_SET_PRESENCE, "Ok",
      "Set the caller's presence: auto, or away" },
    { "users.profile.set", OCD_WA_USERS_PROFILE_SET, "users.profile:write", NULL, P, A_USERS_PROFILE_SET, "UsersProfile",
      "Change the caller's profile and status" },
};

#undef R
#undef S
#undef P
#undef F

_Static_assert(sizeof METHODS / sizeof METHODS[0] == OCD_WA_N - 1, "a method with no row, or a row with no method");

/* Whether `s` is of the form `d` declares, as its handler reads one: never
 * stricter than the handler, so nothing it would take is refused here. */
static int arg_form_ok(const ocd_webapi_argdef *d, const char *s, size_t n) {
    uint64_t v = 0, frac = 0;
    int digits = 0;
    switch (d->type) {
    case OCD_WA_ARG_ID:
        return d->kinds && s[0] && strchr(d->kinds, s[0]) && ocd_webapi_id(s, n, s[0], &v) == 0;
    case OCD_WA_ARG_INT:
        for (size_t i = 0; i < n; i++)
            if (s[i] < '0' || s[i] > '9' || v > (UINT64_MAX - 9u) / 10u) return 0;
            else v = v * 10u + (uint64_t)(s[i] - '0');
        return n > 0;
    case OCD_WA_ARG_BOOL:
        return !strcmp(s, "true") || !strcmp(s, "false") || !strcmp(s, "1") || !strcmp(s, "0");
    case OCD_WA_ARG_TS:
        return ocd_webapi_ts_parse(s, n, &v, &frac, &digits) == 0;
    default:
        return 1;
    }
}

const char *ocd_webapi_args_check(const ocd_webapi_method *m, const ocd_webapi_args *a, const char **which) {
    if (which) *which = NULL;
    if (!m || !m->args) return NULL;
    for (const ocd_webapi_argdef *d = m->args; d->name; d++) {
        size_t n = 0;
        const char *s = ocd_webapi_get(a, d->name, &n);
        const char *err = NULL;
        if (!s || !n) err = d->required ? d->missing : NULL;
        else if (d->invalid && !arg_form_ok(d, s, n)) err = d->invalid;
        if (err) {
            if (which) *which = d->name;
            return err;
        }
    }
    return NULL;
}

int ocd_webapi_bot_only(ocd_webapi_method_id id) {
    return id == OCD_WA_CONV_OPEN || id == OCD_WA_CONV_CLOSE || id == OCD_WA_CONV_JOIN || id == OCD_WA_CONV_CREATE ||
           id == OCD_WA_VIEWS_OPEN || id == OCD_WA_VIEWS_PUSH || id == OCD_WA_VIEWS_UPDATE || id == OCD_WA_VIEWS_PUBLISH;
}

int ocd_webapi_app_level_only(ocd_webapi_method_id id) { return id == OCD_WA_APPS_CONN_OPEN; }

int ocd_webapi_person_only(ocd_webapi_method_id id) { return id >= OCD_WA_AUTH_REVOKE && id < OCD_WA_N; }

int ocd_webapi_user_token_ok(ocd_webapi_method_id id) {
    return id == OCD_WA_AUTH_TEST || id == OCD_WA_USERS_PROFILE || ocd_webapi_person_only(id);
}

int ocd_webapi_user_token_only(ocd_webapi_method_id id) { return id == OCD_WA_AUTH_REVOKE; }

int ocd_webapi_dm_scopes(ocd_webapi_method_id id, const char **im, const char **mpim) {
    if (id == OCD_WA_CONV_LIST || id == OCD_WA_USERS_CONVERSATIONS || id == OCD_WA_CONV_INFO || id == OCD_WA_CONV_MEMBERS) {
        *im = "im:read"; *mpim = "mpim:read";
        return 1;
    }
    if (id == OCD_WA_CONV_HISTORY || id == OCD_WA_CONV_REPLIES) {
        *im = "im:history"; *mpim = "mpim:history";
        return 1;
    }
    *im = *mpim = NULL;
    return 0;
}

const ocd_webapi_method *ocd_webapi_method_find(const char *name, size_t len) {
    if (!name) return NULL;
    for (size_t i = 0; i < sizeof METHODS / sizeof METHODS[0]; i++)
        if (strlen(METHODS[i].name) == len && memcmp(METHODS[i].name, name, len) == 0) return &METHODS[i];
    return NULL;
}

const ocd_webapi_method *ocd_webapi_method_at(size_t i) {
    return i < sizeof METHODS / sizeof METHODS[0] ? &METHODS[i] : NULL;
}

/* --- cursors ---------------------------------------------------------------- */

static size_t cursor_of(char out[OCD_WEBAPI_CURSOR_MAX], const char *plain, size_t n) {
    if (n * 4 / 3 + 4 >= OCD_WEBAPI_CURSOR_MAX) { out[0] = '\0'; return 0; }
    size_t k = ocd_base64url_encode((const uint8_t *)plain, n, out);
    out[k] = '\0';
    return k;
}

/* A cursor's text, decoded into `plain`: its length, or -1. */
static long cursor_plain(const char *s, size_t len, char *plain, size_t cap) {
    if (!s || !len) return -1;
    long n = ocd_base64url_decode(s, len, (uint8_t *)plain, cap - 1);
    if (n <= 0) return -1;
    plain[n] = '\0';
    return n;
}

size_t ocd_webapi_cursor(char out[OCD_WEBAPI_CURSOR_MAX], char kind, uint64_t a, uint64_t b) {
    char plain[64];
    int n = snprintf(plain, sizeof plain, "%c:%llu:%llu", kind, (unsigned long long)a, (unsigned long long)b);
    return n > 0 ? cursor_of(out, plain, (size_t)n) : 0;
}

int ocd_webapi_cursor_read(const char *s, size_t len, char kind, uint64_t *a, uint64_t *b) {
    char plain[64];
    long n = cursor_plain(s, len, plain, sizeof plain);
    if (n < 5 || plain[0] != kind || plain[1] != ':') return -1;
    const char *p = plain + 2;
    const char *colon = strchr(p, ':');
    if (!colon) return -1;
    uint64_t x = 0, y = 0;
    int k = digits(p, (size_t)(colon - p), &x);
    if (k < 0 || p + k != colon) return -1;
    size_t rest = strlen(colon + 1);
    k = digits(colon + 1, rest, &y);
    if (k < 0 || (size_t)k != rest) return -1;
    *a = x;
    *b = y;
    return 0;
}

size_t ocd_webapi_cursor_rank(char out[OCD_WEBAPI_CURSOR_MAX], double rank, uint64_t id) {
    char plain[64];
    int n = snprintf(plain, sizeof plain, "r:%.17g:%llu", rank, (unsigned long long)id);
    return n > 0 && (size_t)n < sizeof plain ? cursor_of(out, plain, (size_t)n) : 0;
}

int ocd_webapi_cursor_rank_read(const char *s, size_t len, double *rank, uint64_t *id) {
    char plain[64];
    long n = cursor_plain(s, len, plain, sizeof plain);
    if (n < 5 || plain[0] != 'r' || plain[1] != ':') return -1;
    double r = 0;
    unsigned long long x = 0;
    char tail = 0;
    if (sscanf(plain + 2, "%lf:%llu%c", &r, &x, &tail) != 2) return -1;
    *rank = r;
    *id = x;
    return 0;
}

/* --- answers ---------------------------------------------------------------- */

void ocd_webapi_open(ocd_mcp_buf *b) { ocd_mcp_put(b, "{\"ok\":true"); }

void ocd_webapi_close_cursor(ocd_mcp_buf *b, const char *next) {
    ocd_mcp_put(b, ",\"response_metadata\":{\"next_cursor\":");
    ocd_mcp_put_str(b, next ? next : "", next ? strlen(next) : 0);
    ocd_mcp_put(b, "}}");
}

void ocd_webapi_close(ocd_mcp_buf *b) { ocd_mcp_put(b, "}"); }

void ocd_webapi_error(ocd_mcp_buf *b, const char *code) {
    ocd_mcp_put(b, "{\"ok\":false,\"error\":");
    ocd_mcp_put_str(b, code, strlen(code));
    ocd_mcp_put(b, "}");
}

void ocd_webapi_missing_scope(ocd_mcp_buf *b, const char *needed, const char *provided) {
    ocd_mcp_put(b, "{\"ok\":false,\"error\":\"missing_scope\",\"needed\":");
    ocd_mcp_put_str(b, needed, strlen(needed));
    /* The token's scopes, as the convention lists them: by commas. */
    ocd_mcp_put(b, ",\"provided\":\"");
    for (const char *p = provided ? provided : ""; *p; p++) {
        char c = *p == ' ' ? ',' : *p;
        if (c == '"' || c == '\\' || (unsigned char)c < 0x20) continue;
        ocd_mcp_putn(b, &c, 1);
    }
    ocd_mcp_put(b, "\"}");
}

size_t ocd_webapi_limit_headers(char *out, size_t cap, unsigned limit, unsigned remaining, unsigned reset_s) {
    int n = snprintf(out, cap, "RateLimit-Limit: %u\r\nRateLimit-Remaining: %u\r\nRateLimit-Reset: %u\r\n", limit,
                     remaining, reset_s);
    return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

const char *ocd_webapi_mime_for(const char *name, size_t len) {
    static const struct { const char *ext, *mime; } T[] = {
        { "png", "image/png" },   { "jpg", "image/jpeg" }, { "jpeg", "image/jpeg" },
        { "gif", "image/gif" },   { "bmp", "image/bmp" },  { "webp", "image/webp" },
        { "svg", "image/svg+xml" },
        { "pdf", "application/pdf" },
        { "txt", "text/plain" },  { "md",  "text/markdown" }, { "csv", "text/csv" },
        { "log", "text/plain" },
        { "json", "application/json" }, { "xml", "application/xml" },
        { "zip", "application/zip" },   { "gz",  "application/gzip" },
        { "mp4", "video/mp4" },   { "webm", "video/webm" },
        { "mp3", "audio/mpeg" },  { "wav",  "audio/wav" },  { "ogg", "audio/ogg" },
    };
    size_t dot = len;
    for (size_t i = 0; i < len; i++) if (name[i] == '.') dot = i;
    if (dot == len) return "application/octet-stream";
    const char *e = name + dot + 1;
    size_t el = len - dot - 1;
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
        size_t k = 0;
        while (k < el && T[i].ext[k] && (e[k] | 0x20) == T[i].ext[k]) k++;
        if (k == el && !T[i].ext[k]) return T[i].mime;
    }
    return "application/octet-stream";
}
