/* SCIM 2.0 provisioning: the protocol (scim.h). */

#include "ocd/scim.h"
#include "oct/json.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

/* ---- the answer buffer ---------------------------------------------------- */

void ocd_scim_buf_free(ocd_scim_buf *b) {
    if (!b) return;
    free(b->p);
    memset(b, 0, sizeof *b);
}

static void put(ocd_scim_buf *b, const char *s, size_t n) {
    if (b->failed) return;
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 512;
        while (cap < b->len + n + 1) cap *= 2;
        char *p = realloc(b->p, cap);
        if (!p) { b->failed = 1; return; }
        b->p = p; b->cap = cap;
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = 0;
}

static void puts_(ocd_scim_buf *b, const char *s) { put(b, s, strlen(s)); }

static void putf(ocd_scim_buf *b, const char *fmt, ...) {
    char tmp[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof tmp) { b->failed = 1; return; }
    put(b, tmp, (size_t)n);
}

/* A JSON string, quoted and escaped. */
static void put_str(ocd_scim_buf *b, const char *s) {
    puts_(b, "\"");
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        if (*p == '"' || *p == '\\') { char e[2] = { '\\', (char)*p }; put(b, e, 2); }
        else if (*p < 0x20) putf(b, "\\u%04x", *p);
        else put(b, (const char *)p, 1);
    }
    puts_(b, "\"");
}

/* ---- routes ----------------------------------------------------------------- */

static int seg_is(const char *s, size_t n, const char *want) {
    return strlen(want) == n && strncmp(s, want, n) == 0;
}

static int parse_id(const char *s, size_t n, uint64_t *id) {
    uint64_t v = 0;
    if (!n || n > 19) return 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
        v = v * 10 + (uint64_t)(s[i] - '0');
    }
    *id = v;
    return v != 0;
}

/* `s` (n bytes) URL-decoded into out: 0, or -1 when it does not fit or is malformed. */
static int url_decode(const char *s, size_t n, char *out, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '+') c = ' ';
        else if (c == '%') {
            if (i + 2 >= n) return -1;
            int hi = isxdigit((unsigned char)s[i + 1]) ? s[i + 1] : -1, lo = isxdigit((unsigned char)s[i + 2]) ? s[i + 2] : -1;
            if (hi < 0 || lo < 0) return -1;
            char h[3] = { (char)hi, (char)lo, 0 };
            c = (char)strtol(h, NULL, 16);
            if (!c) return -1;
            i += 2;
        }
        if (o + 1 >= cap) return -1;
        out[o++] = c;
    }
    out[o] = 0;
    return 0;
}

/* `attr eq "value"`, the one filter identity providers send: userName or
 * externalId. Anything else is -1 (the writer answers invalidFilter). */
static int parse_filter(const char *f, char *value, size_t cap) {
    while (*f == ' ') f++;
    int which = 0;
    if (!strncasecmp(f, "userName", 8)) { which = OCD_SCIM_FILTER_USERNAME; f += 8; }
    else if (!strncasecmp(f, "externalId", 10)) { which = OCD_SCIM_FILTER_EXTERNAL_ID; f += 10; }
    else return -1;
    if (*f != ' ') return -1;
    while (*f == ' ') f++;
    if (strncasecmp(f, "eq", 2) || f[2] != ' ') return -1;
    f += 2;
    while (*f == ' ') f++;
    if (*f++ != '"') return -1;
    size_t o = 0;
    for (; *f && *f != '"'; f++) {
        if (*f == '\\' && f[1]) f++;
        if (o + 1 >= cap) return -1;
        value[o++] = *f;
    }
    if (*f != '"') return -1;
    value[o] = 0;
    for (f++; *f == ' '; f++) {}
    return *f ? -1 : which;
}

void ocd_scim_route_of(const char *method, size_t mlen, const char *path, size_t plen, ocd_scim_route *out) {
    static const char PFX[] = OCD_SCIM_PREFIX;
    memset(out, 0, sizeof *out);
    out->start_index = 1;
    out->count = OCD_SCIM_PAGE_MAX;
    if (plen < sizeof PFX - 1 || memcmp(path, PFX, sizeof PFX - 1)) { out->kind = OCD_SCIM_NOT_FOUND; return; }
    const char *p = path + sizeof PFX - 1;
    size_t n = plen - (sizeof PFX - 1);
    const char *q = memchr(p, '?', n);
    size_t rn = q ? (size_t)(q - p) : n;
    const char *slash = memchr(p, '/', rn);
    size_t first = slash ? (size_t)(slash - p) : rn;
    const char *rest = slash ? slash + 1 : NULL;
    size_t restn = slash ? rn - first - 1 : 0;
    int get = mlen == 3 && !memcmp(method, "GET", 3);
    out->kind = OCD_SCIM_UNSUPPORTED;
    if (seg_is(p, first, "ServiceProviderConfig") && !rest) { if (get) out->kind = OCD_SCIM_CONFIG; return; }
    if (seg_is(p, first, "Schemas") && !rest) { if (get) out->kind = OCD_SCIM_SCHEMAS; return; }
    if (seg_is(p, first, "ResourceTypes") && !rest) { if (get) out->kind = OCD_SCIM_RESOURCE_TYPES; return; }
    if (!seg_is(p, first, "Users")) return;
    if (!rest || !restn) {
        if (get) {
            out->kind = OCD_SCIM_LIST;
            /* The query: filter, startIndex, count. */
            for (const char *a = q ? q + 1 : NULL; a && a < p + n;) {
                const char *e = memchr(a, '&', (size_t)(p + n - a));
                size_t an = e ? (size_t)(e - a) : (size_t)(p + n - a);
                const char *eq = memchr(a, '=', an);
                if (eq) {
                    char val[OCD_SCIM_FIELD * 2];
                    size_t kn = (size_t)(eq - a);
                    if (url_decode(eq + 1, an - kn - 1, val, sizeof val) != 0) { out->filter = -1; }
                    else if (seg_is(a, kn, "filter")) out->filter = parse_filter(val, out->filter_value, sizeof out->filter_value);
                    else if (seg_is(a, kn, "startIndex")) { long v = atol(val); out->start_index = v < 1 ? 1 : v > 1000000000L ? 1000000000u : (uint32_t)v; }
                    else if (seg_is(a, kn, "count")) { long v = atol(val); out->count = v < 0 ? 0 : v > OCD_SCIM_PAGE_MAX ? OCD_SCIM_PAGE_MAX : (uint32_t)v; }
                }
                a = e ? e + 1 : NULL;
            }
        } else if (mlen == 4 && !memcmp(method, "POST", 4)) out->kind = OCD_SCIM_CREATE;
        return;
    }
    if (memchr(rest, '/', restn) || !parse_id(rest, restn, &out->id)) {
        /* An id of a shape ours never have: a user that does not exist, answered
         * as a GET of id 0 is (404), whatever the method. */
        if (!memchr(rest, '/', restn)) { out->id = 0; out->kind = OCD_SCIM_GET; }
        return;
    }
    if (get) out->kind = OCD_SCIM_GET;
    else if (mlen == 3 && !memcmp(method, "PUT", 3)) out->kind = OCD_SCIM_REPLACE;
    else if (mlen == 5 && !memcmp(method, "PATCH", 5)) out->kind = OCD_SCIM_PATCH;
    else if (mlen == 6 && !memcmp(method, "DELETE", 6)) out->kind = OCD_SCIM_DELETE;
}

/* ---- request bodies --------------------------------------------------------- */

int ocd_scim_address_ok(const char *a) {
    const char *at = a ? strchr(a, '@') : NULL;
    return at && at > a && at[1] && !strchr(at + 1, '@') && !strchr(a, ' ') && strlen(a) < OCD_SCIM_FIELD;
}

static void lower(char *s) { for (; *s; s++) *s = (char)tolower((unsigned char)*s); }

/* `true`, `false`, or the strings "True" and "False" some providers send. */
static int json_bool(const oct_json *d, int i, int *out) {
    if (i < 0) return -1;
    const jsmntok_t *t = &d->t[i];
    const char *s = d->js + t->start;
    size_t n = (size_t)(t->end - t->start);
    if ((n == 4 && !strncasecmp(s, "true", 4))) { *out = 1; return 0; }
    if ((n == 5 && !strncasecmp(s, "false", 5))) { *out = 0; return 0; }
    return -1;
}

/* The attributes of a user object at `obj` into out, those it carries. */
static int read_attrs(const oct_json *d, int obj, ocd_scim_user *out, char *why, size_t cap) {
    char email[OCD_SCIM_FIELD] = "", given[OCD_SCIM_FIELD / 2 - 1] = "", family[OCD_SCIM_FIELD / 2 - 1] = "";
    int k;
    if (d->t[obj].type != JSMN_OBJECT) { snprintf(why, cap, "a user is an object"); return -1; }
    if ((k = oct_json_get(d, obj, "userName")) >= 0) {
        if (oct_json_str(d, k, out->user_name, sizeof out->user_name) != 0) { snprintf(why, cap, "userName is not a string"); return -1; }
        out->has_user_name = 1;
    }
    if ((k = oct_json_get(d, obj, "displayName")) >= 0) {
        if (oct_json_str(d, k, out->display_name, sizeof out->display_name) != 0) { snprintf(why, cap, "displayName is not a string"); return -1; }
        out->has_display_name = 1;
    }
    if ((k = oct_json_get(d, obj, "name")) >= 0 && d->t[k].type == JSMN_OBJECT && !out->has_display_name) {
        if (oct_json_get_str(d, k, "formatted", out->display_name, sizeof out->display_name) == 0 && out->display_name[0])
            out->has_display_name = 1;
        else {
            oct_json_get_str(d, k, "givenName", given, sizeof given);
            oct_json_get_str(d, k, "familyName", family, sizeof family);
            if (given[0] || family[0]) {
                snprintf(out->display_name, sizeof out->display_name, "%s%s%s", given, given[0] && family[0] ? " " : "", family);
                out->has_display_name = 1;
            }
        }
    }
    if ((k = oct_json_get(d, obj, "emails")) >= 0 && d->t[k].type == JSMN_ARRAY) {
        int e = k + 1;
        for (int i = 0; i < d->t[k].size; i++, e = oct_json_skip(d, e)) {
            char v[OCD_SCIM_FIELD];
            int pk = oct_json_get(d, e, "primary"), primary = 0;
            if (d->t[e].type != JSMN_OBJECT || oct_json_get_str(d, e, "value", v, sizeof v) != 0) continue;
            json_bool(d, pk, &primary);
            if (!email[0] || primary) snprintf(email, sizeof email, "%s", v);
        }
    }
    if ((k = oct_json_get(d, obj, "externalId")) >= 0) {
        if (oct_json_str(d, k, out->external_id, sizeof out->external_id) != 0) { snprintf(why, cap, "externalId is not a string"); return -1; }
        out->has_external_id = 1;
    }
    if ((k = oct_json_get(d, obj, "active")) >= 0) {
        if (json_bool(d, k, &out->active) != 0) { snprintf(why, cap, "active is not a boolean"); return -1; }
        out->has_active = 1;
    }
    /* The address the account is bound to: userName when it is one, else the
     * primary email. */
    if (out->has_user_name && !ocd_scim_address_ok(out->user_name) && ocd_scim_address_ok(email))
        snprintf(out->user_name, sizeof out->user_name, "%s", email);
    if (out->has_user_name) {
        if (!ocd_scim_address_ok(out->user_name)) { snprintf(why, cap, "userName is not an email address"); return -1; }
        lower(out->user_name);
    }
    return 0;
}

/* One PATCH operation's value for `path` into out. Paths for attributes this
 * does not keep (a title, a phone, the parts of a name) are accepted and set
 * nothing: providers send whole profiles. */
static int patch_path(const oct_json *d, const char *path, int v, ocd_scim_user *out, char *why, size_t cap) {
    if (!strcasecmp(path, "active")) {
        if (json_bool(d, v, &out->active) != 0) { snprintf(why, cap, "active is not a boolean"); return -1; }
        out->has_active = 1;
    } else if (!strcasecmp(path, "displayName") || !strcasecmp(path, "name.formatted")) {
        if (oct_json_str(d, v, out->display_name, sizeof out->display_name) != 0) { snprintf(why, cap, "%s is not a string", path); return -1; }
        out->has_display_name = 1;
    } else if (!strcasecmp(path, "userName")) {
        if (oct_json_str(d, v, out->user_name, sizeof out->user_name) != 0 || !ocd_scim_address_ok(out->user_name)) {
            snprintf(why, cap, "userName is not an email address"); return -1;
        }
        lower(out->user_name);
        out->has_user_name = 1;
    } else if (!strcasecmp(path, "externalId")) {
        if (oct_json_str(d, v, out->external_id, sizeof out->external_id) != 0) { snprintf(why, cap, "externalId is not a string"); return -1; }
        out->has_external_id = 1;
    }
    return 0;
}

int ocd_scim_parse_user(const char *body, size_t len, int patch, ocd_scim_user *out, char *why, size_t cap) {
    oct_json d;
    memset(out, 0, sizeof *out);
    snprintf(why, cap, "the body is not JSON");
    if (!body || !len || oct_json_parse(&d, body, len) != 0) return -1;
    int rc = -1;
    if (d.n < 1 || d.t[0].type != JSMN_OBJECT) goto done;
    if (!patch) {
        rc = read_attrs(&d, 0, out, why, cap);
        if (rc == 0 && !out->has_user_name) { snprintf(why, cap, "userName is required"); rc = -1; }
        goto done;
    }
    int ops = oct_json_get(&d, 0, "Operations");
    if (ops < 0) ops = oct_json_get(&d, 0, "operations");
    if (ops < 0 || d.t[ops].type != JSMN_ARRAY) { snprintf(why, cap, "Operations is required"); goto done; }
    int e = ops + 1;
    for (int i = 0; i < d.t[ops].size; i++, e = oct_json_skip(&d, e)) {
        char op[16] = "", path[OCD_SCIM_FIELD] = "";
        if (d.t[e].type != JSMN_OBJECT || oct_json_get_str(&d, e, "op", op, sizeof op) != 0) {
            snprintf(why, cap, "an operation has no op"); goto done;
        }
        int v = oct_json_get(&d, e, "value");
        int has_path = oct_json_get_str(&d, e, "path", path, sizeof path) == 0 && path[0];
        if (!strcasecmp(op, "remove")) {
            if (has_path && !strcasecmp(path, "externalId")) { out->has_external_id = 1; out->external_id[0] = 0; continue; }
            snprintf(why, cap, "only externalId can be removed"); goto done;
        }
        if (strcasecmp(op, "replace") && strcasecmp(op, "add")) { snprintf(why, cap, "op %s is not supported", op); goto done; }
        if (v < 0) { snprintf(why, cap, "an operation has no value"); goto done; }
        if (has_path) { if (patch_path(&d, path, v, out, why, cap) != 0) goto done; }
        else {
            ocd_scim_user part;
            memset(&part, 0, sizeof part);
            if (read_attrs(&d, v, &part, why, cap) != 0) goto done;
            if (part.has_user_name) { out->has_user_name = 1; memcpy(out->user_name, part.user_name, sizeof out->user_name); }
            if (part.has_display_name) { out->has_display_name = 1; memcpy(out->display_name, part.display_name, sizeof out->display_name); }
            if (part.has_external_id) { out->has_external_id = 1; memcpy(out->external_id, part.external_id, sizeof out->external_id); }
            if (part.has_active) { out->has_active = 1; out->active = part.active; }
        }
    }
    rc = 0;
done:
    oct_json_free(&d);
    return rc;
}

/* ---- answers ------------------------------------------------------------------ */

static void put_time(ocd_scim_buf *b, uint64_t ms) {
    time_t s = (time_t)(ms / 1000);
    struct tm tm;
    gmtime_r(&s, &tm);
    char t[32];
    strftime(t, sizeof t, "%Y-%m-%dT%H:%M:%SZ", &tm);
    put_str(b, t);
}

void ocd_scim_user_json(ocd_scim_buf *b, const ocd_scim_row *u) {
    putf(b, "{\"schemas\":[\"urn:ietf:params:scim:schemas:core:2.0:User\"],\"id\":\"%llu\"", (unsigned long long)u->id);
    if (u->external_id && u->external_id[0]) { puts_(b, ",\"externalId\":"); put_str(b, u->external_id); }
    puts_(b, ",\"userName\":"); put_str(b, u->user_name);
    puts_(b, ",\"name\":{\"formatted\":"); put_str(b, u->display_name); puts_(b, "}");
    puts_(b, ",\"displayName\":"); put_str(b, u->display_name);
    if (u->email && u->email[0]) { puts_(b, ",\"emails\":[{\"value\":"); put_str(b, u->email); puts_(b, ",\"primary\":true}]"); }
    putf(b, ",\"active\":%s,\"meta\":{\"resourceType\":\"User\",\"created\":", u->active ? "true" : "false");
    put_time(b, u->created_ms);
    putf(b, ",\"location\":\"" OCD_SCIM_PREFIX "Users/%llu\"}}", (unsigned long long)u->id);
}

void ocd_scim_list_begin(ocd_scim_buf *b, uint64_t total, uint32_t start, uint32_t n) {
    putf(b, "{\"schemas\":[\"urn:ietf:params:scim:api:messages:2.0:ListResponse\"],\"totalResults\":%llu,"
            "\"startIndex\":%u,\"itemsPerPage\":%u,\"Resources\":[", (unsigned long long)total, start, n);
}

void ocd_scim_list_item(ocd_scim_buf *b, const ocd_scim_row *u, int first) {
    if (!first) puts_(b, ",");
    ocd_scim_user_json(b, u);
}

void ocd_scim_list_end(ocd_scim_buf *b) { puts_(b, "]}"); }

void ocd_scim_error_json(ocd_scim_buf *b, int status, const char *scim_type, const char *detail) {
    putf(b, "{\"schemas\":[\"urn:ietf:params:scim:api:messages:2.0:Error\"],\"status\":\"%d\"", status);
    if (scim_type) { puts_(b, ",\"scimType\":"); put_str(b, scim_type); }
    puts_(b, ",\"detail\":"); put_str(b, detail ? detail : "");
    puts_(b, "}");
}

void ocd_scim_static_json(ocd_scim_buf *b, int kind) {
    if (kind == OCD_SCIM_CONFIG) {
        puts_(b, "{\"schemas\":[\"urn:ietf:params:scim:schemas:core:2.0:ServiceProviderConfig\"],"
                 "\"patch\":{\"supported\":true},\"bulk\":{\"supported\":false,\"maxOperations\":0,\"maxPayloadSize\":0},"
                 "\"filter\":{\"supported\":true,\"maxResults\":100},\"changePassword\":{\"supported\":false},"
                 "\"sort\":{\"supported\":false},\"etag\":{\"supported\":false},"
                 "\"authenticationSchemes\":[{\"type\":\"oauthbearertoken\",\"name\":\"Bearer token\","
                 "\"description\":\"The token set as OPENCHIME_SCIM_TOKEN\",\"primary\":true}],"
                 "\"meta\":{\"resourceType\":\"ServiceProviderConfig\",\"location\":\"" OCD_SCIM_PREFIX "ServiceProviderConfig\"}}");
    } else if (kind == OCD_SCIM_RESOURCE_TYPES) {
        puts_(b, "{\"schemas\":[\"urn:ietf:params:scim:api:messages:2.0:ListResponse\"],\"totalResults\":1,"
                 "\"startIndex\":1,\"itemsPerPage\":1,\"Resources\":[{\"schemas\":[\"urn:ietf:params:scim:schemas:core:2.0:ResourceType\"],"
                 "\"id\":\"User\",\"name\":\"User\",\"endpoint\":\"/Users\",\"schema\":\"urn:ietf:params:scim:schemas:core:2.0:User\","
                 "\"meta\":{\"resourceType\":\"ResourceType\",\"location\":\"" OCD_SCIM_PREFIX "ResourceTypes/User\"}}]}");
    } else {
        puts_(b, "{\"schemas\":[\"urn:ietf:params:scim:api:messages:2.0:ListResponse\"],\"totalResults\":1,"
                 "\"startIndex\":1,\"itemsPerPage\":1,\"Resources\":[{\"schemas\":[\"urn:ietf:params:scim:schemas:core:2.0:Schema\"],"
                 "\"id\":\"urn:ietf:params:scim:schemas:core:2.0:User\",\"name\":\"User\",\"attributes\":["
                 "{\"name\":\"userName\",\"type\":\"string\",\"required\":true,\"uniqueness\":\"server\",\"mutability\":\"readWrite\"},"
                 "{\"name\":\"displayName\",\"type\":\"string\",\"required\":false,\"mutability\":\"readWrite\"},"
                 "{\"name\":\"externalId\",\"type\":\"string\",\"required\":false,\"mutability\":\"readWrite\"},"
                 "{\"name\":\"active\",\"type\":\"boolean\",\"required\":false,\"mutability\":\"readWrite\"}],"
                 "\"meta\":{\"resourceType\":\"Schema\",\"location\":\"" OCD_SCIM_PREFIX "Schemas/urn:ietf:params:scim:schemas:core:2.0:User\"}}]}");
    }
}
