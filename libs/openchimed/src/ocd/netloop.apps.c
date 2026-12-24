/* The event loop (netloop.h): apps (docs/details/APPS.md §9) -- a package
 * uploaded in pieces, the installs and uploads listed, an upload approved or
 * declined, an install ended, the delegate keys. The writer checks who asks;
 * an install's secrets go to the connection that approved it, once. */

#include "ocd/netloop.priv.h"
#include "ocd/apppkg.h"

/* A package arriving: its pieces in order, into one buffer. */
struct app_up { uint8_t *buf; uint32_t total, have; };

/* Every connection's half-arrived packages together are held to this: a
 * piece that would pass it is refused, and that upload dropped. */
#define APP_UP_BUDGET (64u << 20)
static size_t g_app_up_held;

void ocd_nl_app_up_free(conn *c) {
    if (!c || !c->app_up) return;
    g_app_up_held -= c->app_up->total;
    free(c->app_up->buf);
    free(c->app_up);
    c->app_up = NULL;
}

static void refuse(int ep, conn **conns, conn *c, const char *why) {
    ocw_wbuf w;
    ocw_app_refused m = { ocw_slice_str(why) };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_app_refused(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

/* A piece: the first (offset 0) begins an upload, dropping any before it; the
 * rest follow on from what arrived; the last hands the whole to the writer. */
static int upload_piece(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const ocw_app_upload *m) {
    if (m->offset == 0) {
        ocd_nl_app_up_free(c);
        if (m->total == 0) { refuse(ep, conns, c, "the package is empty"); return FRAME_NEXT; }
        if (g_app_up_held + m->total > APP_UP_BUDGET) { refuse(ep, conns, c, "the server is taking other uploads: try again shortly"); return FRAME_NEXT; }
        struct app_up *u = calloc(1, sizeof *u);
        if (!u || !(u->buf = malloc(m->total))) { free(u); refuse(ep, conns, c, "the server could not take the package"); return FRAME_NEXT; }
        u->total = m->total;
        g_app_up_held += u->total;
        c->app_up = u;
    }
    struct app_up *u = c->app_up;
    if (!u || m->total != u->total || m->offset != u->have) {
        ocd_nl_app_up_free(c);
        refuse(ep, conns, c, "the package arrived out of order: upload it again");
        return FRAME_NEXT;
    }
    memcpy(u->buf + u->have, m->data.ptr, m->data.len);
    u->have += (uint32_t)m->data.len;
    if (u->have < u->total) return FRAME_NEXT;
    ocd_job *j = ocd_job_new(OCD_JOB_APP_UPLOAD, c->conn_id);
    if (!j) { ocd_nl_app_up_free(c); return -1; }
    j->user_id = c->user_id;
    j->app_pkg = u->buf;
    j->app_pkg_len = u->total;
    u->buf = NULL;
    ocd_nl_app_up_free(c);
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_app(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, ocw_header hdr, ocw_rbuf p) {
    ocd_job *j = NULL;
    switch (hdr.msg_type) {
    case OCW_MSG_APP_UPLOAD: {
        ocw_app_upload m;
        if (ocw_decode_app_upload(&p, &m) != OCW_OK) return -1;
        return upload_piece(ep, conns, c, dbw, &m);
    }
    case OCW_MSG_LIST_APPS:
        if (p.len != 0) return -1;
        j = ocd_job_new(OCD_JOB_APP_LIST, c->conn_id);
        break;
    case OCW_MSG_DECIDE_APP: {
        ocw_decide_app m;
        if (ocw_decode_decide_app(&p, &m) != OCW_OK) return -1;
        if ((j = ocd_job_new(m.approve ? OCD_JOB_APP_APPROVE : OCD_JOB_APP_DECLINE, c->conn_id))) j->app_pending_id = m.pending_id;
        break;
    }
    case OCW_MSG_UNINSTALL_APP: {
        ocw_uninstall_app m;
        if (ocw_decode_uninstall_app(&p, &m) != OCW_OK) return -1;
        if ((j = ocd_job_new(OCD_JOB_APP_UNINSTALL, c->conn_id))) j->app_install_id = m.install_id;
        break;
    }
    case OCW_MSG_SET_APP_RUNTIME: {
        ocw_set_app_runtime m;
        if (ocw_decode_set_app_runtime(&p, &m) != OCW_OK) return -1;
        if ((j = ocd_job_new(OCD_JOB_APP_RUNTIME, c->conn_id))) { j->app_install_id = m.install_id; j->app_on = m.on; }
        break;
    }
    case OCW_MSG_APP_DELEGATE: {
        ocw_app_delegate m;
        if (ocw_decode_app_delegate(&p, &m) != OCW_OK) return -1;
        int t = m.op == OCW_APP_DELEGATE_ADD ? OCD_JOB_APP_DELEGATE_ADD
              : m.op == OCW_APP_DELEGATE_REMOVE ? OCD_JOB_APP_DELEGATE_REMOVE : OCD_JOB_APP_DELEGATE_LIST;
        if ((j = ocd_job_new(t, c->conn_id)) && m.op != OCW_APP_DELEGATE_LIST) j->app_text = ocd_nl_slice_dup(m.text);
        break;
    }
    case OCW_MSG_APP_CODE: {
        ocw_app_code m;
        if (ocw_decode_app_code(&p, &m) != OCW_OK || m.code.len > 32) return -1;
        if ((j = ocd_job_new(m.op == OCW_APP_CODE_FIND ? OCD_JOB_APP_CODE_FIND : OCD_JOB_APP_CODE_DECIDE, c->conn_id))) {
            j->app_text = ocd_nl_slice_dup(m.code);
            j->app_on = m.op == OCW_APP_CODE_APPROVE;
        }
        break;
    }
    case OCW_MSG_SET_APP_SECRET: {
        ocw_set_app_secret m;
        if (ocw_decode_set_app_secret(&p, &m) != OCW_OK) return -1;
        if ((j = ocd_job_new(OCD_JOB_APP_SECRET_SET, c->conn_id))) {
            j->app_install_id = m.install_id;
            j->app_text = ocd_nl_slice_dup(m.name);
            if (m.value.len && (j->app_pkg = malloc(m.value.len))) {
                memcpy(j->app_pkg, m.value.ptr, m.value.len);
                j->app_pkg_len = m.value.len;
            }
            if (!j->app_text || (m.value.len && !j->app_pkg)) { ocd_job_free(j); j = NULL; }
        }
        break;
    }
    case OCW_MSG_ROTATE_APP_CLIENT_SECRET: {
        ocw_rotate_app_client_secret m;
        if (ocw_decode_rotate_app_client_secret(&p, &m) != OCW_OK) return -1;
        if ((j = ocd_job_new(OCD_JOB_APP_CLIENT_SECRET_ROTATE, c->conn_id))) j->app_install_id = m.install_id;
        break;
    }
    case OCW_MSG_ROTATE_APP_HOOK: {
        ocw_rotate_app_hook m;
        if (ocw_decode_rotate_app_hook(&p, &m) != OCW_OK) return -1;
        if ((j = ocd_job_new(OCD_JOB_APP_HOOK_ROTATE, c->conn_id))) {
            const char *host = ocd_nl_workspace_address_now(ocd_config_get());
            char base[300];
            snprintf(base, sizeof base, "https://%s", host && host[0] ? host : c->ws_host[0] ? c->ws_host : "localhost");
            j->app_install_id = m.install_id;
            j->wa_base = strdup(base);
        }
        break;
    }
    case OCW_MSG_APP_LINKS_GET: {
        ocw_app_links_get m;
        if (ocw_decode_app_links_get(&p, &m) != OCW_OK) return -1;
        if ((j = ocd_job_new(OCD_JOB_APP_LINKS, c->conn_id))) j->app_on = m.all;
        break;
    }
    case OCW_MSG_APP_GRANTS_GET:
        if (ocw_decode_app_grants_get(&p) != OCW_OK) return -1;
        j = ocd_job_new(OCD_JOB_APP_GRANTS, c->conn_id);
        break;
    case OCW_MSG_APP_GRANT_REVOKE: {
        ocw_app_grant_revoke m;
        if (ocw_decode_app_grant_revoke(&p, &m) != OCW_OK) return -1;
        if ((j = ocd_job_new(OCD_JOB_APP_GRANT_REVOKE, c->conn_id))) j->app_install_id = m.install_id;
        break;
    }
    case OCW_MSG_APP_LINK_REVOKE: {
        ocw_app_link_revoke m;
        if (ocw_decode_app_link_revoke(&p, &m) != OCW_OK) return -1;
        if ((j = ocd_job_new(OCD_JOB_APP_LINK_REVOKE, c->conn_id))) {
            j->app_install_id = m.install_id;
            j->target_user_id = m.user_id;
            j->app_text = ocd_nl_slice_dup(m.provider);
            j->app_on = m.user_id && m.user_id != c->user_id;   /* an admin's: everyone's list back */
        }
        break;
    }
    default:
        return -1;   /* a server's frame, from a client */
    }
    if (!j) return -1;
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

static void send_frame(int ep, conn **conns, conn *c, ocw_result rc, ocw_wbuf *w) {
    if (rc == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w->len);
}

void ocd_nl_result_apps(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (c && r->type == OCD_RES_APP_ERR) {
        if (r->err_code == OCW_ERR_APP_REFUSED) refuse(ep, conns, c, r->app_err ? r->app_err : "");
        else {
            ocw_error e = { r->err_code, 0, { NULL, 0 }, ocw_slice_str(r->app_err ? r->app_err : "") };
            ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
            send_frame(ep, conns, c, ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e), &w);
        }
        return;
    }
    if (c && r->type == OCD_RES_APP_DELEGATES) {
        ocw_app_delegate_entry e[OCW_APP_DELEGATES_MAX];
        size_t n = r->n_app_delegates > OCW_APP_DELEGATES_MAX ? OCW_APP_DELEGATES_MAX : r->n_app_delegates;
        for (size_t i = 0; i < n; i++)
            e[i] = (ocw_app_delegate_entry){ ocw_slice_str(r->app_delegates[i].fingerprint), r->app_delegates[i].added_ms,
                                             (uint8_t)r->app_delegates[i].trusted };
        ocw_app_delegates m = { (uint16_t)n, e };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        send_frame(ep, conns, c, ocw_encode_app_delegates(&w, OCW_PROTOCOL_VERSION, &m), &w);
        return;
    }
    if (c && r->type == OCD_RES_APP_CODE && r->n_apps == 1) {
        const ocd_app_row *a = &r->apps[0];
        ocw_app_code_info m = { ocw_slice_str(r->app_code ? r->app_code : ""), ocw_slice_str(r->app_redirect ? r->app_redirect : ""),
                                { a->id, a->pending, 0, 0, ocw_slice_str(a->app_key), ocw_slice_str(a->name),
                                  ocw_slice_str(a->version), ocw_slice_str(""), ocw_slice_str(a->manifest),
                                  ocw_slice_str(a->signer ? a->signer : ""), 0, 0, 0, 0, ocw_slice_str(""), 0 },
                                ocw_slice_str(r->app_user_scope ? r->app_user_scope : "") };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        send_frame(ep, conns, c, ocw_encode_app_code_info(&w, OCW_PROTOCOL_VERSION, &m), &w);
        return;
    }
    if (c && r->type == OCD_RES_APP_HOOK) {
        /* Shown once, to who made it; only its hash is kept. */
        ocw_app_hook m = { r->app_install_id, ocw_slice_str(r->app_redirect ? r->app_redirect : "") };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        send_frame(ep, conns, c, ocw_encode_app_hook(&w, OCW_PROTOCOL_VERSION, &m), &w);
        ocx_e2e_wipe(ocd_nl_enc, w.len);
        return;
    }
    if (r->type == OCD_RES_APP_GRANTS) {
        /* To every connection of the person's, so a revocation on one device
         * shows on the others. */
        static ocw_app_grant_entry e[OCW_APP_GRANTS_MAX];
        size_t n = r->n_app_grants > OCW_APP_GRANTS_MAX ? OCW_APP_GRANTS_MAX : r->n_app_grants;
        for (size_t i = 0; i < n; i++) {
            const ocd_app_grant_row *g = &r->app_grants[i];
            e[i] = (ocw_app_grant_entry){ g->install_id, g->granted_ms, g->used_ms, ocw_slice_str(g->app_name),
                                          ocw_slice_str(g->scopes) };
        }
        ocw_app_grants m = { (uint16_t)n, e };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (r->user_id && ocw_encode_app_grants(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK)
            ocd_nl_send_to_user(ep, conns, r->user_id, 0, ocd_nl_enc, w.len);
        return;
    }
    if (c && r->type == OCD_RES_APP_LINKS) {
        static ocw_app_link_entry e[OCW_APP_LINKS_MAX];
        size_t n = r->n_app_links > OCW_APP_LINKS_MAX ? OCW_APP_LINKS_MAX : r->n_app_links;
        for (size_t i = 0; i < n; i++) {
            const ocd_app_link_row *l = &r->app_links[i];
            e[i] = (ocw_app_link_entry){ l->install_id, l->user_id, l->at_ms, ocw_slice_str(l->provider), ocw_slice_str(l->app_name),
                                         ocw_slice_str(l->user_name) };
        }
        ocw_app_links m = { r->app_on, (uint16_t)n, e };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        send_frame(ep, conns, c, ocw_encode_app_links(&w, OCW_PROTOCOL_VERSION, &m), &w);
        return;
    }
    if (r->type != OCD_RES_APPS) return;
    if (c && (r->app_bot_token || r->app_level_token || r->app_signing_secret || r->app_client_secret)) {
        ocw_app_secrets s = { r->app_install_id, ocw_slice_str(r->app_bot_token ? r->app_bot_token : ""),
                              ocw_slice_str(r->app_level_token ? r->app_level_token : ""),
                              ocw_slice_str(r->app_signing_secret ? r->app_signing_secret : ""),
                              ocw_slice_str(r->app_client_secret ? r->app_client_secret : "") };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        send_frame(ep, conns, c, ocw_encode_app_secrets(&w, OCW_PROTOCOL_VERSION, &s), &w);
        ocx_e2e_wipe(ocd_nl_enc, w.len);   /* not left in the encode buffer */
    }
    if (c) {
        for (size_t i = 0; i < r->n_apps; i++) {
            const ocd_app_row *a = &r->apps[i];
            ocw_app_info m = { a->id, a->pending, a->update, a->runtime_on, ocw_slice_str(a->app_key), ocw_slice_str(a->name),
                               ocw_slice_str(a->version), ocw_slice_str(a->installed_version), ocw_slice_str(a->manifest),
                               ocw_slice_str(a->signer), a->bot_user_id, a->by, a->at_ms, a->quarantined_at_ms,
                               ocw_slice_str(a->secrets_set ? a->secrets_set : ""), a->hook_set };
            ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
            send_frame(ep, conns, c, ocw_encode_app_info(&w, OCW_PROTOCOL_VERSION, &m), &w);
        }
        ocw_apps_end end = { (uint16_t)r->n_apps };
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        send_frame(ep, conns, c, ocw_encode_apps_end(&w, OCW_PROTOCOL_VERSION, &end), &w);
    }
    /* Uninstalled, or no longer on Socket Mode: its connections end. */
    if (r->app_sockets_end) ocd_nl_appsock_end(ep, conns, r->app_install_id, "link_disabled");
    /* An approval's icon: stored off the loop, then the bot's picture. */
    if (r->app_icon && r->app_bot_id && ocd_nl_xfers) {
        uint8_t rnd[16];
        char key[33];
        ocd_xfer_job *x = ocd_rand_bytes(rnd, sizeof rnd) == 0 ? ocd_xfer_job_new(OCD_XFER_PUT, 0) : NULL;
        for (int i = 0; x && i < 16; i++) snprintf(key + 2 * i, 3, "%02x", rnd[i]);
        if (x && (x->key = strdup(key)) != NULL) {
            x->data = r->app_icon;              /* taken: the job frees it */
            x->len = r->app_icon_len;
            x->attachment_id = r->app_bot_id;
            r->app_icon = NULL;
            ocd_xferpool_submit(ocd_nl_xfers, x);
        } else ocd_xfer_job_free(x);
    }
    /* A bot made or ended: its roster row to everyone, and its channels told. */
    if (r->n_ulist) {
        size_t len = ocd_nl_encode_user_list(r);
        if (len) ocd_nl_send_to_all_authed(ep, conns, ocd_nl_enc, len);
    }
    if (r->n_mchg) ocd_nl_deliver_membership(ep, conns, r);
}

void ocd_nl_app_icon_stored(ocd_dbwriter *dbw, const ocd_xfer_job *x) {
    if (x->rc != 0 || !x->key) return;           /* not stored: the bot keeps its letter */
    ocd_job *j = ocd_job_new(OCD_JOB_APP_ICON, 0);
    if (!j) return;
    j->target_user_id = x->attachment_id;
    j->app_text = strdup(x->key);
    j->app_pkg_len = x->len;
    if (!j->app_text || ocd_sha256(x->data, x->len, j->app_sha) != 0) { ocd_job_free(j); return; }
    ocd_dbwriter_submit(dbw, j);
}

void ocd_nl_result_ephemeral(int ep, conn **conns, const ocd_dbres *r) {
    ocw_ephemeral m = { r->message_id, r->channel_id, r->author_id, r->server_time, r->parent_id,
                        { r->body, r->body_len }, ocw_slice_str(r->blocks ? r->blocks : ""),
                        ocw_slice_str(r->author_name ? r->author_name : ""),
                        ocw_slice_str(r->author_icon ? r->author_icon : "") };
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_ephemeral(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK) ocd_nl_send_to_user(ep, conns, r->user_id, 0, ocd_nl_enc, w.len);
}

/* A message's blocks (MESSAGE_BLOCKS) into ocd_nl_enc: its length, or 0. */
size_t ocd_nl_encode_blocks(uint64_t channel_id, uint64_t message_id, const char *blocks) {
    ocw_message_blocks m = { channel_id, message_id, ocw_slice_str(blocks ? blocks : "") };
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    return ocw_encode_message_blocks(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK ? w.len : 0;
}
