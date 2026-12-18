/* Socket Mode's bookkeeping (appsocket.h, docs/details/APPS.md §5.3). */
#include "ocd/appsocket.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "oct/json.h"
#include "ocs/random.h"

#define TICKETS_MAX 64

typedef struct {
    uint64_t delivery;
    uint64_t deadline;
    char     id[37];
} inflight;

typedef struct {
    uint64_t conn, install;
    unsigned n;
    inflight f[OCD_APPSOCK_INFLIGHT];
} sock;

typedef struct {
    char     t[OCD_APPSOCK_TICKET_LEN + 1];
    uint64_t install, until;
} ticket;

struct ocd_appsock {
    ticket   tk[TICKETS_MAX];
    sock    *s;
    size_t   n, cap;
    uint64_t *taking;
    size_t   n_taking;
};

ocd_appsock *ocd_appsock_new(void) { return calloc(1, sizeof(ocd_appsock)); }

void ocd_appsock_free(ocd_appsock *s) {
    if (!s) return;
    memset(s->tk, 0, sizeof s->tk);
    free(s->s);
    free(s->taking);
    free(s);
}

static void hex(const uint8_t *b, size_t n, char *out) {
    static const char H[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) { out[2 * i] = H[b[i] >> 4]; out[2 * i + 1] = H[b[i] & 15]; }
    out[2 * n] = '\0';
}

int ocd_appsock_ticket(ocd_appsock *s, uint64_t install, uint64_t now, char out[OCD_APPSOCK_TICKET_LEN + 1]) {
    if (!s || !install) return -1;
    /* The slot of one expired or used, else the one nearest its end. */
    int k = 0;
    for (int i = 0; i < TICKETS_MAX; i++) {
        if (!s->tk[i].install || s->tk[i].until <= now) { k = i; break; }
        if (s->tk[i].until < s->tk[k].until) k = i;
    }
    uint8_t r[OCD_APPSOCK_TICKET_LEN / 2];
    if (ocs_random_bytes(r, sizeof r) != 0) return -1;
    hex(r, sizeof r, s->tk[k].t);
    s->tk[k].install = install;
    s->tk[k].until = now + OCD_APPSOCK_TICKET_MS;
    memcpy(out, s->tk[k].t, OCD_APPSOCK_TICKET_LEN + 1);
    return 0;
}

uint64_t ocd_appsock_redeem(ocd_appsock *s, const char *path, size_t len, uint64_t now) {
    if (!s || !path) return 0;
    const char *q = memchr(path, '?', len);
    if (!q) return 0;
    const char *end = path + len, *p = q + 1;
    while (p < end) {
        const char *amp = memchr(p, '&', (size_t)(end - p));
        const char *stop = amp ? amp : end;
        if ((size_t)(stop - p) == 7 + OCD_APPSOCK_TICKET_LEN && memcmp(p, "ticket=", 7) == 0) {
            const char *v = p + 7;
            for (int i = 0; i < TICKETS_MAX; i++) {
                ticket *t = &s->tk[i];
                if (!t->install) continue;
                unsigned diff = 0;
                for (size_t c = 0; c < OCD_APPSOCK_TICKET_LEN; c++) diff |= (unsigned)(t->t[c] ^ v[c]);
                if (diff) continue;
                uint64_t install = t->until > now ? t->install : 0;
                memset(t, 0, sizeof *t);                     /* single use, good or late */
                return install;
            }
            return 0;
        }
        p = stop + 1;
    }
    return 0;
}

static sock *find(const ocd_appsock *s, uint64_t conn) {
    for (size_t i = 0; s && i < s->n; i++)
        if (s->s[i].conn == conn) return &s->s[i];
    return NULL;
}

unsigned ocd_appsock_count(const ocd_appsock *s, uint64_t install) {
    unsigned n = 0;
    for (size_t i = 0; s && i < s->n; i++) n += s->s[i].install == install;
    return n;
}

int ocd_appsock_attach(ocd_appsock *s, uint64_t conn, uint64_t install, int *first) {
    if (!s || !conn || !install || find(s, conn)) return -1;
    unsigned have = ocd_appsock_count(s, install);
    if (have >= OCD_APPSOCK_PER_APP) return -1;
    if (s->n == s->cap) {
        size_t nc = s->cap ? s->cap * 2 : 8;
        sock *g = realloc(s->s, nc * sizeof *g);
        if (!g) return -1;
        s->s = g; s->cap = nc;
    }
    sock *k = &s->s[s->n++];
    memset(k, 0, sizeof *k);
    k->conn = conn; k->install = install;
    if (first) *first = have == 0;
    return 0;
}

uint64_t ocd_appsock_install_of(const ocd_appsock *s, uint64_t conn) {
    const sock *k = find(s, conn);
    return k ? k->install : 0;
}

size_t ocd_appsock_installs(const ocd_appsock *s, uint64_t *out, size_t cap) {
    size_t n = 0;
    for (size_t i = 0; s && i < s->n; i++) {
        size_t k = 0;
        while (k < n && out[k] != s->s[i].install) k++;
        if (k == n && n < cap) out[n++] = s->s[i].install;
    }
    return n;
}

size_t ocd_appsock_conns_of(const ocd_appsock *s, uint64_t install, uint64_t *out, size_t cap) {
    size_t n = 0;
    for (size_t i = 0; s && i < s->n && n < cap; i++)
        if (s->s[i].install == install) out[n++] = s->s[i].conn;
    return n;
}

static void done_of(ocd_appsock_done *d, const sock *k, const inflight *f, int ok, const char *reason) {
    memset(d, 0, sizeof *d);
    d->delivery = f->delivery;
    d->conn = k->conn;
    d->ok = ok;
    snprintf(d->reason, sizeof d->reason, "%s", reason);
}

size_t ocd_appsock_detach(ocd_appsock *s, uint64_t conn, ocd_appsock_done *out, size_t cap) {
    sock *k = find(s, conn);
    if (!k) return 0;
    size_t n = 0;
    for (unsigned i = 0; i < k->n && n < cap; i++) done_of(&out[n++], k, &k->f[i], 0, "connection_closed");
    uint64_t install = k->install;
    *k = s->s[--s->n];
    if (!ocd_appsock_count(s, install)) ocd_appsock_set_taking(s, install, 0);
    return n;
}

uint64_t ocd_appsock_pick(const ocd_appsock *s, uint64_t install) {
    const sock *best = NULL;
    for (size_t i = 0; s && i < s->n; i++) {
        const sock *k = &s->s[i];
        if (k->install != install || k->n >= OCD_APPSOCK_INFLIGHT) continue;
        if (!best || k->n < best->n) best = k;
    }
    return best ? best->conn : 0;
}

unsigned ocd_appsock_room(const ocd_appsock *s, uint64_t install) {
    unsigned room = 0;
    for (size_t i = 0; s && i < s->n; i++)
        if (s->s[i].install == install) room += OCD_APPSOCK_INFLIGHT - s->s[i].n;
    return room;
}

int ocd_appsock_taking(const ocd_appsock *s, uint64_t install) {
    for (size_t i = 0; s && i < s->n_taking; i++)
        if (s->taking[i] == install) return 1;
    return 0;
}

void ocd_appsock_set_taking(ocd_appsock *s, uint64_t install, int on) {
    if (!s) return;
    for (size_t i = 0; i < s->n_taking; i++)
        if (s->taking[i] == install) {
            if (!on) s->taking[i] = s->taking[--s->n_taking];
            return;
        }
    if (!on) return;
    uint64_t *g = realloc(s->taking, (s->n_taking + 1) * sizeof *g);
    if (!g) return;
    s->taking = g;
    s->taking[s->n_taking++] = install;
}

int ocd_appsock_envelope(ocd_appsock *s, uint64_t conn, uint64_t delivery, const char *type,
                         const char *payload, int accepts_response, uint32_t attempts,
                         const char *reason, uint64_t now, ocd_mcp_buf *b) {
    sock *k = find(s, conn);
    if (!k || k->n >= OCD_APPSOCK_INFLIGHT || !payload) return -1;
    uint8_t r[16];
    if (ocs_random_bytes(r, sizeof r) != 0) return -1;
    r[6] = (uint8_t)((r[6] & 0x0f) | 0x40);           /* a version-4 UUID, as Slack's are */
    r[8] = (uint8_t)((r[8] & 0x3f) | 0x80);
    char h[33];
    hex(r, sizeof r, h);
    inflight *f = &k->f[k->n];
    snprintf(f->id, sizeof f->id, "%.8s-%.4s-%.4s-%.4s-%.12s", h, h + 8, h + 12, h + 16, h + 20);
    f->delivery = delivery;
    f->deadline = now + OCD_APPSOCK_ACK_MS;
    ocd_mcp_putf(b, "{\"envelope_id\":\"%s\",\"payload\":", f->id);
    ocd_mcp_put(b, payload);
    ocd_mcp_putf(b, ",\"type\":\"%s\",\"accepts_response_payload\":%s,\"retry_attempt\":%u,\"retry_reason\":",
                 type, accepts_response ? "true" : "false", attempts);
    ocd_mcp_put_str(b, reason ? reason : "", reason ? strlen(reason) : 0);
    ocd_mcp_put(b, "}");
    if (b->failed) return -1;
    k->n++;
    return 0;
}

int ocd_appsock_message(ocd_appsock *s, uint64_t conn, const char *json, size_t len, ocd_appsock_done *out) {
    sock *k = find(s, conn);
    if (!k || !json || !len || len > OCD_APPSOCK_MSG_MAX) return -1;
    oct_json d;
    if (oct_json_parse(&d, json, len) != 0) return -1;
    char id[40];
    int rc = -1;
    if (d.n > 0 && d.t[0].type == JSMN_OBJECT && oct_json_get_str(&d, 0, "envelope_id", id, sizeof id) == 0) {
        rc = 0;
        for (unsigned i = 0; i < k->n; i++) {
            if (strcmp(k->f[i].id, id) != 0) continue;
            done_of(out, k, &k->f[i], 1, "");
            int p = oct_json_get(&d, 0, "payload");
            if (p >= 0 && d.t[p].type == JSMN_OBJECT) {
                size_t pl = (size_t)(d.t[p].end - d.t[p].start);
                out->payload = malloc(pl + 1);
                if (out->payload) { memcpy(out->payload, json + d.t[p].start, pl); out->payload[pl] = '\0'; }
            }
            k->f[i] = k->f[--k->n];
            rc = 1;
            break;
        }
    }
    oct_json_free(&d);
    return rc;
}

size_t ocd_appsock_expired(ocd_appsock *s, uint64_t now, ocd_appsock_done *out, size_t cap) {
    size_t n = 0;
    for (size_t i = 0; s && i < s->n; i++) {
        sock *k = &s->s[i];
        for (unsigned j = 0; j < k->n && n < cap;) {
            if (k->f[j].deadline > now) { j++; continue; }
            done_of(&out[n++], k, &k->f[j], 0, "timeout");
            k->f[j] = k->f[--k->n];
        }
    }
    return n;
}

void ocd_appsock_hello(const ocd_appsock *s, uint64_t install, ocd_mcp_buf *b) {
    ocd_mcp_putf(b, "{\"type\":\"hello\",\"num_connections\":%u,\"debug_info\":{\"host\":\"openchimed\"},"
                    "\"connection_info\":{\"app_id\":\"A%llu\"}}",
                 ocd_appsock_count(s, install), (unsigned long long)install);
}

void ocd_appsock_disconnect(const char *reason, ocd_mcp_buf *b) {
    ocd_mcp_put(b, "{\"type\":\"disconnect\",\"reason\":");
    ocd_mcp_put_str(b, reason, strlen(reason));
    ocd_mcp_put(b, ",\"debug_info\":{\"host\":\"openchimed\"}}");
}
