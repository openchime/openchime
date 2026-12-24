/* The event loop (netloop.h): apps' slash commands and shortcuts
 * (docs/details/APPS.md §6) -- what a person may use, a run delivered to its
 * app over HTTP or Socket Mode and answered within three seconds or the
 * person told it was not, the trigger_id it carries, and the responses the
 * app makes in its answer or at its response_url. */

#include "ocd/netloop.priv.h"
#include "ocd/appsocket.h"
#include "ocd/webhooks_out.h"
#include "oct/blocks.h"

/* A run on its way: who ran it, where, and what answers it. */
typedef struct {
    uint64_t tag, install, response, user, channel, parent, bot, view;
    uint64_t conn;               /* options: the connection that asked (`response` its number) */
    uint8_t  on;                 /* OCW_APP_RUN_* or OCD_APP_ON_* */
    char     app_name[96];
} pending_run;

#define RUNS_MAX 256
static __thread pending_run g_runs[RUNS_MAX];
static __thread size_t      g_nruns;
static __thread uint64_t    g_run_tag;

/* trigger_ids: good once, for OCD_APP_TRIGGER_MS, to the app they were made
 * for; remembered a while after, used or not, so a late or second use is told
 * which it was (exchanged_trigger_id, expired_trigger_id). */
typedef struct { char id[48]; uint64_t install, bot, user, until; uint8_t used; } trigger;
#define TRIGGERS_MAX 256
#define TRIGGER_REMEMBER_MS (10u * 60u * 1000u)
static __thread trigger g_triggers[TRIGGERS_MAX];

static void trigger_mint(uint64_t install, uint64_t user, char out[48]) {
    uint64_t now = ocd_nl_wall_ms();
    uint8_t r[8];
    char hex[17] = "0000000000000000";
    if (ocd_rand_bytes(r, sizeof r) == 0)
        for (int i = 0; i < 8; i++) snprintf(hex + 2 * i, 3, "%02x", r[i]);
    snprintf(out, 48, "%llu.%llu.%s", (unsigned long long)now, (unsigned long long)install, hex);
    int k = 0;
    for (int i = 0; i < TRIGGERS_MAX; i++) {
        if (g_triggers[i].until + TRIGGER_REMEMBER_MS <= now) { k = i; break; }
        if (g_triggers[i].until < g_triggers[k].until) k = i;
    }
    memset(&g_triggers[k], 0, sizeof g_triggers[k]);
    snprintf(g_triggers[k].id, sizeof g_triggers[k].id, "%s", out);
    g_triggers[k].install = install;
    g_triggers[k].user = user;
    g_triggers[k].until = now + OCD_APP_TRIGGER_MS;
}

int ocd_nl_trigger_take(const char *id, uint64_t bot, uint64_t *user) {
    uint64_t now = ocd_nl_wall_ms();
    for (int i = 0; id && i < TRIGGERS_MAX; i++) {
        trigger *t = &g_triggers[i];
        if (!t->id[0] || strcmp(t->id, id) != 0) continue;
        /* Another app's is not this one's to know of, or to spend. */
        if (!t->bot || t->bot != bot) return OCD_NL_TRIGGER_INVALID;
        if (t->used) return OCD_NL_TRIGGER_EXCHANGED;
        t->used = 1;                                 /* once, good or not */
        if (t->until <= now) return OCD_NL_TRIGGER_EXPIRED;
        if (user) *user = t->user;
        return 0;
    }
    return OCD_NL_TRIGGER_INVALID;
}

/* A message only `user` sees, in `channel`, from `from` (0: OpenChime). */
static void tell(int ep, conn **conns, uint64_t user, uint64_t channel, uint64_t parent, uint64_t from, const char *text) {
    ocd_dbres r;
    memset(&r, 0, sizeof r);
    uint64_t eid = 0;
    (void)ocd_rand_bytes(&eid, sizeof eid);
    r.message_id = eid >> 12;
    r.user_id = user;
    r.channel_id = channel;
    r.parent_id = parent;
    r.author_id = from;
    r.server_time = ocd_nl_wall_ms();
    r.body = (uint8_t *)text;
    r.body_len = strlen(text);
    ocd_nl_result_ephemeral(ep, conns, &r);
}

/* What went wrong with a view's interaction, said on the view. */
static void view_told(int ep, conn **conns, const pending_run *p, const char *why) {
    char errs[300];
    size_t n = 0;
    errs[n++] = '{'; errs[n++] = '"'; errs[n++] = '"'; errs[n++] = ':'; errs[n++] = '"';
    for (const char *q = why; *q && n + 4 < sizeof errs; q++) {
        if (*q == '"' || *q == '\\') errs[n++] = '\\';
        errs[n++] = *q;
    }
    errs[n++] = '"'; errs[n++] = '}'; errs[n] = '\0';
    ocd_dbres v;
    memset(&v, 0, sizeof v);
    v.app_on = OCW_APP_VIEW_ERRORS;
    v.user_id = p->user;
    v.message_id = p->view;
    v.app_install_id = p->install;
    v.app_bot_id = p->bot;
    v.app_name = (char *)p->app_name;
    v.app_form = errs;
    ocd_nl_result_app_view(ep, conns, &v);
}

static pending_run *run_find(uint64_t tag) {
    for (size_t i = 0; i < g_nruns; i++)
        if (g_runs[i].tag == tag) return &g_runs[i];
    return NULL;
}

static void run_drop(pending_run *p) { *p = g_runs[--g_nruns]; }

int ocd_nl_frame_app_commands(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns;
    ocd_job *j = NULL;
    if (hdr.msg_type == OCW_MSG_APP_COMMANDS_GET) {
        ocw_app_commands_get m;
        if (ocw_decode_app_commands_get(&p, &m) != OCW_OK) return -1;
        if ((j = ocd_job_new(OCD_JOB_APP_COMMANDS_LIST, c->conn_id))) { j->user_id = c->user_id; j->channel_id = m.channel_id; }
    } else if (hdr.msg_type == OCW_MSG_APP_RUN) {
        ocw_app_run m;
        if (ocw_decode_app_run(&p, &m) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_APP_RUN, c->conn_id))) return -1;
        j->user_id = c->user_id;
        j->channel_id = m.channel_id;
        j->parent_id = m.thread_root;
        j->message_id = m.message_id;
        j->app_install_id = m.install_id;
        j->app_on = m.kind;
        j->app_text = strndup((const char *)m.text.ptr, m.text.len);
        /* Where the app answers: the workspace's address, or this one's as
         * the client reached it. */
        const char *host = ocd_nl_workspace_address_now(ocd_config_get());
        char base[300];
        snprintf(base, sizeof base, "https://%s", host && host[0] ? host : c->ws_host[0] ? c->ws_host : "localhost");
        j->wa_base = strdup(base);
        /* Its trigger_id names the app once the writer has found it; until
         * then it is made for none, and the writer's answer binds it. */
        trigger_mint(0, c->user_id, j->app_trigger);
    } else if (hdr.msg_type == OCW_MSG_APP_ACTION) {
        ocw_app_action m;
        if (ocw_decode_app_action(&p, &m) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_APP_ACTION, c->conn_id))) return -1;
        j->user_id = c->user_id;
        j->app_surface = m.surface;
        j->channel_id = m.channel_id;
        j->message_id = m.surface == OCW_APP_SURFACE_VIEW ? m.view_id : m.message_id;
        j->app_block = m.block;
        j->app_el = m.el;
        j->app_text = strndup((const char *)m.value.ptr, m.value.len);
        const char *host = ocd_nl_workspace_address_now(ocd_config_get());
        char base[300];
        snprintf(base, sizeof base, "https://%s", host && host[0] ? host : c->ws_host[0] ? c->ws_host : "localhost");
        j->wa_base = strdup(base);
        trigger_mint(0, c->user_id, j->app_trigger);
    } else if (hdr.msg_type == OCW_MSG_APP_OPTIONS_GET) {
        ocw_app_options_get m;
        if (ocw_decode_app_options_get(&p, &m) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_APP_OPTIONS, c->conn_id))) return -1;
        j->user_id = c->user_id;
        j->app_request = m.request;
        j->app_surface = m.surface;
        j->channel_id = m.channel_id;
        j->message_id = m.surface == OCW_APP_SURFACE_VIEW ? m.view_id : m.message_id;
        j->app_block = m.block;
        j->app_el = m.el;
        j->app_text = strndup((const char *)m.query.ptr, m.query.len);
    } else if (hdr.msg_type == OCW_MSG_APP_VIEW_SUBMIT) {
        ocw_app_view_submit m;
        if (ocw_decode_app_view_submit(&p, &m) != OCW_OK) return -1;
        if (!(j = ocd_job_new(OCD_JOB_APP_VIEW_SUBMIT, c->conn_id))) return -1;
        j->user_id = c->user_id;
        j->message_id = m.view_id;
        j->app_on = m.closed;
        j->app_text = strndup((const char *)m.values.ptr, m.values.len);
        trigger_mint(0, c->user_id, j->app_trigger);
    } else if (hdr.msg_type == OCW_MSG_APP_HOME_GET) {
        ocw_app_home_get m;
        if (ocw_decode_app_home_get(&p, &m) != OCW_OK) return -1;
        if ((j = ocd_job_new(OCD_JOB_APP_HOME, c->conn_id))) { j->user_id = c->user_id; j->target_user_id = m.bot_user_id; }
    } else return -1;
    if (!j) return -1;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

/* A view to show or change: to the person's every connection, or (the Home
 * tab they asked for) to the one that asked. */
void ocd_nl_result_app_view(int ep, conn **conns, const ocd_dbres *r) {
    ocw_app_view m = { r->app_on, r->message_id, r->app_install_id, r->app_bot_id, ocw_slice_str(r->app_name ? r->app_name : ""),
                       ocw_slice_str(r->app_json ? r->app_json : ""), ocw_slice_str(r->app_form ? r->app_form : "") };
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_app_view(&w, OCW_PROTOCOL_VERSION, &m) != OCW_OK) return;
    conn *c = r->conn_id && r->app_on == OCW_APP_VIEW_HOME ? ocd_nl_find_by_id(conns, r->conn_id) : NULL;
    if (c && c->user_id == r->user_id) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
    else ocd_nl_send_to_user(ep, conns, r->user_id, 0, ocd_nl_enc, w.len);
}

void ocd_nl_result_app_commands(int ep, conn **conns, ocd_dbres *r) {
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_app_command_entry e[OCW_APP_COMMANDS_MAX];
    size_t n = r->n_app_cmds > OCW_APP_COMMANDS_MAX ? OCW_APP_COMMANDS_MAX : r->n_app_cmds;
    for (size_t i = 0; i < n; i++) {
        const ocd_app_cmd_row *a = &r->app_cmds[i];
        e[i] = (ocw_app_command_entry){ a->install_id, a->bot_user_id, a->kind, a->alias, a->channel_scoped,
                                        ocw_slice_str(a->app_key), ocw_slice_str(a->app_name), ocw_slice_str(a->name),
                                        ocw_slice_str(a->callback_id), ocw_slice_str(a->description), ocw_slice_str(a->usage_hint) };
    }
    ocw_app_commands m = { r->channel_id, (uint16_t)n, e };
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_app_commands(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

/* The trigger the run carries, bound to the app the writer found. */
static void trigger_bind(const char *json, uint64_t install, uint64_t bot) {
    const char *p = json ? strstr(json, "\"trigger_id\":\"") : NULL;
    if (!p) return;
    p += 14;
    size_t n = strcspn(p, "\"");
    for (int i = 0; i < TRIGGERS_MAX; i++)
        if (g_triggers[i].id[0] && strlen(g_triggers[i].id) == n && memcmp(g_triggers[i].id, p, n) == 0) {
            g_triggers[i].install = install;
            g_triggers[i].bot = bot;
        }
}

void ocd_nl_app_options_send(int ep, conn **conns, uint64_t conn_id, uint32_t request, const char *options, const char *why) {
    conn *c = ocd_nl_find_by_id(conns, conn_id);
    if (!c) return;
    ocw_app_options m = { request, ocw_slice_str(options ? options : ""), ocw_slice_str(why ? why : "") };
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_app_options(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_app_run(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    trigger_bind(r->app_json, r->app_install_id, r->app_bot_id);
    if (r->app_on == OCD_APP_ON_CLOSED) {
        /* The modal goes at once (its op in app_can_post); the app is told,
         * and nothing it answers changes anything. */
        ocd_dbres v;
        memset(&v, 0, sizeof v);
        v.app_on = r->app_can_post;
        v.user_id = r->user_id;
        v.message_id = r->message_id;
        v.app_install_id = r->app_install_id;
        v.app_bot_id = r->app_bot_id;
        v.app_name = r->app_name;
        ocd_nl_result_app_view(ep, conns, &v);
        ocd_webhooks_out *o = __atomic_load_n(&ocd_nl_owh, __ATOMIC_ACQUIRE);
        if (r->app_inws) (void)ocd_nl_apprt_run(ep, conns, dbw, 0, r->app_install_id, "interactive", r->app_json);
        else if (r->app_socket) (void)ocd_nl_appsock_run(ep, conns, r->app_install_id, 0, "interactive", r->app_json, 0);
        else if (o && r->app_redirect && r->app_signing_secret && r->app_form)
            ocd_webhooks_out_run(o, 0, r->app_redirect, r->app_signing_secret, r->app_form);
        return;
    }
    if (g_nruns == RUNS_MAX) {
        if (r->app_on == OCD_APP_ON_OPTIONS)
            ocd_nl_app_options_send(ep, conns, r->conn_id, (uint32_t)r->app_response_id, NULL, "Too many apps are being asked at once: try again.");
        else tell(ep, conns, r->user_id, r->channel_id, r->parent_id, r->app_bot_id, "Too many apps are being asked at once: try again.");
        return;
    }
    pending_run *p = &g_runs[g_nruns];
    memset(p, 0, sizeof *p);
    p->tag = ++g_run_tag;
    p->install = r->app_install_id;
    p->response = r->app_response_id;
    p->user = r->user_id;
    p->channel = r->channel_id;
    p->parent = r->parent_id;
    p->bot = r->app_bot_id;
    p->on = r->app_on;
    p->conn = r->app_on == OCD_APP_ON_OPTIONS ? r->conn_id : 0;
    p->view = r->app_on == OCD_APP_ON_ACTION || r->app_on == OCD_APP_ON_SUBMIT ? r->message_id : 0;
    if (r->app_on == OCD_APP_ON_ACTION && r->channel_id) p->view = 0;      /* a message's */
    snprintf(p->app_name, sizeof p->app_name, "%s", r->app_name ? r->app_name : "The app");
    char why[160];
    if (r->app_inws) {
        /* An in-workspace app: handed it as Socket Mode carries it, in its runtime. */
        if (ocd_nl_apprt_run(ep, conns, dbw, p->tag, r->app_install_id, r->app_on == OCW_APP_RUN_COMMAND ? "slash_commands" : "interactive",
                             r->app_json) == 0) { g_nruns++; return; }
        snprintf(why, sizeof why, "%s could not be reached.", p->app_name);
    } else if (r->app_socket) {
        if (ocd_nl_appsock_run(ep, conns, r->app_install_id, p->tag, r->app_on == OCW_APP_RUN_COMMAND ? "slash_commands" : "interactive",
                               r->app_json, r->app_on == OCW_APP_RUN_COMMAND || r->app_on == OCD_APP_ON_SUBMIT ||
                               r->app_on == OCD_APP_ON_OPTIONS) == 0) { g_nruns++; return; }
        snprintf(why, sizeof why, "%s is not connected.", p->app_name);
    } else {
        ocd_webhooks_out *o = __atomic_load_n(&ocd_nl_owh, __ATOMIC_ACQUIRE);
        if (o && r->app_redirect && r->app_signing_secret && r->app_form) {
            ocd_webhooks_out_run(o, p->tag, r->app_redirect, r->app_signing_secret, r->app_form);
            g_nruns++;
            return;
        }
        snprintf(why, sizeof why, "%s could not be reached.", p->app_name);
    }
    if (p->on == OCD_APP_ON_OPTIONS) ocd_nl_app_options_send(ep, conns, p->conn, (uint32_t)p->response, NULL, why);
    else if (p->view) view_told(ep, conns, p, why);
    else tell(ep, conns, p->user, p->channel, p->parent, p->bot, why);
}

void ocd_nl_app_run_answered(int ep, conn **conns, ocd_dbwriter *dbw, uint64_t tag, int ok, const char *reason, char *body) {
    pending_run *p = run_find(tag);
    if (!p) { free(body); return; }
    if (!ok) {
        char why[160];
        const char *rs = reason ? reason : "";
        snprintf(why, sizeof why, strcmp(rs, "timeout") == 0 || strcmp(rs, "http_timeout") == 0 ? "%s did not answer in time."
                                : strcmp(rs, "http_error") == 0 ? "%s answered with an error." : "%s could not be reached.",
                 p->app_name);
        if (p->on == OCD_APP_ON_OPTIONS) ocd_nl_app_options_send(ep, conns, p->conn, (uint32_t)p->response, NULL, why);
        else if (p->view) view_told(ep, conns, p, why);
        else tell(ep, conns, p->user, p->channel, p->parent, p->bot, why);
        run_drop(p);
        free(body);
        return;
    }
    if (p->on == OCD_APP_ON_OPTIONS) {
        /* Its acknowledgement is the options: checked as a client reads them,
         * then passed on as the app wrote them. */
        oct_bk_el opts;
        char err[200], why[200];
        size_t n = body ? strlen(body) : 0;
        if (!n) ocd_nl_app_options_send(ep, conns, p->conn, (uint32_t)p->response, "{\"options\":[]}", NULL);   /* a bare ack: none */
        else if (oct_blocks_options_parse(body, n, 1, &opts, err, sizeof err) == 0) {
            oct_blocks_el_free(&opts);
            ocd_nl_app_options_send(ep, conns, p->conn, (uint32_t)p->response, body, NULL);
        } else {
            snprintf(why, sizeof why, "%s sent options that cannot be shown.", p->app_name);
            ocd_nl_app_options_send(ep, conns, p->conn, (uint32_t)p->response, NULL, why);
        }
        free(body);
        run_drop(p);
        return;
    }
    if (p->on == OCD_APP_ON_SUBMIT) {
        /* What the acknowledgement asks of the modal: the writer's to do. */
        ocd_job *j = ocd_job_new(OCD_JOB_APP_VIEW_ANSWER, 0);
        if (j) {
            j->user_id = p->user;
            j->message_id = p->view;
            j->app_pkg = (uint8_t *)body;
            j->app_pkg_len = body ? strlen(body) : 0;
            body = NULL;
            ocd_dbwriter_submit(dbw, j);
        }
        free(body);
        run_drop(p);
        return;
    }
    if (p->on == OCD_APP_ON_ACTION) {   /* an action's acknowledgement says nothing */
        free(body);
        run_drop(p);
        return;
    }
    /* Its answer, when it is a message, is the run's first response. */
    size_t n = body ? strlen(body) : 0;
    while (n && (body[n - 1] == '\n' || body[n - 1] == ' ' || body[n - 1] == '\r')) n--;
    if (n && body[0] == '{') {
        ocd_job *j = ocd_job_new(OCD_JOB_APP_RESPOND, 0);
        if (j) {
            j->app_pending_id = p->response;
            j->app_pkg = (uint8_t *)body;
            j->app_pkg_len = n;
            body = NULL;
            ocd_dbwriter_submit(dbw, j);
        }
    }
    free(body);
    run_drop(p);
}

/* A response to show: posted as the app's bot where it may, else to the
 * person alone; checked as any post of the API's is. */
void ocd_nl_result_app_respond(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    conn *hc = r->conn_id && !ocd_nl_apprt_is_call(r->conn_id) ? ocd_nl_find_by_id(conns, r->conn_id) : NULL;
    if (r->conn_id && ocd_nl_apprt_is_call(r->conn_id))   /* an in-workspace app's respond() */
        ocd_nl_apprt_answer(r->conn_id, r->wa_body ? r->wa_body : "{\"ok\":true}", r->wa_body ? r->wa_len : 11);
    if (hc) {
        ocd_nl_http_reply(hc, r->wa_status ? r->wa_status : 200, "application/json", r->wa_body, r->wa_len);
        ocd_nl_flush_out(hc);
        ocd_nl_conn_close(ep, conns, hc->fd);
    }
    if ((!r->app_json && !r->blocks && r->app_on != 2) || !r->app_bot_id) return;
    ocd_mcp_buf b = { 0 };
    ocd_mcp_putf(&b, "{\"channel\":\"%s%llu\",\"user\":\"U%llu\"", r->app_code ? r->app_code : "C",
                 (unsigned long long)r->channel_id, (unsigned long long)r->user_id);
    if (r->app_on) {                                     /* the original, replaced or deleted */
        char ts[OCD_WEBAPI_TS_MAX];
        ocd_webapi_ts(ts, r->server_time, r->message_id);
        ocd_mcp_putf(&b, ",\"ts\":\"%s\"", ts);
    }
    if (r->app_json) {
        ocd_mcp_put(&b, ",\"text\":");
        ocd_mcp_put_str(&b, r->app_json, strlen(r->app_json));
    }
    if (r->blocks) {                                     /* as their JSON: an argument's array */
        ocd_mcp_put(&b, ",\"blocks\":");
        ocd_mcp_put(&b, r->blocks);
    } else if (r->app_on == 1) ocd_mcp_put(&b, ",\"blocks\":[]");   /* replaced whole: its blocks go too */
    if (r->app_redirect) {
        ocd_mcp_put(&b, ",\"thread_ts\":");
        ocd_mcp_put_str(&b, r->app_redirect, strlen(r->app_redirect));
    }
    ocd_mcp_put(&b, "}");
    ocd_webapi_args *args = calloc(1, sizeof *args);
    ocd_job *j = b.p && !b.failed && args ? ocd_job_new(OCD_JOB_WEBAPI_WRITE, 0) : NULL;
    if (!j || ocd_webapi_args_read(NULL, 0, b.p, b.len, 1, 0, args) != 0) {
        if (args) { ocd_webapi_args_free(args); free(args); }
        ocd_job_free(j);
        ocd_mcp_buf_free(&b);
        return;
    }
    ocd_mcp_buf_free(&b);
    j->wa_args = args;
    j->wa_method = (uint16_t)(r->app_on == 1 ? OCD_WA_CHAT_UPDATE : r->app_on == 2 ? OCD_WA_CHAT_DELETE
                              : r->app_can_post ? OCD_WA_CHAT_POST : OCD_WA_CHAT_EPHEMERAL);
    j->user_id = r->app_bot_id;
    j->wa_bot = 1;
    j->wa_respond = r->user_id;
    j->wa_scopes = strdup("chat:write chat:write.public");
    j->channel_id = r->channel_id;
    if (r->app_on == 2) { ocd_dbwriter_submit(dbw, j); return; }
    if (r->app_json && ocd_job_set_body(j, r->app_json, strlen(r->app_json)) != 0) { ocd_job_free(j); return; }
    ocd_nl_submit_content(ep, conns, dbw, j, r->app_on == 1 ? "edit" : "send", 0);
}

/* POST /apps/response/<token>: an app's response, JSON. */
int ocd_nl_on_app_response(conn *c, const ocd_http_req *req, ocd_dbwriter *dbw) {
    static const char PFX[] = OCD_APP_RESPONSE_PREFIX;
    size_t tl = req->path_len - (sizeof PFX - 1);
    const char *tok = req->path + sizeof PFX - 1;
    if (req->method_len != 4 || memcmp(req->method, "POST", 4) != 0 || tl == 0 || tl > 64 || memchr(tok, '?', tl)) {
        static const char NF[] = "{\"ok\":false,\"error\":\"expired_url\"}";
        ocd_nl_http_reply(c, 404, "application/json", NF, sizeof NF - 1);
        return -1;
    }
    ocd_job *j = ocd_job_new(OCD_JOB_APP_RESPOND, c->conn_id);
    if (!j) return -1;
    j->app_text = strndup(tok, tl);
    j->app_pkg = req->body_len ? malloc(req->body_len) : NULL;
    if (j->app_pkg) memcpy(j->app_pkg, req->body, req->body_len);
    j->app_pkg_len = j->app_pkg ? req->body_len : 0;
    ocd_dbwriter_submit(dbw, j);
    c->http_pending = 1;
    return 0;
}
