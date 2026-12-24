/* The event loop (netloop.h): the web widget (WEB-WIDGET.md). A site the
 * operator allows embeds a chat; its visitor gets a session (a token, shown
 * once), then either keeps a WebSocket open -- its messages in, every reply
 * pushed out as it is posted -- or writes through POST send and reads through
 * GET poll, held until there is something to say. Every HTTP answer carries
 * the site's CORS headers; a site not allowed is refused 403 and told nothing
 * more. */

#include "ocd/netloop.priv.h"
#include "ocd/widget.h"
#include "ocd/ratelimit.h"
#include "ocd/auth.h"
#include "oct/json.h"
#include "ocd/webhooks_out.h"

/* What a widget request waits for. */
typedef struct wg_req {
    int      route;                /* OCD_WIDGET_R_* */
    int      create;               /* a session made, not resumed */
    uint8_t  token[32];            /* ...the token made, to hand back once */
    char     origin[256];          /* the site, as its browser sent it */
    char    *text;                 /* SEND: the message, or the address with `email` (heap) */
    int      email;
    uint64_t after;                /* POLL: what the visitor has */
    uint64_t visitor, root;        /* known once the session is; root 0 while it has no chat */
    uint64_t channel;              /* ...where its chat is */
    uint64_t own;                  /* ...and that again when the channel is the chat's own, else 0 */
    int      ready;                /* a chat can be had */
    /* The WebSocket's: its connection, signed in, the last message it was
     * sent, and a read under way (and another wanted after it). */
    uint64_t conn_id;
    int      live, waiting, again;
    uint64_t last;
} wg_req;

/* A poll held with nothing to say yet: answered when its thread has a reply,
 * or empty at its deadline. */
typedef struct wg_poll {
    uint64_t conn_id, visitor, root, own, after, deadline;
    struct wg_poll *next;
} wg_poll;

/* A visitor's first message, waiting for its chat to be opened. */
typedef struct wg_first {
    uint64_t visitor, channel, own;
    char    *text;
    struct wg_first *next;
} wg_first;

static __thread wg_poll  *g_polls;
static __thread wg_first *g_firsts;
static __thread ocd_ratelimit *g_rl_addr, *g_rl_origin, *g_rl_visitor;

/* The WebSockets signed in, by their requests (each its connection's). */
#define WG_LIVE_MAX 4096
static __thread wg_req *g_live[WG_LIVE_MAX];
static __thread size_t  g_nlive;

void ocd_nl_widget_req_free(wg_req *w) {
    if (!w) return;
    for (size_t i = 0; i < g_nlive; i++) if (g_live[i] == w) { g_live[i] = g_live[--g_nlive]; break; }
    free(w->text);
    free(w);
}

/* An answer, with the site's CORS headers, and the connection let go. */
static void wg_answer(conn *c, int status, const char *origin, const char *body, const char *extra) {
    char ex[700];
    snprintf(ex, sizeof ex, "%s%s%s%sCache-Control: no-store\r\n%s",
             origin ? "Access-Control-Allow-Origin: " : "", origin ? origin : "", origin ? "\r\n" : "",
             origin ? "Vary: Origin\r\n" : "", extra ? extra : "");
    size_t blen = body ? strlen(body) : 0;
    char head[OCD_HTTP_HEAD_MAX];
    size_t hl = ocd_http_head_ex(head, sizeof head, status, "application/json", blen, ex);
    if (hl) ocd_nl_out_append(c, (const uint8_t *)head, hl);
    if (blen) ocd_nl_out_append(c, (const uint8_t *)body, blen);
}

static void wg_done(int ep, conn **conns, conn *c) {
    ocd_nl_widget_req_free(c->wg);
    c->wg = NULL;
    ocd_nl_flush_out(c);
    ocd_nl_conn_close(ep, conns, c->fd);
}

/* Over a limit: 1, answered 429 with when to come back. */
static int wg_limited(ocd_ratelimit **rl, uint32_t per_minute, const char *key, conn *c, const char *origin) {
    if (!*rl) *rl = ocd_ratelimit_new(per_minute, 60000, 4096);
    if (!*rl) return 0;
    uint64_t now = ocd_nl_wall_ms();
    if (ocd_ratelimit_blocked(*rl, key, now)) {
        wg_answer(c, 429, origin, "{\"error\":\"too many requests\"}", "Retry-After: 60\r\n");
        return 1;
    }
    ocd_ratelimit_record(*rl, key, now);
    return 0;
}

int ocd_nl_on_widget(conn *c, const ocd_http_req *req, ocd_dbwriter *dbw) {
    const ocd_config *cfg = ocd_config_get();
    int route = ocd_widget_route(req->path, req->path_len);
    char origin[256] = "";
    if (req->origin && req->origin_len < sizeof origin) { memcpy(origin, req->origin, req->origin_len); origin[req->origin_len] = '\0'; }
    /* A site the operator has not allowed learns nothing, not even CORS. */
    if (!origin[0] || !ocd_widget_origin_allowed(cfg->widget.origins, origin, strlen(origin))) {
        ocd_nl_http_reply(c, 403, "text/plain", "forbidden\n", 10);
        return -1;
    }
    if (route == OCD_WIDGET_R_NONE || route == OCD_WIDGET_R_WS) {
        wg_answer(c, 404, origin, "{\"error\":\"not found\"}", NULL);
        return -1;
    }
    char key[300];
    snprintf(key, sizeof key, "a:%s", c->source);
    if (wg_limited(&g_rl_addr, OCD_WIDGET_PER_ADDRESS, key, c, origin)) return -1;
    snprintf(key, sizeof key, "o:%s", origin);
    if (wg_limited(&g_rl_origin, OCD_WIDGET_PER_ORIGIN, key, c, origin)) return -1;
    /* A browser's question before its request: counted, and answered. */
    if (req->method_len == 7 && memcmp(req->method, "OPTIONS", 7) == 0) {
        wg_answer(c, 204, origin, NULL, "Access-Control-Allow-Methods: GET, POST\r\n"
                                       "Access-Control-Allow-Headers: Authorization, Content-Type\r\n"
                                       "Access-Control-Max-Age: 600\r\n");
        return -1;
    }

    wg_req *w = calloc(1, sizeof *w);
    if (!w) { wg_answer(c, 500, origin, "{\"error\":\"out of memory\"}", NULL); return -1; }
    w->route = route;
    snprintf(w->origin, sizeof w->origin, "%s", origin);
    uint8_t tok[32];
    int have_tok = 0;
    char *id_token = NULL, *given_name = NULL, *given_email = NULL;
    if (route == OCD_WIDGET_R_SESSION) {
        /* Resumed by the token it carries, or a new visitor; who it is, by the
         * site's token or as it says itself (WEB-WIDGET.md §3c). */
        char *t = NULL;
        const char *bad = NULL;
        if (req->body_len) {
            oct_json d;
            if (oct_json_parse(&d, req->body, req->body_len) == 0 && d.n > 0 && d.t[0].type == JSMN_OBJECT) {
                char hex[80], v[OCD_WIDGET_GIVEN_MAX + 200];
                int i = oct_json_get(&d, 0, "token");
                if (i >= 0 && oct_json_str(&d, i, hex, sizeof hex) == 0) {
                    if (ocd_widget_token_parse(hex, strlen(hex), tok) == 0) have_tok = 1;
                    else t = "bad";
                }
                i = oct_json_get(&d, 0, "id_token");
                if (i >= 0) {
                    static __thread char idt[8192];
                    if (oct_json_str(&d, i, idt, sizeof idt) == 0 && idt[0]) id_token = strdup(idt);
                    else bad = "{\"error\":\"id_token is a token\"}";
                }
                i = oct_json_get(&d, 0, "name");
                if (i >= 0) {
                    if (oct_json_str(&d, i, v, sizeof v) == 0 && ocd_widget_name_ok(v)) given_name = strdup(v);
                    else bad = "{\"error\":\"a name is 1 to 64 characters\"}";
                }
                i = oct_json_get(&d, 0, "email");
                if (i >= 0) {
                    if (oct_json_str(&d, i, v, sizeof v) == 0 && ocd_widget_email_ok(v)) given_email = strdup(v);
                    else bad = "{\"error\":\"that is not an email address\"}";
                }
            }
            oct_json_free(&d);
        }
        if (!bad && id_token && !cfg->widget.jwks_doc) bad = "{\"error\":\"no id_token is taken here\"}";
        if (t || bad) {
            free(id_token); free(given_name); free(given_email);
            ocd_nl_widget_req_free(w);
            if (bad) wg_answer(c, 400, origin, bad, NULL);
            else wg_answer(c, 401, origin, "{\"error\":\"unknown session\"}", NULL);
            return -1;
        }
        /* The site's word is a visitor of its own, whatever token came with it. */
        if (id_token) { have_tok = 0; free(given_name); free(given_email); given_name = given_email = NULL; }
        if (!have_tok) {
            if (ocd_rand_bytes(tok, sizeof tok) != 0) { ocd_nl_widget_req_free(w); wg_answer(c, 500, origin, "{\"error\":\"no randomness\"}", NULL); return -1; }
            w->create = 1;
            memcpy(w->token, tok, sizeof tok);
        }
    } else {
        if (!req->authorization || ocd_widget_token_parse(req->authorization, req->authorization_len, tok) != 0) {
            ocd_nl_widget_req_free(w);
            wg_answer(c, 401, origin, "{\"error\":\"unknown session\"}", NULL);
            return -1;
        }
        int kind = route == OCD_WIDGET_R_SEND ? ocd_widget_parse_frame(req->body, req->body_len, &w->text) : OCD_WIDGET_MESSAGE;
        w->email = kind == OCD_WIDGET_EMAIL;
        if (kind != OCD_WIDGET_MESSAGE && kind != OCD_WIDGET_EMAIL) {
            /* A typing frame is taken and goes nowhere: a visitor is shown typing to nobody (REQ-375). */
            int typing = kind == OCD_WIDGET_TYPING;
            ocd_nl_widget_req_free(w);
            if (typing) wg_answer(c, 202, origin, "{\"ok\":true}", NULL);
            else wg_answer(c, 400, origin, "{\"error\":\"a message is {\\\"type\\\":\\\"message\\\",\\\"text\\\":...}, at most 4000 characters\"}", NULL);
            return -1;
        }
        if (route == OCD_WIDGET_R_POLL && ocd_widget_query_after(req->path, req->path_len, &w->after) != 0) {
            ocd_nl_widget_req_free(w);
            wg_answer(c, 400, origin, "{\"error\":\"after is a message id\"}", NULL);
            return -1;
        }
    }
    ocd_job *j = ocd_job_new(OCD_JOB_WIDGET_SESSION, c->conn_id);
    if (!j) { ocd_nl_widget_req_free(w); wg_answer(c, 500, origin, "{\"error\":\"out of memory\"}", NULL); return -1; }
    j->wg_create = (uint8_t)w->create;
    ocd_widget_token_hash(tok, j->wg_token);
    j->wg_origin = strdup(origin);
    j->wg_id_token = id_token;
    j->wg_name = given_name;
    j->wg_email = given_email;
    c->wg = w;
    c->http_pending = 1;
    ocd_dbwriter_submit(dbw, j);
    return 0;
}

/* A visitor's post: the chat's root, or a reply in it. What the visitor wrote
 * is scanned (DLP.md); the opening the widget writes itself (`scan` 0) is not. */
static int wg_post_as(ocd_dbwriter *dbw, uint64_t visitor, uint64_t channel, uint64_t root, const char *text, int scan) {
    ocd_job *j = ocd_job_new(root ? OCD_JOB_SEND_REPLY : OCD_JOB_SEND, 0);
    if (!j) return -1;
    if (ocd_job_set_body(j, (const uint8_t *)text, strlen(text)) != 0) { free(j); return -1; }
    j->user_id = visitor;
    j->widget = visitor;
    j->channel_id = channel;
    j->parent_id = root;
    if (ocd_rand_bytes(j->idem, OCD_IDEM_LEN) != 0) { ocd_job_free(j); return -1; }
    if (scan) ocd_nl_submit_content(-1, NULL, dbw, j, "widget", ocd_nl_dlp_lane_visitor(visitor));
    else ocd_dbwriter_submit(dbw, j);
    return 0;
}

static int wg_post(ocd_dbwriter *dbw, uint64_t visitor, uint64_t channel, uint64_t root, const char *text) {
    return wg_post_as(dbw, visitor, channel, root, text, 1);
}

/* What `text` is said in: the chat's thread, or the channel it has to itself. */
static int wg_say(ocd_dbwriter *dbw, const wg_req *w, const char *text) {
    return wg_post(dbw, w->visitor, w->channel, w->own ? 0 : w->root, text);
}

/* A visitor's message (`*text`, taken): said in its chat, or -- its first --
 * kept until the writer has found or made where the chat goes and its opening
 * is stored. */
static int wg_send_text(ocd_dbwriter *dbw, wg_req *w, char **text) {
    if (w->root) return wg_say(dbw, w, *text);
    ocd_job *j = ocd_job_new(OCD_JOB_WIDGET_OPEN, 0);
    wg_first *f = j ? calloc(1, sizeof *f) : NULL;
    if (!f) { ocd_job_free(j); return -1; }
    f->visitor = w->visitor; f->text = *text; *text = NULL;
    f->next = g_firsts; g_firsts = f;
    j->user_id = w->visitor;
    ocd_dbwriter_submit(dbw, j);
    return 0;
}

/* Where a reply may be sent, kept with the visitor and said in its chat, which
 * is where the team reads it. */
static int wg_give_email(ocd_dbwriter *dbw, const wg_req *w, const char *address) {
    ocd_job *j = ocd_job_new(OCD_JOB_WIDGET_EMAIL, 0);
    if (!j) return -1;
    if (ocd_job_set_body(j, (const uint8_t *)address, strlen(address)) != 0) { ocd_job_free(j); return -1; }
    j->user_id = w->visitor;
    ocd_dbwriter_submit(dbw, j);
    char said[300];
    snprintf(said, sizeof said, "My email address is %s", address);
    return wg_say(dbw, w, said);
}

/* What the writer's answer `r` says of a visitor, kept on its request. */
static void wg_session(wg_req *w, const ocd_dbres *r) {
    w->visitor = r->author_id;
    w->root = r->message_id;
    w->channel = r->channel_id;
    w->own = r->wg_private ? r->channel_id : 0;
    w->ready = r->wg_ready;
}

/* The visitor's number, and, outside the hours or with nobody who answers
 * online, when somebody will be there (0: now is the time, but nobody is) and
 * whether an email address would be taken. */
static void wg_status(const ocd_dbres *r, conn **conns, char *out, size_t cap) {
    uint64_t next = 0;
    int open = ocd_widget_open_at(ocd_config_get()->widget.hours, ocd_nl_wall_ms(), &next) != 0, here = 0;
    for (size_t i = 0; open && i < r->n_members && !here; i++) here = ocd_nl_presence_of(conns, r->members[i]) == OCW_PRESENCE_ONLINE;
    int n = snprintf(out, cap, "\"visitor\":%llu", (unsigned long long)r->author_id);
    if (!here) snprintf(out + n, cap - (size_t)n, ",\"away\":{\"opens\":%llu,\"email\":%s}", (unsigned long long)next, r->wg_emailed ? "false" : "true");
}

static void wg_poll_job(ocd_dbwriter *dbw, uint64_t conn_id, uint64_t visitor, uint64_t after) {
    ocd_job *j = ocd_job_new(OCD_JOB_WIDGET_POLL, conn_id);
    if (!j) return;
    j->user_id = visitor;
    j->wg_after = after;
    ocd_dbwriter_submit(dbw, j);
}

/* --- the WebSocket ----------------------------------------------------------- */

/* One message to the visitor: JSON objects, a line each. */
static void wg_ws_send(conn *c, const char *json, size_t n) {
    if (!n) return;
    ocd_nl_out_append(c, (const uint8_t *)json, n);
    if (json[n - 1] != '\n') ocd_nl_out_append(c, (const uint8_t *)"\n", 1);
    ocd_nl_flush_out(c);
}

static void wg_ws_close(int ep, conn **conns, conn *c, const char *json) {
    wg_ws_send(c, json, strlen(json));
    ocd_nl_widget_req_free(c->wg);
    c->wg = NULL;
    ocd_nl_conn_close(ep, conns, c->fd);
}

void ocd_nl_widget_ws_opened(int ep, conn **conns, conn *c, const uint8_t *origin, size_t n) {
    wg_req *w = calloc(1, sizeof *w);
    if (!w || n >= sizeof w->origin) { free(w); ocd_nl_conn_close(ep, conns, c->fd); return; }
    w->route = OCD_WIDGET_R_WS;
    memcpy(w->origin, origin, n);
    w->conn_id = c->conn_id;
    c->wg = w;
    char key[300];
    snprintf(key, sizeof key, "a:%s", c->source);
    int over = 0;
    uint64_t now = ocd_nl_wall_ms();
    ocd_ratelimit **rls[2] = { &g_rl_addr, &g_rl_origin };
    uint32_t per[2] = { OCD_WIDGET_PER_ADDRESS, OCD_WIDGET_PER_ORIGIN };
    for (int k = 0; k < 2 && !over; k++) {
        if (k == 1) snprintf(key, sizeof key, "o:%s", w->origin);
        if (!*rls[k]) *rls[k] = ocd_ratelimit_new(per[k], 60000, 4096);
        if (*rls[k] && ocd_ratelimit_blocked(*rls[k], key, now)) over = 1;
        else if (*rls[k]) ocd_ratelimit_record(*rls[k], key, now);
    }
    if (over) wg_ws_close(ep, conns, c, "{\"type\":\"error\",\"error\":\"too many requests\",\"retry_after\":60}");
}

int ocd_nl_widget_ws_frame(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *data, size_t len) {
    wg_req *w = c->wg;
    if (!w) return -1;
    char *text = NULL;
    int kind = ocd_widget_parse_frame((const char *)data, len, &text);
    if (!w->live) {
        /* First, and only first, the session: {"type":"auth","token":...,"after":id}. */
        uint8_t tok[32];
        if (w->visitor || kind != OCD_WIDGET_AUTH || ocd_widget_token_parse(text, strlen(text), tok) != 0) {
            free(text);
            wg_ws_close(ep, conns, c, "{\"type\":\"error\",\"error\":\"unknown session\"}");
            return 0;
        }
        free(text);
        oct_json d;
        if (oct_json_parse(&d, (const char *)data, len) == 0) {
            int i = oct_json_get(&d, 0, "after");
            if (i >= 0) (void)oct_json_u64(&d, i, &w->after);
            oct_json_free(&d);
        }
        ocd_job *j = ocd_job_new(OCD_JOB_WIDGET_SESSION, c->conn_id);
        if (!j) return -1;
        ocd_widget_token_hash(tok, j->wg_token);
        j->wg_origin = strdup(w->origin);
        w->visitor = 1;                        /* asked: a second auth is refused */
        ocd_dbwriter_submit(dbw, j);
        return 0;
    }
    if (kind == OCD_WIDGET_TYPING) return 0;   /* shown to nobody: a visitor is not (REQ-375) */
    if (kind != OCD_WIDGET_MESSAGE && !(kind == OCD_WIDGET_EMAIL && w->root)) {
        free(text);
        static const char BAD[] = "{\"type\":\"error\",\"error\":\"a message is {\\\"type\\\":\\\"message\\\",\\\"text\\\":...}, at most 4000 characters\"}";
        wg_ws_send(c, BAD, sizeof BAD - 1);
        return 0;
    }
    char key[40];
    snprintf(key, sizeof key, "v:%llu", (unsigned long long)w->visitor);
    uint64_t now = ocd_nl_wall_ms();
    if (!g_rl_visitor) g_rl_visitor = ocd_ratelimit_new(OCD_WIDGET_PER_VISITOR, 60000, 4096);
    if (g_rl_visitor && ocd_ratelimit_blocked(g_rl_visitor, key, now)) {
        free(text);
        static const char LIM[] = "{\"type\":\"error\",\"error\":\"too many messages\",\"retry_after\":60}";
        wg_ws_send(c, LIM, sizeof LIM - 1);
        return 0;
    }
    if (g_rl_visitor) ocd_ratelimit_record(g_rl_visitor, key, now);
    if (!w->ready) {
        free(text);
        static const char NOCH[] = "{\"type\":\"error\",\"error\":\"the widget has no channel\"}";
        wg_ws_send(c, NOCH, sizeof NOCH - 1);
        return 0;
    }
    int rc = kind == OCD_WIDGET_EMAIL ? wg_give_email(dbw, w, text) : wg_send_text(dbw, w, &text);
    free(text);
    return rc == 0 ? 0 : -1;
}

/* The writer's answer to a WebSocket's question: its session, then what it
 * has not been sent. */
static void wg_ws_result(int ep, conn **conns, ocd_dbwriter *dbw, conn *c, wg_req *w, ocd_dbres *r) {
    if (r->type == OCD_RES_WIDGET_SESSION) {
        if (!r->author_id) { wg_ws_close(ep, conns, c, "{\"type\":\"error\",\"error\":\"unknown session\"}"); return; }
        wg_session(w, r);
        w->last = w->after;
        if (g_nlive == WG_LIVE_MAX) { wg_ws_close(ep, conns, c, "{\"type\":\"error\",\"error\":\"too many visitors\"}"); return; }
        g_live[g_nlive++] = w;
        w->live = 1;
        c->widget_ws = 2;                      /* signed in, as the widget signs in */
        char st[160], ready[200];
        wg_status(r, conns, st, sizeof st);
        int n = snprintf(ready, sizeof ready, "{\"type\":\"ready\",%s}", st);
        wg_ws_send(c, ready, (size_t)n);
        w->waiting = 1;
        wg_poll_job(dbw, c->conn_id, w->visitor, w->last);
        return;
    }
    /* What it has not been sent; a full page means there may be more. */
    w->waiting = 0;
    if (r->body_len) {
        wg_ws_send(c, (const char *)r->body, r->body_len);
        if (r->message_id > w->last) w->last = r->message_id;
        w->again = 1;
    }
    if (w->again) {                            /* more to read, or a reply came meanwhile */
        w->again = 0;
        w->waiting = 1;
        wg_poll_job(dbw, c->conn_id, w->visitor, w->last);
    }
}

int ocd_nl_widget_result(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    if (r->type != OCD_RES_WIDGET_SESSION && r->type != OCD_RES_WIDGET_MESSAGES) return 0;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c || !c->wg) return 1;
    wg_req *w = c->wg;
    if (w->route == OCD_WIDGET_R_WS) { wg_ws_result(ep, conns, dbw, c, w, r); return 1; }
    char body[OCD_WIDGET_BODY_MAX + 128];
    if (r->type == OCD_RES_WIDGET_MESSAGES) {
        if (!r->body_len) {
            /* Nothing yet: held until a reply comes, or the poll's time is up. */
            wg_poll *p = calloc(1, sizeof *p);
            if (!p) { wg_answer(c, 500, w->origin, "{\"error\":\"out of memory\"}", NULL); wg_done(ep, conns, c); return 1; }
            p->conn_id = c->conn_id; p->visitor = w->visitor; p->root = w->root; p->own = w->own; p->after = w->after;
            p->deadline = ocd_nl_wall_ms() + OCD_WIDGET_POLL_MS;
            p->next = g_polls; g_polls = p;
            return 1;
        }
        /* The lines are objects: as an array, they are the answer. */
        size_t n = 0;
        n += (size_t)snprintf(body, sizeof body, "{\"messages\":[");
        for (size_t i = 0; i < r->body_len && n + 4 < sizeof body; i++) {
            char ch = (char)r->body[i];
            if (ch == '\n') { if (i + 1 < r->body_len) body[n++] = ','; }
            else body[n++] = ch;
        }
        snprintf(body + n, sizeof body - n, "]}");
        wg_answer(c, 200, w->origin, body, NULL);
        wg_done(ep, conns, c);
        return 1;
    }
    /* The session. */
    if (!r->author_id && r->err_code) {
        wg_answer(c, r->err_code == OCW_ERR_FORBIDDEN ? 403 : 401, w->origin,
                  r->err_code == OCW_ERR_FORBIDDEN ? "{\"error\":\"this visitor was removed\"}" : "{\"error\":\"the id_token is not valid\"}", NULL);
        wg_done(ep, conns, c);
        return 1;
    }
    if (!r->author_id) {
        wg_answer(c, w->create ? 500 : 401, w->origin, w->create ? "{\"error\":\"the visitor could not be made\"}"
                                                                 : "{\"error\":\"unknown session\"}", NULL);
        wg_done(ep, conns, c);
        return 1;
    }
    wg_session(w, r);
    /* A name it gave: the operator's webhook asked once whether to vouch for it. */
    if (r->wg_vouch) {
        const ocd_config *cfg = ocd_config_get();
        ocd_webhooks_out *o = __atomic_load_n(&ocd_nl_owh, __ATOMIC_ACQUIRE);
        if (o && cfg->widget.verify_url) ocd_webhooks_out_vouch(o, r->author_id, cfg->widget.verify_url, cfg->widget.verify_secret, r->wg_vouch);
    }
    if (w->route == OCD_WIDGET_R_SESSION) {
        char hex[65], st[160];
        wg_status(r, conns, st, sizeof st);
        if (w->create) ocd_widget_token_hex(w->token, hex);
        if (w->create) snprintf(body, sizeof body, "{\"token\":\"%s\",%s}", hex, st);
        else snprintf(body, sizeof body, "{%s}", st);
        wg_answer(c, w->create ? 201 : 200, w->origin, body, NULL);
        wg_done(ep, conns, c);
        return 1;
    }
    if (w->route == OCD_WIDGET_R_POLL) {
        wg_poll_job(dbw, c->conn_id, w->visitor, w->after);
        return 1;
    }
    /* SEND: the visitor's limit, then the post -- its chat begun first. */
    char key[40];
    snprintf(key, sizeof key, "v:%llu", (unsigned long long)w->visitor);
    if (wg_limited(&g_rl_visitor, OCD_WIDGET_PER_VISITOR, key, c, w->origin)) { wg_done(ep, conns, c); return 1; }
    if (w->email && !w->root) {
        wg_answer(c, 400, w->origin, "{\"error\":\"there is no chat yet\"}", NULL);
        wg_done(ep, conns, c);
        return 1;
    }
    if (!w->ready) {
        wg_answer(c, 503, w->origin, "{\"error\":\"the widget has no channel\"}", NULL);
        wg_done(ep, conns, c);
        return 1;
    }
    if ((w->email ? wg_give_email(dbw, w, w->text) : wg_send_text(dbw, w, &w->text)) != 0) wg_answer(c, 500, w->origin, "{\"error\":\"out of memory\"}", NULL);
    else wg_answer(c, 202, w->origin, "{\"ok\":true}", NULL);
    wg_done(ep, conns, c);
    return 1;
}

/* Polls on thread `root` or on the chat whose own channel is `channel` (or the
 * visitor's, still without one) asked again, and the WebSockets on it read
 * again. */
static void wg_wake(ocd_dbwriter *dbw, uint64_t visitor, uint64_t root, uint64_t channel) {
    for (size_t i = 0; i < g_nlive; i++) {
        wg_req *w = g_live[i];
        if (!((root && w->root == root) || (channel && w->own == channel) || (visitor && w->visitor == visitor))) continue;
        if (visitor && w->visitor == visitor && root && !w->root) w->root = root;   /* its chat begun */
        if (w->waiting) { w->again = 1; continue; }
        w->waiting = 1;
        wg_poll_job(dbw, w->conn_id, w->visitor, w->last);
    }
    for (wg_poll **pp = &g_polls; *pp;) {
        wg_poll *p = *pp;
        if ((root && p->root == root) || (channel && p->own == channel) || (visitor && p->visitor == visitor)) {
            *pp = p->next;
            wg_poll_job(dbw, p->conn_id, p->visitor, p->after);
            free(p);
        } else {
            pp = &p->next;
        }
    }
}

void ocd_nl_widget_refused(conn **conns, uint64_t visitor) {
    static const char NOT_SENT[] = "{\"type\":\"error\",\"error\":\"not sent\"}";
    for (size_t i = 0; i < g_nlive; i++) {
        conn *c = g_live[i]->visitor == visitor ? ocd_nl_find_by_id(conns, g_live[i]->conn_id) : NULL;
        if (c) wg_ws_send(c, NOT_SENT, sizeof NOT_SENT - 1);
    }
}

/* The visitor's first message `*pp`, taken out of the waiting: what waits for
 * its chat, or NULL. */
static wg_first *wg_first_take(uint64_t visitor) {
    for (wg_first **pp = &g_firsts; *pp; pp = &(*pp)->next) {
        wg_first *f = *pp;
        if (f->visitor != visitor) continue;
        *pp = f->next;
        return f;
    }
    return NULL;
}

static void wg_first_free(wg_first *f) {
    if (f) free(f->text);
    free(f);
}

/* Where the chat of `r`'s visitor goes: its opening posted there, the first
 * message to follow; or, opened by another connection meanwhile, the message. */
static void wg_opened(conn **conns, ocd_dbwriter *dbw, const ocd_dbres *r) {
    wg_first *f = wg_first_take(r->author_id);
    if (!f) return;
    f->channel = r->channel_id;
    f->own = r->wg_private ? r->channel_id : 0;
    for (size_t i = 0; i < g_nlive; i++) {
        if (g_live[i]->visitor != f->visitor) continue;
        g_live[i]->channel = f->channel;
        g_live[i]->own = f->own;
        g_live[i]->root = r->message_id;
    }
    if (r->channel_id && r->message_id) {
        wg_post(dbw, f->visitor, f->channel, f->own ? 0 : r->message_id, f->text);
    } else if (r->channel_id && r->body) {
        f->next = g_firsts; g_firsts = f;
        if (wg_post_as(dbw, f->visitor, f->channel, 0, (const char *)r->body, 0) == 0) return;
        f = wg_first_take(r->author_id);
        ocd_nl_widget_refused(conns, r->author_id);
    } else {
        ocd_nl_widget_refused(conns, r->author_id);
    }
    wg_first_free(f);
}

/* The chats the idle pass ended: a visitor still connected is told its session
 * is no more, and begins another if it writes. */
static void wg_gone(int ep, conn **conns, const ocd_dbres *r) {
    for (size_t k = 0; k < r->n_wg_gone; k++)
        for (size_t i = g_nlive; i-- > 0;) {
            if (i >= g_nlive || g_live[i]->visitor != r->wg_gone[k]) continue;
            /* One the site said who it is stays: its next message begins another chat. */
            if (r->wg_kept && r->wg_kept[k]) { g_live[i]->root = g_live[i]->own = 0; continue; }
            conn *c = ocd_nl_find_by_id(conns, g_live[i]->conn_id);
            if (c) wg_ws_close(ep, conns, c, "{\"type\":\"error\",\"error\":\"unknown session\"}");
        }
}

void ocd_nl_widget_after(int ep, conn **conns, ocd_dbwriter *dbw, const ocd_dbres *r) {
    if (!g_firsts && !g_polls && !g_nlive) return;
    if (r->type == OCD_RES_WIDGET_OPENED) {
        wg_opened(conns, dbw, r);
    } else if (r->type == OCD_RES_STORAGE_MAINT) {
        wg_gone(ep, conns, r);
    } else if (r->type == OCD_RES_SEND_OK) {
        /* A visitor's chat begun: its first message follows. */
        wg_first *f = r->duplicate ? NULL : wg_first_take(r->author_id);
        if (f) wg_post(dbw, f->visitor, f->channel, f->own ? 0 : r->message_id, f->text);
        wg_first_free(f);
        wg_wake(dbw, r->author_id, r->message_id, r->channel_id);
    } else if (r->type == OCD_RES_SEND_ERR) {
        wg_first_free(wg_first_take(r->author_id));
        /* Its channel archived, the chat is over: what it writes next begins another. */
        for (size_t i = 0; i < g_nlive; i++)
            if (g_live[i]->visitor == r->author_id && g_live[i]->own && r->err_code == OCW_ERR_CHANNEL_ARCHIVED) g_live[i]->root = g_live[i]->own = 0;
        ocd_nl_widget_refused(conns, r->author_id);
    } else if (r->type == OCD_RES_REPLY_OK && !r->duplicate) {
        /* By its author too: a visitor's first message answers a poll held since
         * before its chat was begun, which knows no thread. */
        wg_wake(dbw, r->author_id, r->parent_id, r->also_channel ? r->channel_id : 0);
    } else if (r->type == OCD_RES_REPLY_ERR) {
        ocd_nl_widget_refused(conns, r->author_id);
    }
}

void ocd_nl_widget_tick(int ep, conn **conns) {
    uint64_t now = ocd_nl_wall_ms();
    for (wg_poll **pp = &g_polls; *pp;) {
        wg_poll *p = *pp;
        conn *c = ocd_nl_find_by_id(conns, p->conn_id);
        if (c && c->wg && now < p->deadline) { pp = &p->next; continue; }
        *pp = p->next;
        if (c && c->wg) {
            wg_answer(c, 200, c->wg->origin, "{\"messages\":[]}", NULL);
            wg_done(ep, conns, c);
        }
        free(p);
    }
}
