/*
 * OpenChime DB-writer thread + write-job queue. See dbwriter.h and migrate.h.
 *
 * One thread owns the write connection. It pops jobs off a request queue,
 * performs all DB work (local/session AUTH + account REGISTER, SEND persist with
 * idempotency, backfill), and pushes results onto a completion queue, signalling
 * the net thread via an eventfd.
 *
 * This file is the writer's core: its state, the jobs' and results' plumbing,
 * the dispatch of each job to the part that does it, the threads (or the inline
 * mode), and starting and stopping. The work itself is in its parts,
 * dbwriter.<part>.c, one per feature; what they share is in dbwriter.priv.h.
 */

#include "ocd/exportkey.h"
#include "ocd/apppkg.h"
#include "ocw/manifest.h"   /* ocw_app_event_allowed */
#include "ocd/dbwriter.priv.h"

static void auth_read_credential(ocd_dbwriter *w, sqlite3 *rdb, ocd_job *j);
static void calls_close_stopped(sqlite3 *db);
static void retention_audit(sqlite3 *db, int days);
static void legal_hold_audit(sqlite3 *db, int on);
static void maybe_prune_idem(ocd_dbwriter *w);
static void owh_member(sqlite3 *db, uint64_t channel_id, uint64_t uid, int joined);
static void index_mentions(sqlite3 *db);
static void receipts_start(sqlite3 *db);
static void sql_functions(sqlite3 *db);

/* Append one audit entry. Best-effort by design: auditing must never fail the
 * action it describes — a full disk should not make role changes impossible —
 * so errors are swallowed. Writer thread only, so entries inherit the same
 * single-writer ordering as the data they describe.
 *
 * `detail` must never carry the secret involved (ARCH-79): that a password
 * changed, never the password. */
static void audit_log_in(sqlite3 *db, int family, const char *action,
                         uint64_t actor_id, const char *actor_name, uint64_t channel_id,
                         uint64_t target_id, const char *target,
                         int outcome, const char *detail) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "INSERT INTO audit_log(at_ms, family, action, actor_id, actor_name,"
            " target_id, target, outcome, detail, channel_id) "
            "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10);", -1, &st, NULL) != SQLITE_OK) return;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)dbw_now_ms());
    sqlite3_bind_int(st, 2, family);
    sqlite3_bind_text(st, 3, action, -1, SQLITE_TRANSIENT);
    if (actor_id) sqlite3_bind_int64(st, 4, (sqlite3_int64)actor_id);
    else          sqlite3_bind_null(st, 4);
    if (actor_name) sqlite3_bind_text(st, 5, actor_name, -1, SQLITE_TRANSIENT);
    else            sqlite3_bind_null(st, 5);
    if (target_id) sqlite3_bind_int64(st, 6, (sqlite3_int64)target_id);
    else           sqlite3_bind_null(st, 6);
    if (target) sqlite3_bind_text(st, 7, target, -1, SQLITE_TRANSIENT);
    else        sqlite3_bind_null(st, 7);
    sqlite3_bind_int(st, 8, outcome ? 1 : 0);
    if (detail) sqlite3_bind_text(st, 9, detail, -1, SQLITE_TRANSIENT);
    else        sqlite3_bind_null(st, 9);
    if (channel_id) sqlite3_bind_int64(st, 10, (sqlite3_int64)channel_id);
    else            sqlite3_bind_null(st, 10);
    sqlite3_step(st);
    sqlite3_finalize(st);
}

/* An entry that happened in no conversation. */
void ocd_dbw_audit_log(sqlite3 *db, int family, const char *action,
                      uint64_t actor_id, const char *actor_name,
                      uint64_t target_id, const char *target,
                      int outcome, const char *detail) {
    audit_log_in(db, family, action, actor_id, actor_name, 0, target_id, target, outcome, detail);
}

/* Resolve a user's display name for denormalizing into an entry, so the log
 * still reads sensibly after the user is removed. */
char *ocd_dbw_audit_name_of(sqlite3 *db, uint64_t uid) {
    if (!uid) return NULL;
    sqlite3_stmt *st = NULL;
    char *out = NULL;
    if (sqlite3_prepare_v2(db, "SELECT COALESCE(display_name, subject) FROM users WHERE id=?;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const char *v = (const char *)sqlite3_column_text(st, 0);
            if (v) out = strdup(v);
        }
        sqlite3_finalize(st);
    }
    return out;
}

/* Convenience: log with the actor's name looked up. */
void ocd_dbw_audit_actor(sqlite3 *db, int family, const char *action,
                        uint64_t actor_id, uint64_t target_id, const char *target,
                        int outcome, const char *detail) {
    char *nm = ocd_dbw_audit_name_of(db, actor_id);
    ocd_dbw_audit_log(db, family, action, actor_id, nm, target_id, target, outcome, detail);
    free(nm);
}

/* ...for an entry in channel `channel_id`: a change to the channel, or to a
 * message or member in it, which a reader can then go to. */
void ocd_dbw_audit_actor_in(sqlite3 *db, int family, const char *action, uint64_t actor_id,
                           uint64_t channel_id, uint64_t target_id, const char *target,
                           int outcome, const char *detail) {
    char *nm = ocd_dbw_audit_name_of(db, actor_id);
    audit_log_in(db, family, action, actor_id, nm, channel_id, target_id, target, outcome, detail);
    free(nm);
}

ocd_job *ocd_job_new(int type, uint64_t conn_id) {
    ocd_job *j = calloc(1, sizeof *j);
    if (j) { j->type = type; j->conn_id = conn_id; }
    return j;
}

int ocd_job_set_token(ocd_job *j, const void *tok, size_t len) {
    j->token = malloc(len + 1);
    if (!j->token) return -1;
    memcpy(j->token, tok, len);
    j->token[len] = '\0';
    j->token_len = len;
    return 0;
}

int ocd_job_set_proof(ocd_job *j, const void *proof, size_t len) {
    j->proof = malloc(len + 1);
    if (!j->proof) return -1;
    memcpy(j->proof, proof, len);
    j->proof[len] = '\0';
    j->proof_len = len;
    return 0;
}

int ocd_job_set_email(ocd_job *j, const void *email, size_t len) {
    j->email = malloc(len + 1);
    if (!j->email) return -1;
    memcpy(j->email, email, len);
    j->email[len] = '\0';
    return 0;
}

int ocd_job_set_register(ocd_job *j, const char *username, const char *password,
                        uint8_t role, uint32_t mem_kib) {
    j->username = username ? strdup(username) : NULL;
    j->password = password ? strdup(password) : NULL;
    if ((username && !j->username) || (password && !j->password)) return -1;
    j->role = role;
    j->mem_kib = mem_kib;
    return 0;
}

int ocd_job_set_display(ocd_job *j, const char *display) {
    free(j->display);
    j->display = display ? strdup(display) : NULL;
    return display && !j->display ? -1 : 0;
}

int ocd_job_set_body(ocd_job *j, const void *body, size_t len) {
    j->body = malloc(len ? len : 1);
    if (!j->body) return -1;
    memcpy(j->body, body, len);
    j->body_len = len;
    return 0;
}

void ocd_dbw_job_free(ocd_job *j) {
    if (!j) return;
    for (uint8_t i = 0; i < j->n_poll_opts; i++) free(j->poll_opts[i]);
    free(j->poll_opts);
    for (uint8_t i = 0; i < j->n_kw_terms; i++) free(j->kw_terms[i]);
    free(j->kw_terms);
    free(j->pri_people);
    free(j->sched_days);
    free(j->alert_key); free(j->alert_message);
    free(j->snip_title); free(j->snip_lang); free(j->snip_text);
    free(j->todo_name); free(j->todo_desc);
    free(j->token);
    free(j->proof);
    free(j->app_pkg); free(j->app_text);
    free(j->email);
    free(j->wa_cred); free(j->wa_cd); free(j->wa_ad); free(j->wa_sig); free(j->wa_att);
    free(j->direct);
    free(j->sq_from);
    free(j->sq_in);
    free(j->username);
    free(j->password);
    free(j->display);
    free(j->body);
    free(j->cursors);
    free(j->ch_name);
    free(j->pf_full_name);
    free(j->pf_title);
    free(j->pf_pronouns);
    free(j->pf_voice_id);
    free(j->pf_pronunciation);
    free(j->tts_model_version);
    free(j->tts_voices);
    free(j->tts_text);
    free(j->tts_lang);
    free(j->tts_blob_key);
    free(j->exp_version);
    free(j->exp_blob_key);
    for (int i = 0; i < 2; i++) { free(j->pv_keys[i]); free(j->pv_mime[i]); }
    free(j->agent_name); free(j->token_name); free(j->token_scopes); free(j->token_from);
    free(j->owh_url); free(j->owh_events); free(j->owh_reason);
    free(j->fld_name);
    free(j->feed_url); free(j->feed_title); free(j->feed_etag); free(j->feed_lm); free(j->feed_last_item);
    for (int i = 0; j->feed_posts && i < j->feed_n_posts; i++) free(j->feed_posts[i]);
    free(j->feed_posts);
    free(j->mail_allow);
    for (int i = 0; j->mail_files && i < j->n_mail_files; i++) { free(j->mail_files[i].key); free(j->mail_files[i].name); free(j->mail_files[i].mime); }
    free(j->mail_files);
    free(j->mcp_query); free(j->mcp_from); free(j->mcp_action); free(j->mcp_target); free(j->mcp_detail);
    free(j->scim);
    if (j->wa_args) { ocd_webapi_args_free(j->wa_args); free(j->wa_args); }
    free(j->wa_scopes); free(j->wa_base); free(j->wa_idem);
    free(j->oa_client_id); free(j->oa_name); free(j->oa_uris); free(j->oa_redirect); free(j->oa_challenge);
    free(j->oa_state); free(j->oa_resource); free(j->oa_request); free(j->oa_code); free(j->oa_verifier); free(j->oa_client_secret);
    free(j->oa_user_scope);
    free(j->oa_refresh); free(j->via); free(j->blocks); free(j->author_name); free(j->author_icon);
    free(j->pf_phone);
    free(j->pf_timezone);
    free(j->emoji);
    free(j->cert_pem);
    free(j->key_pem);
    if (j->tls_state) { ocd_tls_state_free(j->tls_state); free(j->tls_state); }
    free(j->enroll_privkey);
    free(j->enroll_audience);
    free(j->filename);
    free(j->mime);
    free(j->alt);
    free(j->ch_topic);
    free(j->ch_descr);
    free(j->bm_title);
    free(j->bm_address);
    free(j->files_name);
    free(j->cs_client_type);
    free(j->cs_key);
    free(j->cs_value);
    free(j->recipients);
    free(j->draft_name);
    free(j->pf_name);
    free(j->pf_section);
    free(j->rem_text);
    free(j->lk_pattern); free(j->lk_address);
    free(j->pf_new_pw);
    free(j->device_token);
    free(j->unf_url);
    free(j->unf_title);
    free(j->unf_descr);
    free(j->sum_version);
    free(j->call_uids);
    free(j->call_subject);
    free(j->call_spool);
    free(j->tr_lang);
    free(j->wg_origin);
    free(j->wg_id_token); free(j->wg_name); free(j->wg_email);
    for (size_t i = 0; i < j->n_tr_lines; i++) free(j->tr_lines[i].text);
    free(j->tr_lines);
    free(j->tr_notes);
    free(j->grp_handle); free(j->grp_name); free(j->grp_desc); free(j->grp_uids); free(j->grp_rm_uids);
    free(j);
}

/* Free the heap metadata of an attachment list (filename/mime per entry). */
static void free_attach_meta(ocd_attach_meta *a, size_t n) {
    for (size_t i = 0; i < n; i++) {
        free(a[i].filename); free(a[i].mime); free(a[i].title); free(a[i].language); free(a[i].alt);
    }
}

/* Append message `mid`'s action, read back from the table (REQ-058, ARCH-115).
 * One function for the live result and both replays, as ocd_dbw_append_forward is.
 * With `always`, a message that is not an action still gets an entry, with
 * text_len 0. Every LIVE message frame -- send, reply, webhook post, edit,
 * restore -- is followed by exactly one, so a client can hold the message until
 * its action arrives and hand both on together: an edit or a restore has to be
 * able to say "no longer", and a toast must never see a message without its
 * answer. A replay sends only the actions there are. */
void ocd_dbw_append_action(sqlite3 *db, ocd_dbres *r, uint64_t mid, uint64_t channel_id, int always) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT actor_id, actor_name, text_start, text_len FROM actions WHERE message_id=?1;",
            -1, &st, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
    int row = sqlite3_step(st) == SQLITE_ROW;
    if (row || always) {
        struct ocd_replay_action *g = realloc(r->ract, (r->n_ract + 1) * sizeof *g);
        if (g) {
            r->ract = g;
            struct ocd_replay_action *a = &g[r->n_ract++];
            memset(a, 0, sizeof *a);
            a->message_id = mid;
            a->channel_id = channel_id;
            if (row) {
                const char *nm = (const char *)sqlite3_column_text(st, 1);
                a->actor_id   = (uint64_t)sqlite3_column_int64(st, 0);
                a->actor_name = nm ? strdup(nm) : NULL;
                a->text_start = (uint32_t)sqlite3_column_int64(st, 2);
                a->text_len   = (uint32_t)sqlite3_column_int64(st, 3);
            }
        }
    }
    sqlite3_finalize(st);
}

void ocd_dbres_free(ocd_dbres *r) {
    if (!r) return;
    free(r->wg_gone);
    free(r->wg_kept);
    free(r->wg_vouch);
    for (size_t i = 0; i < r->n_bm; i++) { free(r->bm_rows[i].title); free(r->bm_rows[i].address); }
    free(r->bm_rows);
    free(r->dmc.name);
    for (size_t i = 0; i < r->n_dmc_pending; i++) free(r->dmc_pending[i].name);
    free(r->dmc_pending);
    free(r->dest_members);
    free(r->usage);
    free(r->mu_ids);
    free(r->se_ids);
    free(r->bl_ids);
    free(r->blk_entries);
    free(r->alert_rows);
    /* My keywords and priority people (fill_alert_prefs), and the outstanding
     * invites (OCD_RES_INVITE_LIST). */
    for (uint8_t i = 0; r->al_terms && i < r->al_n_terms; i++) free(r->al_terms[i]);
    free(r->al_terms);
    free(r->al_people);
    free(r->invites);
    /* The emoji catalogue (REQ-072): each name, and each old name. */
    for (size_t i = 0; i < r->n_elist; i++) {
        free(r->elist[i].name);
        for (uint8_t k = 0; k < r->elist[i].n_aliases; k++) free(r->elist[i].aliases[k]);
    }
    free(r->elist);
    free(r->body);
    free(r->wa_body); free(r->wa_target); free(r->wa_detail);
    free(r->sc_query);
    for (size_t i = 0; i < r->n_sc_hits; i++) { free(r->sc_hits[i].query); free(r->sc_hits[i].members); }
    free(r->sc_hits);
    free(r->pk_creds);
    /* 53's profile strings, alongside every other heap field. */
    free(r->st_emoji); free(r->st_text); free(r->pf_title); free(r->pf_tz);
    free(r->pf_full_name); free(r->pf_pronouns); free(r->pf_phone); free(r->pf_voice_id);
    free(r->pf_pronunciation);
    free(r->pfd); free(r->pfv);
    free(r->pf_ooo_message);
    free(r->tts_text); free(r->tts_blob_key);
    free(r->exp_blob_key); free(r->exp_src_key);
    free(r->pv_key); free(r->pv_mime); free(r->pv_drop[0]); free(r->pv_drop[1]);
    for (size_t i = 0; i < r->n_ptokens; i++) {
        free(r->ptokens[i].name); free(r->ptokens[i].scopes); free(r->ptokens[i].last_used_from);
    }
    free(r->ptokens);
    free(r->tok_scopes);
    free(r->tok_purpose);
    for (size_t i = 0; i < r->n_apps; i++) {
        ocd_app_row *a = &r->apps[i];
        free(a->app_key); free(a->name); free(a->version); free(a->manifest); free(a->signer); free(a->installed_version);
        free(a->secrets_set);
    }
    free(r->apps);
    free(r->app_delegates);
    free(r->app_bot_token); free(r->app_level_token); free(r->app_signing_secret); free(r->app_err);
    free(r->app_client_secret);
    free(r->app_icon);
    free(r->app_code); free(r->app_redirect); free(r->app_json); free(r->app_user_scope);
    free(r->app_cmds); free(r->app_form); free(r->app_name);
    for (size_t i = 0; i < r->n_rt_rows; i++) {
        ocd_apprt_row *a = &r->rt_rows[i];
        free(a->name); free(a->scopes); free(a->manifest); free(a->entry); free(a->source);
    }
    free(r->rt_rows);
    free(r->app_links);
    free(r->app_grants);
    free(r->oa_client_id); free(r->oa_name); free(r->oa_uris); free(r->oa_request); free(r->oa_code);
    free(r->oa_redirect); free(r->oa_state); free(r->oa_error); free(r->oa_access); free(r->oa_refresh); free(r->via); free(r->blocks);
    for (size_t i = 0; i < r->n_oa_conns; i++) { free(r->oa_conns[i].user_name); free(r->oa_conns[i].client_name); }
    free(r->oa_conns);
    free(r->owh_url); free(r->owh_events);
    for (size_t i = 0; i < r->n_owh_rows; i++) {
        free(r->owh_rows[i].url); free(r->owh_rows[i].events); free(r->owh_rows[i].disabled_reason);
    }
    free(r->owh_rows);
    for (size_t i = 0; i < r->n_mv_rows; i++) free(r->mv_rows[i].body);
    free(r->mv_rows);
    for (size_t i = 0; i < r->n_rem_rows; i++) free(r->rem_rows[i].text);
    free(r->rem_rows);
    for (size_t i = 0; i < r->n_df_rows; i++) free(r->df_rows[i].name);
    free(r->df_rows);
    for (size_t i = 0; i < r->n_lk_rows; i++) { free(r->lk_rows[i].pattern); free(r->lk_rows[i].address); }
    free(r->lk_rows);
    for (size_t i = 0; i < r->n_owh_due; i++) {
        free(r->owh_due[i].url); free(r->owh_due[i].event_id); free(r->owh_due[i].payload);
        memset(r->owh_due[i].app_secret, 0, sizeof r->owh_due[i].app_secret);
    }
    free(r->owh_due);
    free(r->fa_name);
    for (size_t i = 0; i < r->n_folders; i++) free(r->folders[i].name);
    free(r->folders);
    free(r->starred);
    for (size_t i = 0; i < r->n_feeds; i++) { free(r->feeds[i].url); free(r->feeds[i].title); }
    free(r->feeds);
    for (size_t i = 0; i < r->n_feed_due; i++) {
        free(r->feed_due[i].url); free(r->feed_due[i].etag); free(r->feed_due[i].last_modified); free(r->feed_due[i].last_item);
    }
    free(r->feed_due);
    for (size_t i = 0; i < r->n_mcp_chans; i++) free(r->mcp_chans[i].name);
    free(r->mcp_chans);
    for (size_t i = 0; i < r->n_mcp_rows; i++) {
        ocd_mcp_row *m = &r->mcp_rows[i];
        free(m->author); free(m->handle); free(m->kind); free(m->text); free(m->channel);
        for (size_t k = 0; k < m->n_files; k++) { free(m->file_names[k]); free(m->file_types[k]); }
        free(m->file_names); free(m->file_types); free(m->file_sizes);
    }
    free(r->mcp_rows);
    free(r->sum_body); free(r->sum_version); free(r->sum_places); free(r->sum_also); free(r->sum_notices);
    for (size_t i = 0; i < r->n_stt_names; i++) free(r->stt_names[i]);
    free(r->stt_names);
    free(r->call_uids);
    free(r->call_subject);
    for (size_t i = 0; i < r->n_recs; i++) free(r->rec_spools ? r->rec_spools[i] : NULL);
    free(r->rec_ids); free(r->rec_spools);
    free(r->rec_people);
    free(r->frame);
    free(r->fchans);
    for (size_t i = 0; i < r->n_sessions; i++) free((void *)r->sessions[i].device_label.ptr);
    free(r->sessions);
    free(r->members);
    free(r->member_participant);
    free(r->author_name);
    free(r->author_icon);
    free(r->mail_allow);
    free_attach_meta(r->attach, r->n_attach);
    for (size_t i = 0; i < r->n_replay; i++) { free(r->replay[i].body); free(r->replay[i].author_name); free(r->replay[i].author_icon); free(r->replay[i].via); free(r->replay[i].blocks); free_attach_meta(r->replay[i].attach, r->replay[i].n_attach); }
    free(r->replay);
    for (size_t i = 0; i < r->n_rreact; i++) free(r->rreact[i].emoji);
    free(r->rreact);
    for (size_t i = 0; i < r->n_runfurl; i++) {
        free(r->runfurl[i].url); free(r->runfurl[i].title); free(r->runfurl[i].descr);
    }
    free(r->runfurl);
    for (size_t i = 0; i < r->n_rfwd; i++) { free(r->rfwd[i].excerpt); free(r->rfwd[i].attach_name); }
    free(r->rfwd);
    for (size_t i = 0; i < r->n_ract; i++) free(r->ract[i].actor_name);
    free(r->ract);
    for (size_t i = 0; i < r->n_rpoll; i++)
        for (uint8_t k = 0; k < r->rpoll[i].n_options; k++) free(r->rpoll[i].labels[k]);
    free(r->rpoll);
    for (size_t i = 0; i < r->n_rtodo; i++) {
        free(r->rtodo[i].title);
        for (uint8_t k = 0; k < r->rtodo[i].n; k++) { free(r->rtodo[i].tasks[k].name); free(r->rtodo[i].tasks[k].desc); }
    }
    free(r->rtodo);
    free(r->pvoters);
    free(r->unf_url);
    free(r->unf_title);
    free(r->unf_descr);
    free(r->invite_email);
    for (size_t i = 0; i < r->n_plist; i++) { free(r->plist[i].body); free(r->plist[i].attach_name); }
    free(r->plist);
    free(r->cmlist);
    for (size_t i = 0; i < r->n_slist; i++) { free(r->slist[i].body); free(r->slist[i].attach_name); }
    for (size_t i = 0; i < r->n_todos; i++) free(r->todos[i].text);
    free(r->todos);
    free(r->todo_item.text);
    free(r->todo_text);
    free(r->slist);
    for (size_t i = 0; i < r->n_alist; i++) free(r->alist[i].text);
    free(r->alist);
    for (size_t i = 0; i < r->n_threads; i++) free(r->threads[i].preview);
    free(r->threads);
    for (size_t i = 0; i < r->n_flist; i++) { free(r->flist[i].filename); free(r->flist[i].mime); }
    free(r->flist);
    free(r->ch_name);
    free(r->ch_topic);
    free(r->ch_managers);
    for (size_t i = 0; i < r->n_groups; i++) ocd_dbw_group_row_free(&r->groups[i]);
    free(r->groups);
    for (size_t i = 0; i < r->n_mchan; i++) { free(r->mchan[i].name); free(r->mchan[i].topic); free(r->mchan[i].members); }
    free(r->mchan);
    free(r->mchg);
    for (size_t i = 0; i < r->n_chlist; i++) { free(r->chlist[i].name); free(r->chlist[i].topic); free(r->chlist[i].preview); }
    free(r->chlist);
    for (size_t i = 0; i < r->n_ulist; i++) {
        free(r->ulist[i].email); free(r->ulist[i].display_name);
        free(r->ulist[i].title); free(r->ulist[i].timezone);
        free(r->ulist[i].status_emoji); free(r->ulist[i].status_text);
        free(r->ulist[i].full_name); free(r->ulist[i].pronouns); free(r->ulist[i].voice_id);
        free(r->ulist[i].pronunciation);
        free(r->ulist[i].ooo_message);
    }
    free(r->ulist);
    free(r->emoji);
    free(r->react_adj_user);
    free(r->react_adj_minus);
    for (size_t i = 0; i < r->n_rlist; i++) free(r->rlist[i].emoji);
    free(r->rlist);
    for (size_t i = 0; i < r->n_thread; i++) { free(r->thread[i].body); free(r->thread[i].author_name); free(r->thread[i].author_icon); free(r->thread[i].via); free(r->thread[i].blocks); free_attach_meta(r->thread[i].attach, r->thread[i].n_attach); }
    free(r->thread);
    for (size_t i = 0; i < r->n_search; i++) { free(r->search[i].body); free(r->search[i].author_name); free(r->search[i].author_icon); free(r->search[i].via); free(r->search[i].blocks); free_attach_meta(r->search[i].attach, r->search[i].n_attach); }
    free(r->search);
    free(r->cert_pem);
    free(r->key_pem);
    if (r->tls_state) { ocd_tls_state_free(r->tls_state); free(r->tls_state); }
    free(r->enroll_privkey);
    free(r->enroll_audience);
    free(r->storage_key);
    for (size_t i = 0; i < r->n_reclaim; i++) free(r->reclaim[i].storage_key);
    free(r->reclaim);
    for (size_t i = 0; i < r->n_audit; i++) {
        free(r->audit[i].actor_name); free(r->audit[i].action);
        free(r->audit[i].target);     free(r->audit[i].detail);
    }
    free(r->audit);
    free(r->filename);
    free(r->mime);
    for (size_t i = 0; i < r->n_whlist; i++) free(r->whlist[i].label);
    free(r->whlist);
    free(r->nprefs);
    free(r->cs_client_type);
    for (size_t i = 0; i < r->n_cslist; i++) { free(r->cslist[i].key); free(r->cslist[i].value); }
    free(r->cslist);
    free(r->draft.body); free(r->draft.recipients); free(r->draft.name);
    for (size_t i = 0; i < r->n_drafts; i++) { free(r->drafts[i].body); free(r->drafts[i].recipients); free(r->drafts[i].name); }
    free(r->drafts);
    free(r->sched.body); free(r->sched.fail_reason);
    for (size_t i = 0; i < r->n_scheds; i++) { free(r->scheds[i].body); free(r->scheds[i].fail_reason); }
    free(r->scheds);
    free(r->profile_name);
    free(r->rcur);
    free(r);
}

/* A demo workspace (ocd_dbwriter_set_demo), read on the writer only. */
int ocd_dbw_demo;

/* The public, unarchived channels OPENCHIME_DEFAULT_CHANNELS names, by name:
 * `user_id` joins each (a new member); with `report` set, each name that
 * matches none is said in the log instead (once, at start). */
/* The workspace's sidebar folders (REQ-234), each "Name: #a #b", resolved to
 * the ids of the public, unarchived channels they name and told to clients as
 * "Name:id,id"; each name that is no such channel said in the log, once. */
static void resolve_sidebar_folders(sqlite3 *db) {
    const ocd_config *cfg = ocd_config_get();
    for (int k = 0; k < OCD_SIDEBAR_FOLDERS; k++) {
        const char *spec = cfg->sidebar_folder[k];
        const char *colon = spec[0] ? strchr(spec, ':') : NULL;
        if (!colon) { ocd_config_sidebar_folder_set(k, ""); continue; }
        char out[1024];
        const char *a = spec, *b = colon;
        while (a < b && *a == ' ') a++;
        while (b > a && b[-1] == ' ') b--;
        size_t at = (size_t)snprintf(out, sizeof out, "%.*s:", (int)(b - a), a);
        int n = 0;
        for (const char *p = colon + 1; *p && n < OCD_SIDEBAR_FOLDER_CHANNELS; ) {
            while (*p == ' ' || *p == ',') p++;
            if (!*p) break;
            const char *e = p;
            while (*e && *e != ' ' && *e != ',') e++;
            const char *nm = *p == '#' ? p + 1 : p;
            char name[OCW_MAX_CHANNEL_NAME + 1];
            snprintf(name, sizeof name, "%.*s", (int)(e - nm), nm);
            p = e;
            sqlite3_stmt *st = NULL;
            uint64_t cid = 0;
            sqlite3_prepare_v2(db, "SELECT id FROM channels WHERE kind='channel' AND name=?1 AND is_public=1 "
                                   "AND archived_at_ms IS NULL;", -1, &st, NULL);
            sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
            if (sqlite3_step(st) == SQLITE_ROW) cid = (uint64_t)sqlite3_column_int64(st, 0);
            sqlite3_finalize(st);
            if (!cid) { fprintf(stderr, "openchimed: OPENCHIME_SIDEBAR_FOLDER_%d: no public channel named %s; it is skipped\n", k + 1, name); continue; }
            int w = snprintf(out + at, sizeof out - at, "%s%llu", n ? "," : "", (unsigned long long)cid);
            if (w <= 0 || (size_t)w >= sizeof out - at) break;
            at += (size_t)w; n++;
        }
        ocd_config_sidebar_folder_set(k, n ? out : "");
    }
}

static void join_default_channels(sqlite3 *db, uint64_t user_id, int report) {
    const char *list = ocd_config_get()->default_channels;
    if (!list || !list[0]) return;
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", list);
    for (char *save = NULL, *nm = strtok_r(buf, ",", &save); nm; nm = strtok_r(NULL, ",", &save)) {
        while (*nm == ' ' || *nm == '#') nm++;
        size_t l = strlen(nm);
        while (l && nm[l - 1] == ' ') nm[--l] = '\0';
        if (!l) continue;
        sqlite3_stmt *st = NULL;
        uint64_t cid = 0;
        sqlite3_prepare_v2(db, "SELECT id FROM channels WHERE kind='channel' AND name=?1 AND is_public=1 "
                               "AND archived_at_ms IS NULL;", -1, &st, NULL);
        sqlite3_bind_text(st, 1, nm, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st) == SQLITE_ROW) cid = (uint64_t)sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
        if (report) {
            if (!cid) fprintf(stderr, "openchimed: OPENCHIME_DEFAULT_CHANNELS: no public channel named %s; it is skipped\n", nm);
        } else if (cid) {
            ocd_dbw_membership_sync(db, cid, user_id, 1);
        }
    }
}

/* The public, unarchived channels OPENCHIME_PINNED_CHANNELS names, at most
 * OCD_PINNED_MAX, in order: their ids are what clients are told; each name
 * that matches none is said in the log, once, at start. */
static void resolve_pinned_channels(sqlite3 *db) {
    const char *list = ocd_config_get()->pinned_channels;
    char buf[1024], ids[OCD_PINNED_MAX * 21 + 1] = "";
    size_t at = 0;
    int n = 0;
    snprintf(buf, sizeof buf, "%s", list ? list : "");
    for (char *save = NULL, *nm = strtok_r(buf, ",", &save); nm && n < OCD_PINNED_MAX; nm = strtok_r(NULL, ",", &save)) {
        while (*nm == ' ' || *nm == '#') nm++;
        size_t l = strlen(nm);
        while (l && nm[l - 1] == ' ') nm[--l] = '\0';
        if (!l) continue;
        sqlite3_stmt *st = NULL;
        uint64_t cid = 0;
        sqlite3_prepare_v2(db, "SELECT id FROM channels WHERE kind='channel' AND name=?1 AND is_public=1 "
                               "AND archived_at_ms IS NULL;", -1, &st, NULL);
        sqlite3_bind_text(st, 1, nm, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st) == SQLITE_ROW) cid = (uint64_t)sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
        if (!cid) { fprintf(stderr, "openchimed: OPENCHIME_PINNED_CHANNELS: no public channel named %s; it is skipped\n", nm); continue; }
        int w = snprintf(ids + at, sizeof ids - at, "%s%llu", at ? "," : "", (unsigned long long)cid);
        if (w > 0 && (size_t)w < sizeof ids - at) { at += (size_t)w; n++; }
    }
    ocd_config_pinned_ids_set(ids);
}

/* Notices (SCHEMA.md §3be): messages the workspace's own sender posts, each a
 * result of its own (OCD_RES_NOTICE) chained onto the job's answer by the
 * writer loop, so connected members see it arrive. */
static __thread ocd_dbres *g_notices;

/* The workspace's own sender, when this job made it: everyone connected is
 * told its roster row, so their clients know it before its first notice. */
static __thread uint64_t g_sender_made;


/* A local account's stored credential and its version (migration 0047), for the
 * auth pool to check a password against. 1 found, 0 no such account (or no
 * password). */
static int local_credential(sqlite3 *db, const char *username, size_t ulen, uint64_t *uid,
                            uint8_t *salt, size_t salt_cap, size_t *slen, uint32_t *mem_kib,
                            uint8_t stored[OCD_PW_HASH_LEN], uint64_t *version) {
    char subject[256];
    size_t sublen = ocd_dbw_local_subject(subject, sizeof subject, username, ulen);
    if (sublen == 0) return 0;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT u.id, c.salt, c.kdf, c.hash, c.version FROM users u "
        "JOIN local_credentials c ON c.user_id = u.id WHERE u.subject = ?;", -1, &st, NULL);
    sqlite3_bind_text(st, 1, subject, (int)sublen, SQLITE_TRANSIENT);
    int found = 0;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const void *sb = sqlite3_column_blob(st, 1);
        int sl = sqlite3_column_bytes(st, 1);
        const void *hb = sqlite3_column_blob(st, 3);
        int hl = sqlite3_column_bytes(st, 3);
        const char *kdf = (const char *)sqlite3_column_text(st, 2);
        /* Settings this daemon does not make (a hash from before Argon2id, or
         * other passes or lanes) are no credential: no password matches. */
        if (sb && hb && sl > 0 && (size_t)sl <= salt_cap && hl == (int)OCD_PW_HASH_LEN &&
            ocd_pw_kdf_parse(kdf, mem_kib) == 0) {
            *uid = (uint64_t)sqlite3_column_int64(st, 0);
            memcpy(salt, sb, (size_t)sl);
            *slen = (size_t)sl;
            memcpy(stored, hb, OCD_PW_HASH_LEN);
            *version = (uint64_t)sqlite3_column_int64(st, 4);
            found = 1;
        }
    }
    sqlite3_finalize(st);
    return found;
}

/* Look up a user's role; returns 1 and sets *role_out if the user exists. */
int ocd_dbw_user_role(sqlite3 *db, uint64_t uid, uint8_t *role_out) {
    sqlite3_stmt *st = NULL;
    int found = 0;
    /* The workspace's own sender is nobody's to act on: as a target it is
     * unknown, so no role, removal, DM, invite or group reaches it. */
    sqlite3_prepare_v2(db, "SELECT role FROM users WHERE id=? AND is_system=0;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    if (sqlite3_step(st) == SQLITE_ROW) {
        *role_out = ocd_dbw_role_to_u8((const char *)sqlite3_column_text(st, 0));
        found = 1;
    }
    sqlite3_finalize(st);
    return found;
}

uint8_t ocd_dbw_get_role(sqlite3 *db, uint64_t uid) {
    uint8_t role = OCW_ROLE_MEMBER;
    ocd_dbw_user_role(db, uid, &role);
    return role;
}

/* A job counted in (test hooks): one more outstanding for its connection. */
static void work_add(ocd_dbwriter *w, uint64_t conn) {
    for (int i = 0; i < 256; i++)
        if (w->work[i].n && w->work[i].conn == conn) { w->work[i].n++; return; }
    for (int i = 0; i < 256; i++)
        if (!w->work[i].n) { w->work[i].conn = conn; w->work[i].n = 1; return; }
}

static void work_sub(ocd_dbwriter *w, uint64_t conn) {
    for (int i = 0; i < 256; i++)
        if (w->work[i].n && w->work[i].conn == conn) { w->work[i].n--; return; }
}

/* A job is done: its results queued and, with test hooks on, its count taken
 * off in the same locked step. ocd_dbwriter_outstanding also counts the queue
 * until the net thread has taken every result, so a count of 0 means every
 * result of that connection's earlier jobs has been delivered. The net thread is woken even for a job with no result, so a
 * SYNC waiting only on it is answered. */
static void push_result_done(ocd_dbwriter *w, ocd_dbres *r, uint64_t conn, int counted) {
    ocd_dbres *last = r;
    while (last && last->next) last = last->next;
    pthread_mutex_lock(&w->mu);
    if (r) {
        if (w->res_tail) w->res_tail->next = r; else w->res_head = r;
        w->res_tail = last;
    }
    if (counted) work_sub(w, conn);
    pthread_mutex_unlock(&w->mu);
    if (r || counted) {
        uint64_t one = 1;
        ssize_t wr = write(w->evfd, &one, sizeof one);
        (void)wr;
    }
}

uint32_t ocd_dbwriter_outstanding(ocd_dbwriter *w, uint64_t conn) {
    uint32_t n = 0;
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    int hooks = ocd_config_get()->dev.test_hooks;
#else
    int hooks = 0;                  /* no harness in what ships: no barrier to count for */
#endif
    pthread_mutex_lock(&w->mu);
    for (int i = 0; i < 256; i++)
        if (w->work[i].n && (conn == OCD_DBW_EVERY || w->work[i].conn == conn || w->work[i].conn == 0)) n += w->work[i].n;
    /* A result queued is not yet sent: until the net thread has taken it --
     * and with it the answer and the fan-out -- the work behind it is not done. */
    if (hooks && w->res_head) n++;
    pthread_mutex_unlock(&w->mu);
    return n;
}

void ocd_dbwriter_sweep_now(ocd_dbwriter *w) {
    static const int types[5] = { OCD_JOB_FIRE_SCHEDULED, OCD_JOB_FIRE_REMINDERS, OCD_JOB_EXPIRE_MUTES, OCD_JOB_RECAP_DUE, OCD_JOB_EMAIL_DUE };
    for (int i = 0; i < 5; i++) {
        ocd_job *j = ocd_job_new(types[i], 0);
        if (j) ocd_dbwriter_submit(w, j);
    }
}

/* Read-only query jobs run on the reader connection (ARCH-66), off the writer
 * thread, so a heavy search/backfill can't stall message sends or auth. */

static int is_read_job(int type) {
    return type == OCD_JOB_BACKFILL || type == OCD_JOB_HISTORY || type == OCD_JOB_SEARCH ||
           type == OCD_JOB_LIST_CHANNELS || type == OCD_JOB_LIST_USERS ||
           type == OCD_JOB_LIST_REACTIONS || type == OCD_JOB_LIST_PINS ||
           type == OCD_JOB_LIST_MEMBERS || type == OCD_JOB_LIST_FILES || type == OCD_JOB_LIST_FILE_FOLDERS ||
           type == OCD_JOB_LIST_CHANNEL_FEEDS ||
           type == OCD_JOB_FILE_ACCESS || type == OCD_JOB_SIDEBAR_SUGGESTIONS ||
           type == OCD_JOB_LIST_SAVED || type == OCD_JOB_LIST_THREAD ||
           type == OCD_JOB_TYPING || type == OCD_JOB_ATTACH_LOOKUP ||
           type == OCD_JOB_LIST_WEBHOOKS || type == OCD_JOB_LIST_NOTIFY_PREFS ||
           type == OCD_JOB_MESSAGE_VERSIONS ||
           type == OCD_JOB_LIST_DELETED_FILES ||
           /* Read-only, so it goes to the reader thread (ARCH-66) like every other
            * list. Its three siblings — revoke, set-state, rotate — write. */
           type == OCD_JOB_LIST_INVITES || type == OCD_JOB_GET_PROFILE || type == OCD_JOB_LIST_BOOKMARKS ||
           type == OCD_JOB_LIST_FILE_CHANNELS || type == OCD_JOB_LIST_SESSIONS ||
           type == OCD_JOB_LIST_EMOJI || type == OCD_JOB_GET_CHANNEL_DESCRIPTION ||
           type == OCD_JOB_GET_CHANNEL_INFO ||
           type == OCD_JOB_LIST_CLIENT_SETTINGS ||
           type == OCD_JOB_CALL_AUTH || type == OCD_JOB_CALL_HISTORY || type == OCD_JOB_CALL_DETAIL ||
           type == OCD_JOB_RECORDINGS_PENDING || type == OCD_JOB_REC_PEOPLE ||
           type == OCD_JOB_STORAGE_STATUS || type == OCD_JOB_ALERTS_LIST ||
           type == OCD_JOB_AUDIT_QUERY || type == OCD_JOB_USAGE || type == OCD_JOB_LIST_BLOCKS ||
           type == OCD_JOB_TTS_LOOKUP || type == OCD_JOB_TTS_PREVIEW ||
           type == OCD_JOB_EXPORT_LOOKUP || type == OCD_JOB_PREVIEW_LOOKUP ||
           type == OCD_JOB_MCP_CHANNELS || type == OCD_JOB_MCP_READ || type == OCD_JOB_MCP_SEARCH ||
           type == OCD_JOB_STT_PREP || type == OCD_JOB_LIST_GROUPS ||
           type == OCD_JOB_SUMMARY_LOOKUP || type == OCD_JOB_LIST_POLL_VOTERS || type == OCD_JOB_WEBAPI;
}

/* Dispatch a read-only job against `rdb`. */
static ocd_dbres *process_read(sqlite3 *rdb, const ocd_job *j) {
    if (j->type == OCD_JOB_SUMMARY_LOOKUP) return ocd_dbw_process_summary_lookup(rdb, j);
    if (j->type == OCD_JOB_BACKFILL)       return ocd_dbw_process_backfill(rdb, j);
    if (j->type == OCD_JOB_HISTORY)        return ocd_dbw_process_history(rdb, j);
    if (j->type == OCD_JOB_SEARCH)         return ocd_dbw_process_search(rdb, j);
    if (j->type == OCD_JOB_LIST_CHANNELS)  return ocd_dbw_process_list_channels(rdb, j);
    if (j->type == OCD_JOB_LIST_USERS)     return ocd_dbw_process_list_users(rdb, j);
    if (j->type == OCD_JOB_LIST_REACTIONS) return ocd_dbw_process_list_reactions(rdb, j);
    if (j->type == OCD_JOB_LIST_POLL_VOTERS) return ocd_dbw_process_list_poll_voters(rdb, j);
    if (j->type == OCD_JOB_LIST_PINS)      return ocd_dbw_process_list_pins(rdb, j);
    if (j->type == OCD_JOB_LIST_MEMBERS)   return ocd_dbw_process_list_members(rdb, j);
    if (j->type == OCD_JOB_GET_CHANNEL_DESCRIPTION) return ocd_dbw_process_get_channel_description(rdb, j);
    if (j->type == OCD_JOB_GET_CHANNEL_INFO)        return ocd_dbw_process_get_channel_info(rdb, j);
    if (j->type == OCD_JOB_LIST_FILES)     return ocd_dbw_process_list_files(rdb, j);
    if (j->type == OCD_JOB_LIST_FILE_FOLDERS) return ocd_dbw_process_list_file_folders(rdb, j);
    if (j->type == OCD_JOB_LIST_CHANNEL_FEEDS) return ocd_dbw_process_list_channel_feeds(rdb, j);
    if (j->type == OCD_JOB_FILE_ACCESS)    return ocd_dbw_process_file_access(rdb, j);
    if (j->type == OCD_JOB_SIDEBAR_SUGGESTIONS) return ocd_dbw_process_sidebar_suggestions(rdb, j);
    if (j->type == OCD_JOB_LIST_SAVED)     return ocd_dbw_process_list_saved(rdb, j);
    if (j->type == OCD_JOB_LIST_THREAD)    return ocd_dbw_process_list_thread(rdb, j);
    if (j->type == OCD_JOB_TYPING)         return ocd_dbw_process_typing(rdb, j);
    if (j->type == OCD_JOB_ATTACH_LOOKUP)  return ocd_dbw_process_attach_lookup(rdb, j);
    if (j->type == OCD_JOB_STORAGE_STATUS) return ocd_dbw_process_storage_status(rdb, j);
    if (j->type == OCD_JOB_ALERTS_LIST)    return ocd_dbw_process_alerts_list(rdb, j);
    if (j->type == OCD_JOB_AUDIT_QUERY)    return ocd_dbw_process_audit_query(rdb, j);
    if (j->type == OCD_JOB_USAGE)          return ocd_dbw_process_usage(rdb, j);
    if (j->type == OCD_JOB_LIST_BLOCKS)    return ocd_dbw_process_list_blocks(rdb, j);
    if (j->type == OCD_JOB_TTS_LOOKUP)     return ocd_dbw_process_tts_lookup(rdb, j);
    if (j->type == OCD_JOB_TTS_PREVIEW)    return ocd_dbw_process_tts_preview(rdb, j);
    if (j->type == OCD_JOB_EXPORT_LOOKUP)  return ocd_dbw_process_export_lookup(rdb, j);
    if (j->type == OCD_JOB_PREVIEW_LOOKUP) return ocd_dbw_process_preview_lookup(rdb, j);
    if (j->type == OCD_JOB_MCP_CHANNELS)  return ocd_dbw_process_mcp_channels(rdb, j);
    if (j->type == OCD_JOB_MCP_READ)      return ocd_dbw_process_mcp_read(rdb, j);
    if (j->type == OCD_JOB_WEBAPI)        return ocd_dbw_process_webapi_read(rdb, j);
    if (j->type == OCD_JOB_MCP_SEARCH)    return ocd_dbw_process_mcp_search(rdb, j);
    if (j->type == OCD_JOB_STT_PREP)       return ocd_dbw_process_stt_prep(rdb, j);
    if (j->type == OCD_JOB_LIST_WEBHOOKS)  return ocd_dbw_process_list_webhooks(rdb, j);
    if (j->type == OCD_JOB_MESSAGE_VERSIONS) return ocd_dbw_process_message_versions(rdb, j);
    if (j->type == OCD_JOB_LIST_DELETED_FILES) return ocd_dbw_process_list_deleted_files(rdb, j);
    if (j->type == OCD_JOB_LIST_INVITES)   return ocd_dbw_process_list_invites(rdb, j);
    if (j->type == OCD_JOB_LIST_BOOKMARKS) return ocd_dbw_process_bookmarks(rdb, j);
    if (j->type == OCD_JOB_GET_PROFILE)    return ocd_dbw_process_get_profile(rdb, j);
    if (j->type == OCD_JOB_LIST_FILE_CHANNELS) return ocd_dbw_process_list_file_channels(rdb, j);
    if (j->type == OCD_JOB_LIST_SESSIONS)  return ocd_dbw_process_list_sessions(rdb, j);
    if (j->type == OCD_JOB_LIST_EMOJI)     return ocd_dbw_process_list_emoji(rdb, j);
    if (j->type == OCD_JOB_LIST_GROUPS)    return ocd_dbw_process_list_groups(rdb, j);
    if (j->type == OCD_JOB_LIST_NOTIFY_PREFS) return ocd_dbw_process_list_notify_prefs(rdb, j);
    if (j->type == OCD_JOB_LIST_CLIENT_SETTINGS) return ocd_dbw_process_list_client_settings(rdb, j);
    if (j->type == OCD_JOB_CALL_AUTH)      return ocd_dbw_process_call_auth(rdb, j);
    if (j->type == OCD_JOB_CALL_HISTORY)   return ocd_dbw_process_call_history(rdb, j);
    if (j->type == OCD_JOB_CALL_DETAIL)    return ocd_dbw_process_call_detail(rdb, j);
    if (j->type == OCD_JOB_RECORDINGS_PENDING) return ocd_dbw_process_recordings_pending(rdb, j);
    if (j->type == OCD_JOB_REC_PEOPLE)         return ocd_dbw_process_rec_people(rdb, j);
    return NULL;
}

/* Dispatch a write (or auth) job against the single write connection. */
static ocd_dbres *process_write(ocd_dbwriter *w, const ocd_job *j);

ocd_dbres *ocd_dbw_process_write(ocd_dbwriter *w, const ocd_job *j) { return process_write(w, j); }

static ocd_dbres *process_write(ocd_dbwriter *w, const ocd_job *j) {
    if (j->type == OCD_JOB_AUTH)          return ocd_dbw_process_auth(w, j);
    if (j->type == OCD_JOB_AUTH_STEP)     return ocd_dbw_process_auth_step(w, j);
    if (j->type == OCD_JOB_SECURITY)      return ocd_dbw_process_security(w, j);
    if (j->type == OCD_JOB_RESET_CREDENTIAL) return ocd_dbw_process_reset_credential(w->db, j);
    if (j->type == OCD_JOB_RESET_REDEEM)  return ocd_dbw_process_reset_redeem(w, j);
    if (j->type == OCD_JOB_ENABLE_USER)   return ocd_dbw_process_enable_user(w, j);
    if (j->type == OCD_JOB_SCIM)          return ocd_dbw_process_scim(w, j);
    if (j->type == OCD_JOB_WEBAPI_WRITE)  return ocd_dbw_process_webapi_write(w, j);
    if (j->type == OCD_JOB_WEBAPI_UPLOAD) return ocd_dbw_process_webapi_upload(w->db, j);
    if (j->type >= OCD_JOB_APP_UPLOAD && j->type <= OCD_JOB_APP_HOME) return ocd_dbw_process_app(w->db, j);
    if (j->type >= OCD_JOB_APP_SVC && j->type <= OCD_JOB_APP_LINK_REVOKE) return ocd_dbw_process_appsvc(w, j);
    if (j->type == OCD_JOB_APP_CLIENT_SECRET_ROTATE || j->type == OCD_JOB_APP_OPTIONS || j->type == OCD_JOB_APP_GRANTS ||
        j->type == OCD_JOB_APP_GRANT_REVOKE)
        return ocd_dbw_process_app(w->db, j);
    if (j->type == OCD_JOB_REVOKE_SESSION) return ocd_dbw_process_revoke_session(w->db, j);
    if (j->type == OCD_JOB_SESSIONS_SEEN) return ocd_dbw_process_sessions_seen(w->db, j);
    if (j->type == OCD_JOB_SEND)          return ocd_dbw_process_send(w->db, j);
    if (j->type == OCD_JOB_REGISTER)      return ocd_dbw_process_register(w, j);
    if (j->type == OCD_JOB_SET_ROLE)      return ocd_dbw_process_set_role(w->db, j);
    if (j->type == OCD_JOB_LOGOUT)        return ocd_dbw_process_logout(w->db, j);
    if (j->type == OCD_JOB_EDIT)          return ocd_dbw_process_edit(w->db, j);
    if (j->type == OCD_JOB_UNFURL_STORE)  return ocd_dbw_process_unfurl_store(w->db, j);
    if (j->type == OCD_JOB_SUMMARY_STORE) return ocd_dbw_process_summary_store(w->db, j);
    if (j->type == OCD_JOB_SUMMARY_QUEUE) return ocd_dbw_process_summary_queue(w->db, j);
    if (j->type == OCD_JOB_SUMMARY_TAKE)  return ocd_dbw_process_summary_take(w->db, j);
    if (j->type == OCD_JOB_SUMMARY_DROP)  return ocd_dbw_process_summary_drop(w->db, j);
    if (j->type == OCD_JOB_SUMMARY_FAIL)  return ocd_dbw_process_summary_fail(w->db);
    if (j->type == OCD_JOB_SUMMARY_DETACH) return ocd_dbw_process_summary_drop(w->db, j);
    if (j->type == OCD_JOB_SUMMARY_CANCEL) return ocd_dbw_process_summary_cancel(w->db, j);
    if (j->type == OCD_JOB_SUMMARY_OPEN)  return ocd_dbw_process_summary_open(w->db, j);
    if (j->type == OCD_JOB_SUMMARY_SEEN)  return ocd_dbw_process_summary_seen(w->db, j);
    if (j->type == OCD_JOB_TTS_STORE)     return ocd_dbw_process_tts_store(w->db, j);
    if (j->type == OCD_JOB_TTS_TOUCH)     return ocd_dbw_process_tts_touch(w->db, j);
    if (j->type == OCD_JOB_TTS_USE)       return ocd_dbw_process_tts_use(w->db, j);
    if (j->type == OCD_JOB_EXPORT_STORE)  return ocd_dbw_process_export_store(w->db, j);
    if (j->type == OCD_JOB_EXPORT_TOUCH)  return ocd_dbw_process_export_touch(w->db, j);
    if (j->type == OCD_JOB_PREVIEW_STORE) return ocd_dbw_process_preview_store(w->db, j);
    if (j->type == OCD_JOB_PREVIEW_TOUCH) return ocd_dbw_process_preview_touch(w->db, j);
    if (j->type == OCD_JOB_TTS_VOICE_SET) return ocd_dbw_process_tts_voice_set(w->db, j);
    if (j->type == OCD_JOB_DELETE)        return ocd_dbw_process_delete(w, j);
    if (j->type == OCD_JOB_RESTORE)       return ocd_dbw_process_restore(w, j);
    if (j->type == OCD_JOB_CREATE_CHANNEL) return ocd_dbw_process_create_channel(w->db, j);
    if (j->type == OCD_JOB_SET_BOOKMARK || j->type == OCD_JOB_REMOVE_BOOKMARK || j->type == OCD_JOB_MOVE_BOOKMARK)
        return ocd_dbw_process_bookmarks(w->db, j);
    if (j->type == OCD_JOB_DMCONV_PROPOSE || j->type == OCD_JOB_DMCONV_ANSWER || j->type == OCD_JOB_DMCONV_WITHDRAW)
        return ocd_dbw_process_dm_conversion(w->db, j);
    if (j->type == OCD_JOB_JOIN_CHANNEL)   return ocd_dbw_process_join_channel(w->db, j);
    if (j->type == OCD_JOB_LEAVE_CHANNEL)  return ocd_dbw_process_leave_channel(w->db, j);
    if (j->type == OCD_JOB_CHANNEL_VISITED) return ocd_dbw_process_channel_visited(w->db, j);
    if (j->type == OCD_JOB_RESTORE_FILE)   return ocd_dbw_process_restore_file(w->db, j);
    if (j->type == OCD_JOB_INVITE_CHANNEL) return ocd_dbw_process_invite_channel(w->db, j);
    if (j->type == OCD_JOB_AGENT_CREATE)   return ocd_dbw_process_agent_create(w->db, j);
    if (j->type == OCD_JOB_AGENT_REMOVE)   return ocd_dbw_process_agent_remove(w->db, j);
    if (j->type == OCD_JOB_TOKEN_MINT)     return ocd_dbw_process_token_mint(w->db, j);
    if (j->type == OCD_JOB_TOKEN_LIST)     return ocd_dbw_process_token_list(w->db, j);
    if (j->type == OCD_JOB_TOKEN_REVOKE)   return ocd_dbw_process_token_revoke(w->db, j);
    if (j->type == OCD_JOB_TOKEN_LOOKUP)   return ocd_dbw_process_token_lookup(w->db, j);
    if (j->type == OCD_JOB_MCP_AUDIT)      return ocd_dbw_process_mcp_audit(w->db, j);
    if (j->type == OCD_JOB_OAUTH_REGISTER)  return ocd_dbw_process_oauth_register(w->db, j);
    if (j->type == OCD_JOB_OAUTH_DOC_STORE) return ocd_dbw_process_oauth_doc_store(w->db, j);
    if (j->type == OCD_JOB_OAUTH_BEGIN)     return ocd_dbw_process_oauth_begin(w->db, j);
    if (j->type == OCD_JOB_OAUTH_POLL)      return ocd_dbw_process_oauth_poll(w->db, j);
    if (j->type == OCD_JOB_OAUTH_CODE_FIND) return ocd_dbw_process_oauth_code_find(w->db, j);
    if (j->type == OCD_JOB_OAUTH_DECIDE)    return ocd_dbw_process_oauth_decide(w->db, j);
    if (j->type == OCD_JOB_OAUTH_EXCHANGE)  return ocd_dbw_process_oauth_exchange(w->db, j);
    if (j->type == OCD_JOB_OAUTH_REFRESH)   return ocd_dbw_process_oauth_refresh(w->db, j);
    if (j->type == OCD_JOB_OAUTH_LOOKUP)    return ocd_dbw_process_oauth_lookup(w->db, j);
    if (j->type == OCD_JOB_OAUTH_LIST)      return ocd_dbw_process_oauth_list(w->db, j);
    if (j->type == OCD_JOB_OAUTH_REVOKE)    return ocd_dbw_process_oauth_revoke(w->db, j);
    if (j->type == OCD_JOB_OUTWH_CREATE)   return ocd_dbw_process_owh_create(w, j);
    if (j->type == OCD_JOB_OUTWH_LIST)     return ocd_dbw_process_owh_list(w->db, j);
    if (j->type == OCD_JOB_OUTWH_SET)      return ocd_dbw_process_owh_set(w->db, j);
    if (j->type == OCD_JOB_OUTWH_DELETE)   return ocd_dbw_process_owh_delete(w->db, j);
    if (j->type == OCD_JOB_OUTWH_TAKE)     return ocd_dbw_process_owh_take(w->db, j);
    if (j->type == OCD_JOB_OUTWH_DONE)     return ocd_dbw_process_owh_done(w->db, j);
    if (j->type == OCD_JOB_REMOVE_CHANNEL) return ocd_dbw_process_remove_channel(w->db, j);
    if (j->type == OCD_JOB_OPEN_DM)        return ocd_dbw_process_open_dm(w->db, j);
    if (j->type == OCD_JOB_E2E_CLOSE)      return ocd_dbw_process_e2e_close(w->db, j);
    if (j->type == OCD_JOB_OPEN_GROUP_DM) return ocd_dbw_process_open_group_dm(w->db, j);
    if (j->type == OCD_JOB_ADD_TO_DM) return ocd_dbw_process_add_to_dm(w->db, j);
    if (j->type == OCD_JOB_ADD_EMOJI)      return ocd_dbw_process_add_emoji(w->db, j);
    if (j->type == OCD_JOB_DELETE_EMOJI)   return ocd_dbw_process_delete_emoji(w->db, j);
    if (j->type == OCD_JOB_RENAME_EMOJI)   return ocd_dbw_process_rename_emoji(w->db, j);
    if (j->type == OCD_JOB_CREATE_GROUP)   return ocd_dbw_process_create_group(w->db, j);
    if (j->type == OCD_JOB_UPDATE_GROUP)   return ocd_dbw_process_update_group(w->db, j);
    if (j->type == OCD_JOB_DELETE_GROUP)   return ocd_dbw_process_delete_group(w->db, j);
    if (j->type == OCD_JOB_GROUP_ADD_MEMBERS)    return ocd_dbw_process_group_members(w->db, j, 1);
    if (j->type == OCD_JOB_GROUP_REMOVE_MEMBERS) return ocd_dbw_process_group_members(w->db, j, 0);
    if (j->type == OCD_JOB_CHANNEL_ADD_GROUP)    return ocd_dbw_process_channel_group(w->db, j, 1);
    if (j->type == OCD_JOB_CHANNEL_REMOVE_GROUP) return ocd_dbw_process_channel_group(w->db, j, 0);
    if (j->type == OCD_JOB_INVITE_USER)    return ocd_dbw_process_invite_user(w, j);
    if (j->type == OCD_JOB_FIRE_SCHEDULED)    return ocd_dbw_process_fire_scheduled(w->db, j);
    if (j->type == OCD_JOB_FIRE_REMINDERS)    return ocd_dbw_process_fire_reminders(w->db, j);
    if (j->type == OCD_JOB_SET_REMINDER)      return ocd_dbw_process_set_reminder(w->db, j);
    if (j->type == OCD_JOB_RECAP_SET)         return ocd_dbw_process_recap_set(w->db, j);
    if (j->type == OCD_JOB_RECAP_GET)         return ocd_dbw_process_recap_get(w->db, j);
    if (j->type == OCD_JOB_RECAP_DUE)         return ocd_dbw_process_recap_due(w->db, j);
    if (j->type == OCD_JOB_EMAIL_DUE)         return ocd_dbw_process_email_due(w->db, j);
    if (j->type == OCD_JOB_EMAIL_DONE)        return ocd_dbw_process_email_done(w->db, j);
    if (j->type == OCD_JOB_SET_EMAIL_PREFS)   return ocd_dbw_process_set_email_prefs(w->db, j);
    if (j->type == OCD_JOB_EMAIL_LINK)        return ocd_dbw_process_email_link(w->db, j);
    if (j->type == OCD_JOB_MAIL_ADDRESS)      return ocd_dbw_process_mail_address(w->db, j);
    if (j->type == OCD_JOB_MAIL_OPEN)         return ocd_dbw_process_mail_open(w->db, j);
    if (j->type == OCD_JOB_MAIL_POST)         return ocd_dbw_process_mail_post(w->db, j);
    if (j->type == OCD_JOB_EXPIRE_MUTES)      return ocd_dbw_process_expire_mutes(w->db, j);
    if (j->type == OCD_JOB_SCHEDULE)          return ocd_dbw_process_schedule(w->db, j);
    if (j->type == OCD_JOB_LIST_SCHEDULED)    return ocd_dbw_process_list_scheduled(w->db, j);
    if (j->type == OCD_JOB_CANCEL_SCHEDULED)  return ocd_dbw_process_cancel_scheduled(w->db, j);
    if (j->type == OCD_JOB_UPDATE_SCHEDULED)  return ocd_dbw_process_update_scheduled(w->db, j);
    if (j->type == OCD_JOB_SET_DRAFT)      return ocd_dbw_process_set_draft(w->db, j);
    if (j->type == OCD_JOB_LIST_DRAFTS)    return ocd_dbw_process_list_drafts(w->db, j);
    if (j->type == OCD_JOB_SET_FILE_FOLDER)  return ocd_dbw_process_set_file_folder(w->db, j);
    if (j->type == OCD_JOB_FILE_FOLDER_ITEM) return ocd_dbw_process_file_folder_item(w->db, j);
    if (j->type == OCD_JOB_SET_CHANNEL_FEED) return ocd_dbw_process_set_channel_feed(w->db, j);
    if (j->type == OCD_JOB_FEEDS_DUE)      return ocd_dbw_process_feeds_due(w->db, j);
    if (j->type == OCD_JOB_FEED_STORE)     return ocd_dbw_process_feed_store(w->db, j);
    if (j->type == OCD_JOB_REMOVE_USER)    return ocd_dbw_process_remove_user(w->db, j);
    if (j->type == OCD_JOB_REDEEM)         return ocd_dbw_process_redeem(w, j);
    if (j->type == OCD_JOB_REACT)          return ocd_dbw_process_react(w->db, j);
    if (j->type == OCD_JOB_VOTE)           return ocd_dbw_process_vote(w->db, j);
    if (j->type == OCD_JOB_EDIT_POLL)      return ocd_dbw_process_edit_poll(w->db, j);
    if (j->type == OCD_JOB_PIN)            return ocd_dbw_process_pin(w->db, j);
    if (j->type == OCD_JOB_UPDATE_CHANNEL) return ocd_dbw_process_update_channel(w->db, j);
    if (j->type == OCD_JOB_CHANNEL_ADD_MANAGER)    return ocd_dbw_process_channel_manager(w->db, j, 1);
    if (j->type == OCD_JOB_CHANNEL_REMOVE_MANAGER) return ocd_dbw_process_channel_manager(w->db, j, 0);
    if (j->type == OCD_JOB_SAVE_ITEM)      return ocd_dbw_process_save_item(w->db, j);
    if (j->type == OCD_JOB_SET_TODO)       return ocd_dbw_process_set_todo(w->db, j);
    if (j->type == OCD_JOB_EDIT_SNIPPET)   return ocd_dbw_process_edit_snippet(w->db, j);
    if (j->type == OCD_JOB_SET_COLLAPSED)  return ocd_dbw_process_set_collapsed(w->db, j);
    if (j->type == OCD_JOB_FIND_AT_TIME)   return ocd_dbw_process_find_at_time(w->db, j);
    if (j->type == OCD_JOB_MOVE_MESSAGE)   return ocd_dbw_process_move_message(w->db, j);
    if (j->type == OCD_JOB_TODO_ADD || j->type == OCD_JOB_TODO_MARK || j->type == OCD_JOB_TODO_RENAME)
        return ocd_dbw_process_todo(w->db, j);
    /* On the WRITER because it stamps the seen watermark; the read half would
     * otherwise be a reader job with a write in it. */
    if (j->type == OCD_JOB_LIST_ACTIVITY)  return ocd_dbw_process_list_activity(w->db, j);
    if (j->type == OCD_JOB_SEND_REPLY)     return ocd_dbw_process_send_reply(w->db, j);
    if (j->type == OCD_JOB_SETUP_INVITE)   return ocd_dbw_process_setup_invite(w->db, j);
    if (j->type == OCD_JOB_CLIENT_ACK)     return ocd_dbw_process_client_ack(w->db, j);
    if (j->type == OCD_JOB_MARK_ALL_READ)  return ocd_dbw_process_mark_all_read(w->db, j);
    if (j->type == OCD_JOB_LOAD_IDENTITY)  return ocd_dbw_process_load_identity(w->db, j);
    if (j->type == OCD_JOB_STORE_IDENTITY) return ocd_dbw_process_store_identity(w->db, j);
    if (j->type == OCD_JOB_LOAD_TLS_STATE) return ocd_dbw_process_load_tls_state(w->db, j);
    if (j->type == OCD_JOB_STORE_ACME_ACCOUNT || j->type == OCD_JOB_STORE_TLS_CERT) return ocd_dbw_process_store_tls(w->db, j);
    if (j->type == OCD_JOB_ALERT_RAISE || j->type == OCD_JOB_ALERT_CLEAR) return ocd_dbw_process_alert(w->db, j);
    if (j->type == OCD_JOB_ALERT_ACK) return ocd_dbw_process_alert_ack(w->db, j);
    if (j->type == OCD_JOB_LOAD_ENROLLMENT)  return ocd_dbw_process_load_enrollment(w->db, j);
    if (j->type == OCD_JOB_STORE_ENROLLMENT) return ocd_dbw_process_store_enrollment(w->db, j);
    if (j->type == OCD_JOB_WELCOME_GENERAL)  return ocd_dbw_process_welcome_general(w->db, j);
    if (j->type == OCD_JOB_SEED_DEMO)        return ocd_dbw_process_seed_demo(w->db, j);
    if (j->type == OCD_JOB_ATTACH_CREATE)   return ocd_dbw_process_attach_create(w->db, j);
    if (j->type == OCD_JOB_ATTACH_FINALIZE) return ocd_dbw_process_attach_finalize(w->db, j);
    if (j->type == OCD_JOB_ATTACH_MEDIA_SET) return ocd_dbw_process_attach_media_set(w->db, j);
    if (j->type == OCD_JOB_SET_ALT_TEXT)     return ocd_dbw_process_set_alt_text(w->db, j);
    if (j->type == OCD_JOB_CREATE_WEBHOOK)  return ocd_dbw_process_create_webhook(w->db, j);
    if (j->type == OCD_JOB_REVOKE_INVITE)     return ocd_dbw_process_revoke_invite(w->db, j);
    if (j->type == OCD_JOB_SET_WEBHOOK_STATE) return ocd_dbw_process_set_webhook_state(w->db, j);
    if (j->type == OCD_JOB_ROTATE_WEBHOOK)    return ocd_dbw_process_rotate_webhook(w->db, j);
    if (j->type == OCD_JOB_WEBHOOK_POST)    return ocd_dbw_process_webhook_post(w->db, j);
    if (j->type == OCD_JOB_CALL_START)      return ocd_dbw_process_call_start(w->db, j);
    if (j->type == OCD_JOB_CALL_LOG)        return ocd_dbw_process_call_log(w->db, j);
    if (j->type == OCD_JOB_CALL_DELETE)     return ocd_dbw_process_call_delete(w->db, j);
    if (j->type == OCD_JOB_CALL_TRANSCRIPT) return ocd_dbw_process_call_transcript(w->db, j);
    if (j->type == OCD_JOB_TRANSCRIPT_POST) return ocd_dbw_process_transcript_post(w->db, j);
    if (j->type == OCD_JOB_WIDGET_SESSION) return ocd_dbw_process_widget_session(w->db, j);
    if (j->type == OCD_JOB_WIDGET_POLL)    return ocd_dbw_process_widget_poll(w->db, j);
    if (j->type == OCD_JOB_WIDGET_OPEN)    return ocd_dbw_process_widget_open(w->db, j);
    if (j->type == OCD_JOB_WIDGET_EMAIL)   return ocd_dbw_process_widget_email(w->db, j);
    if (j->type == OCD_JOB_WIDGET_VOUCHED) return ocd_dbw_process_widget_vouched(w->db, j);
    if (j->type == OCD_JOB_CREATE_SEARCH_CHANNEL) return ocd_dbw_process_create_search_channel(w->db, j);
    if (j->type == OCD_JOB_SET_SEARCH_QUERY)      return ocd_dbw_process_set_search_query(w->db, j);
    if (j->type == OCD_JOB_RECORDING_START) return ocd_dbw_process_recording_start(w->db, j);
    if (j->type == OCD_JOB_RECORDING_STOP)  return ocd_dbw_process_recording_stop(w->db, j);
    if (j->type == OCD_JOB_RECORDING_DONE)  return ocd_dbw_process_recording_done(w->db, j);
    if (j->type == OCD_JOB_DELETE_WEBHOOK)  return ocd_dbw_process_delete_webhook(w->db, j);
    if (j->type == OCD_JOB_SET_NOTIFY_PREF) return ocd_dbw_process_set_notify_pref(w->db, j);
    if (j->type == OCD_JOB_SET_CHANNEL_THREAD_FOLLOW) return ocd_dbw_process_set_channel_thread_follow(w->db, j);
    if (j->type == OCD_JOB_SET_MUTE)        return ocd_dbw_process_set_mute(w->db, j);
    if (j->type == OCD_JOB_SET_CLOSED)      return ocd_dbw_process_set_closed(w->db, j);
    if (j->type == OCD_JOB_SET_NOTIFY_DEFAULT) return ocd_dbw_process_set_notify_default(w->db, j);
    if (j->type == OCD_JOB_SET_STATUS)      return ocd_dbw_process_set_status(w->db, j);
    if (j->type == OCD_JOB_SET_PROFILE)     return ocd_dbw_process_set_profile(w->db, j);
    if (j->type == OCD_JOB_SET_PROFILE_FIELD)       return ocd_dbw_process_set_profile_field(w->db, j);
    if (j->type == OCD_JOB_SET_LINKIFIER)           return ocd_dbw_process_set_linkifier(w->db, j);
    if (j->type == OCD_JOB_SET_PROFILE_FIELD_VALUE) return ocd_dbw_process_set_profile_field_value(w->db, j);
    if (j->type == OCD_JOB_SET_OUT_OF_OFFICE) return ocd_dbw_process_set_out_of_office(w->db, j);
    if (j->type == OCD_JOB_SET_EMAIL)       return ocd_dbw_process_set_email(w->db, j);
    if (j->type == OCD_JOB_SET_AVATAR)      return ocd_dbw_process_set_avatar(w->db, j);
    if (j->type == OCD_JOB_DEACTIVATE_SELF) return ocd_dbw_process_deactivate_self(w->db, j);
    if (j->type == OCD_JOB_SET_READ_CURSOR) return ocd_dbw_process_set_read_cursor(w->db, j);
    if (j->type == OCD_JOB_LIST_THREADS)    return ocd_dbw_process_list_threads(w->db, j);
    if (j->type == OCD_JOB_SET_THREAD_FOLLOW) return ocd_dbw_process_set_thread_follow(w->db, j);
    if (j->type == OCD_JOB_MARK_THREAD_READ)  return ocd_dbw_process_mark_thread_read(w->db, j);
    if (j->type == OCD_JOB_SET_SCHEDULE)    return ocd_dbw_process_set_schedule(w->db, j);
    if (j->type == OCD_JOB_SET_KEYWORDS)    return ocd_dbw_process_set_keywords(w->db, j);
    if (j->type == OCD_JOB_SET_PRIORITY)    return ocd_dbw_process_set_priority(w->db, j);
    if (j->type == OCD_JOB_SET_USER_MUTE)   return ocd_dbw_process_set_user_mute(w->db, j);
    if (j->type == OCD_JOB_SET_SEARCH_EXCLUDE) return ocd_dbw_process_set_search_exclude(w->db, j);
    if (j->type == OCD_JOB_SET_BLOCK)       return ocd_dbw_process_set_block(w->db, j);
    if (j->type == OCD_JOB_SET_DM_PRIVACY)  return ocd_dbw_process_set_dm_privacy(w->db, j);
    if (j->type == OCD_JOB_SET_SNOOZE)      return ocd_dbw_process_set_snooze(w->db, j);
    if (j->type == OCD_JOB_SET_TZ_OFFSET)   return ocd_dbw_process_set_tz_offset(w->db, j);
    if (j->type == OCD_JOB_READ_RECEIPTS)   return ocd_dbw_process_read_receipts(w->db, j);
    if (j->type == OCD_JOB_REGISTER_DEVICE_TOKEN)   return ocd_dbw_process_register_device_token(w->db, j);
    if (j->type == OCD_JOB_UNREGISTER_DEVICE_TOKEN) return ocd_dbw_process_unregister_device_token(w->db, j);
    if (j->type == OCD_JOB_PRUNE_DEVICE_TOKEN)      return ocd_dbw_process_prune_device_token(w->db, j);
    if (j->type == OCD_JOB_SET_CLIENT_SETTING) return ocd_dbw_process_set_client_setting(w->db, j);
    if (j->type == OCD_JOB_SET_DISPLAY_NAME)   return ocd_dbw_process_set_display_name(w->db, j);
    if (j->type == OCD_JOB_STORAGE_MAINT)      return ocd_dbw_process_storage_maint(w->db, j);
    return NULL;
}

/* The workspace's own sender (SCHEMA.md §3be): its user id, made the first
 * time it is needed. No credential and no identity, so nothing signs in as
 * it. 0 if it could not be made. */
uint64_t ocd_dbw_workspace_sender(sqlite3 *db) {
    sqlite3_stmt *st = NULL;
    uint64_t id = 0;
    sqlite3_prepare_v2(db, "SELECT id FROM users WHERE is_system=1 ORDER BY id LIMIT 1;", -1, &st, NULL);
    if (sqlite3_step(st) == SQLITE_ROW) id = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    if (id) return id;
    sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO users(subject, display_name, role, created_at_ms, is_system) "
                           "VALUES('system:workspace', 'Workspace', 'member', ?1, 1);", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)dbw_now_ms());
    sqlite3_step(st);
    sqlite3_finalize(st);
    sqlite3_prepare_v2(db, "SELECT id FROM users WHERE subject='system:workspace' AND is_system=1;", -1, &st, NULL);
    if (sqlite3_step(st) == SQLITE_ROW) id = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    g_sender_made = id;
    return id;
}

/* Post `body` in `channel_id` as the workspace's own sender, inside the
 * caller's transaction when there is one, and queue it for the members
 * connected. It is stored without mentions: a notice notifies nobody, and no
 * unread count includes it. The message id, or 0. */
uint64_t ocd_dbw_notice_post(sqlite3 *db, uint64_t channel_id, const char *body, size_t len) {
    return ocd_dbw_notice_post_as(db, channel_id, NULL, body, len);
}

/* As ocd_dbw_notice_post, under `name` in place of the workspace's (a feed's
 * title, REQ-403) when it is not NULL. */
uint64_t ocd_dbw_notice_post_as(sqlite3 *db, uint64_t channel_id, const char *name, const char *body, size_t len) {
    uint64_t sys = ocd_dbw_workspace_sender(db);
    if (!sys || !channel_id || !body) return 0;
    if (len > OCW_MAX_BODY_SIZE) len = (size_t)ocd_dbw_utf8_prefix_len(body, OCW_MAX_BODY_SIZE);
    uint64_t ts = dbw_now_ms();
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "INSERT INTO messages(channel_id, author_id, body, created_at_ms, author_name) VALUES(?,?,?,?,?);",
                       -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)sys);
    sqlite3_bind_blob(st, 3, body, (int)len, SQLITE_STATIC);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)ts);
    if (name && name[0]) sqlite3_bind_text(st, 5, name, -1, SQLITE_TRANSIENT);
    else                 sqlite3_bind_null(st, 5);
    int ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return 0;
    uint64_t mid = (uint64_t)sqlite3_last_insert_rowid(db);
    ocd_dbres *r = calloc(1, sizeof *r);
    if (r) {
        r->type = OCD_RES_NOTICE;
        r->author_name = (name && name[0]) ? strdup(name) : NULL;
        r->message_id = mid;
        r->channel_id = channel_id;
        r->author_id = sys;
        r->server_time = ts;
        r->body = malloc(len ? len : 1);
        if (r->body) { memcpy(r->body, body, len); r->body_len = len; }
        r->broadcast_stored = ocd_dbw_broadcast_stored(db, mid);
        ocd_dbw_append_action(db, r, mid, channel_id, 1);
        ocd_dbw_load_members(db, channel_id, r);
        ocd_dbw_also(r);
    }
    return mid;
}

/* `r` delivered after the job's own answer, as the notices it posted are. */
void ocd_dbw_also(ocd_dbres *r) {
    ocd_dbres **tail = &g_notices;
    while (*tail) tail = &(*tail)->next;
    *tail = r;
}

/* The DM between the workspace's own sender and `uid`, made if need be; 0 if
 * it cannot be. */
static uint64_t workspace_dm_with(sqlite3 *db, uint64_t uid) {
    uint64_t sys = ocd_dbw_workspace_sender(db), cid = 0;
    if (!sys || !uid || sys == uid) return 0;
    char key[48];
    snprintf(key, sizeof key, "%llu,%llu", (unsigned long long)(sys < uid ? sys : uid),
             (unsigned long long)(sys < uid ? uid : sys));
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO channels(kind,name,is_public,created_at_ms,dm_key) "
                           "VALUES('dm',NULL,0,?1,?2);", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)dbw_now_ms());
    sqlite3_bind_text(st, 2, key, -1, SQLITE_TRANSIENT);
    sqlite3_step(st);
    sqlite3_finalize(st);
    sqlite3_prepare_v2(db, "SELECT id FROM channels WHERE kind='dm' AND dm_key=?1;", -1, &st, NULL);
    sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) == SQLITE_ROW) cid = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    if (cid) { ocd_dbw_add_membership(db, cid, sys); ocd_dbw_add_membership(db, cid, uid); }
    return cid;
}

/* Run `stmt` in a transaction of its own unless the caller is already in one. */
#define NOTICE_TXN(db, stmt) do { \
        int own_txn_ = sqlite3_get_autocommit(db); \
        if (own_txn_) sqlite3_exec((db), "BEGIN;", NULL, NULL, NULL); \
        stmt; \
        if (own_txn_) sqlite3_exec((db), "COMMIT;", NULL, NULL, NULL); \
    } while (0)

static void notice_vpost(sqlite3 *db, uint64_t channel_id, uint64_t dm_user, const char *fmt, va_list ap) {
    char body[1024];
    int n = vsnprintf(body, sizeof body, fmt, ap);
    if (n <= 0) return;
    size_t len = (size_t)n < sizeof body ? (size_t)n : sizeof body - 1;
    NOTICE_TXN(db, {
        uint64_t cid = dm_user ? workspace_dm_with(db, dm_user) : channel_id;
        if (cid) ocd_dbw_notice_post(db, cid, body, len);
    });
}

/* A notice in `channel_id` (OPENCHIME_NOTICE_CHANNEL_CHANGES). */
void ocd_dbw_notice_channel(sqlite3 *db, uint64_t channel_id, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    notice_vpost(db, channel_id, 0, fmt, ap);
    va_end(ap);
}

/* The public, unarchived channel `name` names (a leading # allowed), or 0. */
static uint64_t notice_target(sqlite3 *db, const char *name) {
    if (!name) return 0;
    while (*name == ' ' || *name == '#') name++;
    if (!*name) return 0;
    sqlite3_stmt *st = NULL;
    uint64_t cid = 0;
    sqlite3_prepare_v2(db, "SELECT id FROM channels WHERE kind='channel' AND name=?1 AND is_public=1 "
                           "AND archived_at_ms IS NULL;", -1, &st, NULL);
    sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) == SQLITE_ROW) cid = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return cid;
}

/* A notice in the channel a variable names (OPENCHIME_NOTICE_MEMBER_JOINED,
 * _CHANNEL_CREATED); nothing when it is empty or names no such channel. */
void ocd_dbw_notice_named(sqlite3 *db, const char *channel_name, const char *fmt, ...) {
    uint64_t cid = notice_target(db, channel_name);
    if (!cid) return;
    va_list ap;
    va_start(ap, fmt);
    notice_vpost(db, cid, 0, fmt, ap);
    va_end(ap);
}

/* A notice to one person, in their DM with the workspace. */
void ocd_dbw_notice_person(sqlite3 *db, uint64_t user_id, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    notice_vpost(db, 0, user_id, fmt, ap);
    va_end(ap);
}

/* A variable naming a channel that is none, said once at start. */
static void notice_report(sqlite3 *db) {
    static const struct { const char *var; size_t off; } V[] = {
        { "OPENCHIME_NOTICE_MEMBER_JOINED", offsetof(ocd_config, notice_member_joined) },
        { "OPENCHIME_NOTICE_CHANNEL_CREATED", offsetof(ocd_config, notice_channel_created) },
    };
    for (size_t i = 0; i < sizeof V / sizeof V[0]; i++) {
        const char *v = *(const char *const *)((const char *)ocd_config_get() + V[i].off);
        if (v && v[0] && !notice_target(db, v))
            fprintf(stderr, "openchimed: %s: no public channel named %s; nothing is posted\n", V[i].var, v);
    }
}

/* The welcome a new member is sent (OPENCHIME_WELCOME_MESSAGE): the text as it
 * is when they join, in a DM from the workspace's own sender. Unset sends
 * nothing. `\n` in the value is a line break, since one line is what a
 * variable holds. */
static void send_welcome(sqlite3 *db, uint64_t uid) {
    const char *text = ocd_config_get()->welcome_message;
    if (!text || !*text || !uid) return;
    size_t tl = strlen(text);
    char *body = malloc(tl + 1);
    if (!body) return;
    size_t n = 0;
    for (size_t i = 0; i < tl; i++) {
        if (text[i] == '\\' && text[i + 1] == 'n') { body[n++] = '\n'; i++; }
        else body[n++] = text[i];
    }
    body[n] = '\0';
    NOTICE_TXN(db, {
        uint64_t cid = workspace_dm_with(db, uid);
        if (cid) ocd_dbw_notice_post(db, cid, body, n);
    });
    free(body);
}

/* One write job: processed, the notices and roster rows it caused added to its
 * answer, and the answer queued. On the writer thread, or the caller's in the
 * inline mode. */
static void writer_job(ocd_dbwriter *w, ocd_job *j) {
    w->auth_deferred = 0;
    ocd_dbw_joined_uid = 0;
    g_notices = NULL;
    g_sender_made = 0;
    ocd_dbres *r = process_write(w, j);
    /* A new member joins the workspace's default channels, whichever way
     * their account was made (OPENCHIME_DEFAULT_CHANNELS). */
    if (ocd_dbw_joined_uid) join_default_channels(w->db, ocd_dbw_joined_uid, 0);
    /* And is sent the workspace's welcome, as it reads now; and the
     * workspace says they joined, where it is told to. */
    if (ocd_dbw_joined_uid) {
        ocd_dbw_owh_user_event(w->db, ocd_dbw_joined_uid, "team_join");
        send_welcome(w->db, ocd_dbw_joined_uid);
        char *who = ocd_dbw_audit_name_of(w->db, ocd_dbw_joined_uid);
        ocd_dbw_notice_named(w->db, ocd_config_get()->notice_member_joined, "@%s joined the workspace.",
                     who ? who : "someone");
        free(who);
    }
    /* A sender made just now is told to everyone first (USER_LIST, flagged),
     * so no client takes its first notice for a person's message. */
    if (g_sender_made) {
        ocd_dbres *ro = calloc(1, sizeof *ro);
        if (ro) {
            ro->type = OCD_RES_ROSTER_ROW;
            ocd_dbw_user_rows(w->db, g_sender_made, ro);
            ro->joined = ro->n_ulist != 0;
            ro->next = g_notices;
            g_notices = ro;
        }
    }
    /* The notices the job posted ride on its answer. */
    if (g_notices) {
        if (r) { ocd_dbres *t = r; while (t->next) t = t->next; t->next = g_notices; }
        else r = g_notices;
        g_notices = NULL;
    }
    /* Joined while receipts are off: marked, as everyone was at start. */
    if (ocd_dbw_joined_uid && ocd_config_get()->read_receipts != 0) {
        sqlite3_stmt *rs = NULL;
        sqlite3_prepare_v2(w->db, "UPDATE users SET receipts_since_ms = -1 WHERE id=?1;", -1, &rs, NULL);
        sqlite3_bind_int64(rs, 1, (sqlite3_int64)ocd_dbw_joined_uid);
        sqlite3_step(rs);
        sqlite3_finalize(rs);
    }
    /* A member who did not exist before this job: their roster row rides on
     * its result, for everyone connected, whatever the job answers. */
    if (ocd_dbw_joined_uid && r && !r->ulist) {
        ocd_dbw_user_rows(w->db, ocd_dbw_joined_uid, r);
        r->joined = r->n_ulist != 0;
        sqlite3_stmt *ib = NULL;
        if (r->joined && sqlite3_prepare_v2(w->db, "SELECT COALESCE(invited_by,0) FROM users WHERE id=?1;", -1, &ib, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(ib, 1, (sqlite3_int64)ocd_dbw_joined_uid);
            if (sqlite3_step(ib) == SQLITE_ROW) r->joined_inviter = (uint64_t)sqlite3_column_int64(ib, 0);
        }
        sqlite3_finalize(ib);
    }
    for (ocd_dbres *q = r; q; q = q->next) q->gen = j->gen;
    uint64_t done_conn = j->conn_id;
    int done = !w->auth_deferred, counted = done && j->counted;
    if (done) ocd_dbw_job_free(j);   /* else the auth pool has it (ocd_dbw_process_auth) */
    push_result_done(w, r, done_conn, counted);
    maybe_prune_idem(w);
}

static void *writer_loop(void *arg) {
    ocd_dbwriter *w = (ocd_dbwriter *)arg;
    for (;;) {
        pthread_mutex_lock(&w->mu);
        while (!w->stop && (!w->jobs_head || (w->hold & OCD_DBW_HOLD_WRITER)))
            pthread_cond_wait(&w->cv, &w->mu);
        if (w->stop && !w->jobs_head) { pthread_mutex_unlock(&w->mu); break; }
        ocd_job *j = w->jobs_head;
        w->jobs_head = j->next;
        if (!w->jobs_head) w->jobs_tail = NULL;
        pthread_mutex_unlock(&w->mu);
        writer_job(w, j);
    }
    return NULL;
}

static void auth_read_credential(ocd_dbwriter *w, sqlite3 *rdb, ocd_job *j);

/* One read job, on its reader's connection, its answer queued. */
static void reader_job(db_reader *rd, ocd_job *j) {
    ocd_dbwriter *w = rd->w;
    if (j->type == OCD_JOB_AUTH) {
        auth_read_credential(w, rd->rdb, j);   /* a password's credential (ocd_dbw_process_auth) */
        return;
    }
    ocd_dbres *r = process_read(rd->rdb, j);
    for (ocd_dbres *q = r; q; q = q->next) q->gen = j->gen;
    uint64_t done_conn = j->conn_id;
    int counted = j->counted;
    ocd_dbw_job_free(j);
    push_result_done(w, r, done_conn, counted);
}

static void *reader_loop(void *arg) {
    db_reader *rd = (db_reader *)arg;
    ocd_dbwriter *w = rd->w;
    for (;;) {
        pthread_mutex_lock(&w->mu);
        while (!w->stop && (!rd->head || (w->hold & OCD_DBW_HOLD_READERS)))
            pthread_cond_wait(&rd->cv, &w->mu);
        if (w->stop && !rd->head) { pthread_mutex_unlock(&w->mu); break; }
        ocd_job *j = rd->head;
        rd->head = j->next;
        if (!rd->head) rd->tail = NULL;
        pthread_mutex_unlock(&w->mu);
        reader_job(rd, j);
    }
    return NULL;
}

/* The auth pool is done with a check: the job goes back to the writer to be
 * finished, CHECKED. A check never made (the pool is stopping) ends here. */
static void auth_checked(ocd_auth_check *chk, void *ctx) {
    ocd_dbwriter *w = ctx;
    ocd_job *j = chk->owner;
    int ok = chk->ok;
    if (chk->derived) {   /* a password change: the new password's key */
        memcpy(j->pw_salt, chk->new_salt, OCD_PW_SALT_LEN);
        memcpy(j->pw_hash, chk->new_hash, OCD_PW_HASH_LEN);
        j->pw_mem = chk->new_mem;
        j->pw_derived = 1;
    }
    ocx_e2e_wipe(chk, sizeof *chk);
    free(chk);
    if (ok < 0) { ocd_dbw_job_free(j); return; }
    j->auth_ok = ok;
    j->auth_stage = OCD_AUTH_STAGE_CHECKED;
    ocd_dbwriter_submit(w, j);
}

/* A reader's part of a page's password check: fetch the credential and its
 * version by the name signed in with and hand the check to the pool; the
 * password page also gets a fresh salt for the new password. No account, or no
 * memory, goes straight back to the writer as a failed check. */
static void auth_read_credential(ocd_dbwriter *w, sqlite3 *rdb, ocd_job *j) {
    ocd_auth_check *chk = calloc(1, sizeof *chk);
    uint64_t uid = 0, version = 0;
    int found = 0;
    if (chk) {
        ocw_slice cred = { (const uint8_t *)j->token, j->token_len }, user, pass;
        if (ocw_parse_local_credential(cred, &user, &pass) == OCW_OK) {
            chk->password = (const char *)pass.ptr;     /* in j->token, which outlives the check */
            chk->pwlen = pass.len;
            found = local_credential(rdb, (const char *)user.ptr, user.len, &uid, chk->salt, sizeof chk->salt,
                                     &chk->slen, &chk->mem, chk->stored, &version);
        }
        /* A change from the password page: the new password's key too, as a
         * signed-in change gets it. */
        if (found && j->web == OCD_WEB_PASSWORD) {
            found = j->pf_new_pw && j->pf_new_pw[0] &&
                    ocd_rand_bytes(chk->new_salt, sizeof chk->new_salt) == 0;
            if (found) {
                chk->new_password = j->pf_new_pw;
                chk->new_pwlen = strlen(j->pf_new_pw);
                chk->new_mem = w->pw_mem;
            }
        }
    }
    /* A name with no account is checked all the same, against a credential no
     * password matches, so the time to answer does not tell which names exist.
     * It is a check against user 0, which no sign-in completes. */
    if (!found && chk && chk->password &&
        ocd_rand_bytes(chk->salt, OCD_PW_SALT_LEN) == 0 && ocd_rand_bytes(chk->stored, sizeof chk->stored) == 0) {
        chk->slen = OCD_PW_SALT_LEN;
        chk->mem = w->pw_mem;
        chk->new_password = NULL;
        uid = 0;
        found = 1;
    }
    if (found) {
        j->auth_uid = uid;
        j->auth_version = version;
        chk->owner = j;
        ocd_authpool_submit(w->auth, chk);
        return;
    }
    free(chk);
    j->auth_ok = 0;
    j->auth_stage = OCD_AUTH_STAGE_CHECKED;
    ocd_dbwriter_submit(w, j);
}

/* Queue `j` on the reader its connection uses, whatever its type. */
void ocd_dbw_submit_to_reader(ocd_dbwriter *w, ocd_job *j) {
    pthread_mutex_lock(&w->mu);
    j->next = NULL;
    db_reader *rd = &w->readers[j->conn_id ? j->conn_id % DB_READERS
                                           : w->next_reader++ % DB_READERS];
    if (rd->tail) rd->tail->next = j; else rd->head = j;
    rd->tail = j;
    pthread_cond_signal(&rd->cv);
    pthread_mutex_unlock(&w->mu);
}

void ocd_dbwriter_hold_auth(ocd_dbwriter *w, int on) { ocd_authpool_hold(w->auth, on); }

size_t ocd_dbwriter_jobs_waiting(ocd_dbwriter *w, int type) {
    size_t n = 0;
    pthread_mutex_lock(&w->mu);
    for (const ocd_job *j = w->jobs_head; j; j = j->next) n += j->type == type;
    for (int i = 0; i < DB_READERS; i++)
        for (const ocd_job *j = w->readers[i].head; j; j = j->next) n += j->type == type;
    pthread_mutex_unlock(&w->mu);
    return n;
}

void ocd_dbwriter_hold(ocd_dbwriter *w, int what) {
    pthread_mutex_lock(&w->mu);
    w->hold = what;
    pthread_cond_broadcast(&w->cv);
    for (int i = 0; i < DB_READERS; i++) pthread_cond_broadcast(&w->readers[i].cv);
    pthread_mutex_unlock(&w->mu);
}

size_t ocd_dbwriter_auth_waiting(ocd_dbwriter *w) { return ocd_authpool_waiting(w->auth); }

void ocd_dbwriter_submit(ocd_dbwriter *w, ocd_job *j) {
    pthread_mutex_lock(&w->mu);
    j->next = NULL;
    /* Counted once, at its first submission: a job back from the auth pool
     * is the same job (ocd_dbwriter_outstanding). */
    if (ocd_config_get()->dev.test_hooks && !j->counted) { j->counted = 1; work_add(w, j->conn_id); }
    if (is_read_job(j->type)) {                 /* route to a reader (ARCH-66) */
        db_reader *rd = &w->readers[j->conn_id ? j->conn_id % DB_READERS
                                               : w->next_reader++ % DB_READERS];
        if (rd->tail) rd->tail->next = j; else rd->head = j;
        rd->tail = j;
        pthread_cond_signal(&rd->cv);
    } else {
        if (w->jobs_tail) w->jobs_tail->next = j; else w->jobs_head = j;
        w->jobs_tail = j;
        pthread_cond_signal(&w->cv);
    }
    pthread_mutex_unlock(&w->mu);
}

#ifdef OC_TEST_SEAMS

/* Every job waiting, done on the calling thread (ocd_dbwriter_seam_run). */
size_t ocd_dbw_run(ocd_dbwriter *w) {
    if (!w || !w->inline_mode) return 0;
    size_t done = 0;
    for (;;) {
        pthread_mutex_lock(&w->mu);
        ocd_job *j = NULL;
        db_reader *rd = NULL;
        if (w->jobs_head && !(w->hold & OCD_DBW_HOLD_WRITER)) {
            j = w->jobs_head;
            w->jobs_head = j->next;
            if (!w->jobs_head) w->jobs_tail = NULL;
        } else if (!(w->hold & OCD_DBW_HOLD_READERS)) {
            for (int i = 0; i < DB_READERS && !j; i++)
                if (w->readers[i].head) {
                    rd = &w->readers[i];
                    j = rd->head;
                    rd->head = j->next;
                    if (!rd->head) rd->tail = NULL;
                }
        }
        pthread_mutex_unlock(&w->mu);
        if (j && rd) reader_job(rd, j);
        else if (j) writer_job(w, j);
        else if (!ocd_authpool_seam_step(w->auth)) break;
        done++;
    }
    return done;
}

int ocd_dbwriter_seam_is_inline(const ocd_dbwriter *w) { return w && w->inline_mode; }

size_t ocd_dbwriter_seam_run(ocd_dbwriter *w) { return ocd_dbw_run(w); }

#else

/* A daemon that ships has no inline mode: there is never work to run here. */
size_t ocd_dbw_run(ocd_dbwriter *w) { (void)w; return 0; }

#endif

/* A blocking helper's wait for its answer: in the inline mode the work is done
 * here, on the calling thread; else a moment passes while the writer does it. */
static void dbw_wait(ocd_dbwriter *w) {
    if (w->inline_mode) ocd_dbw_run(w);
    else usleep(1000);
}

ocd_dbres *ocd_dbwriter_next_result(ocd_dbwriter *w) {
    pthread_mutex_lock(&w->mu);
    ocd_dbres *r = w->res_head;
    if (r) { w->res_head = r->next; if (!w->res_head) w->res_tail = NULL; r->next = NULL; }
    pthread_mutex_unlock(&w->mu);
    return r;
}

int ocd_dbwriter_eventfd(ocd_dbwriter *w) { return w->evfd; }

int ocd_dbwriter_factor_key(ocd_dbwriter *w, uint8_t key[OCD_FACTOR_KEY_LEN]) {
    if (!w || !w->have_factor_key) return -1;
    memcpy(key, w->factor_key, OCD_FACTOR_KEY_LEN);
    return 0;
}

int ocd_dbwriter_configure_oidc(ocd_dbwriter *w, const char *issuer,
                               const char *audience, const char *pubkey_pem,
                               const char *relay_origin) {
    if (!issuer || !audience || !pubkey_pem) return -1;
    free(w->oidc_issuer); free(w->oidc_audience);
    free(w->oidc_pubkey_pem); free(w->oidc_keyset_pem); free(w->relay_origin);
    w->oidc_issuer     = strdup(issuer);
    w->oidc_audience   = strdup(audience);
    w->oidc_pubkey_pem = strdup(pubkey_pem);
    w->relay_origin    = strdup(relay_origin ? relay_origin : "");
    pthread_mutex_lock(&w->keys_mu);
    free(w->oidc_keyset_pem);
    w->oidc_keyset_pem = strdup(pubkey_pem);
    pthread_mutex_unlock(&w->keys_mu);
    if (!w->oidc_keyset_pem) return -1;
    if (!w->seen_jti) w->seen_jti = calloc(1, sizeof *w->seen_jti);
    if (!w->seen_jti) return -1;
    if (!w->oidc_issuer || !w->oidc_audience || !w->oidc_pubkey_pem || !w->relay_origin)
        return -1;
    w->oidc_enabled = 1;
    /* A source is added, not swapped in: which others are on is the caller's to
     * say (ocd_dbwriter_set_local_enabled). */
    w->auth_methods |= OCW_AUTH_OIDC;
    return 0;
}

void ocd_dbwriter_set_relay_keys(ocd_dbwriter *w, const char *fetched_pem) {
    if (!w || !fetched_pem || !w->oidc_pubkey_pem) return;
    size_t a = strlen(w->oidc_pubkey_pem), b = strlen(fetched_pem);
    char *set = malloc(a + 1 + b + 1);
    if (!set) return;
    memcpy(set, w->oidc_pubkey_pem, a);
    if (a) set[a++] = '\n';
    memcpy(set + a, fetched_pem, b + 1);
    pthread_mutex_lock(&w->keys_mu);
    char *old = w->oidc_keyset_pem;
    w->oidc_keyset_pem = set;
    pthread_mutex_unlock(&w->keys_mu);
    free(old);
}

void ocd_dbwriter_set_local_enabled(ocd_dbwriter *w, int on) {
    if (on) w->auth_methods |= OCW_AUTH_LOCAL;
    else    w->auth_methods &= (uint8_t)~OCW_AUTH_LOCAL;
}

const char *ocd_dbwriter_oidc_audience(ocd_dbwriter *w) {
    return w->oidc_audience ? w->oidc_audience : "";
}

/* Registered-user cap (AUTH.md §2, OPENCHIME_MANAGED_MAX_USERS). <=0 means unlimited. Set before
 * serving; read only on the writer thread. */
void ocd_dbwriter_set_max_users(ocd_dbwriter *w, int max_users) {
    w->max_users = max_users > 0 ? max_users : 0;
}

#ifdef OC_TEST_SEAMS
/* Argon2id memory (KiB) for keys the writer makes and the unknown-name check;
 * tests only, which hash with little. Set before serving. */
void ocd_dbwriter_seam_set_pw_mem(ocd_dbwriter *w, uint32_t mem_kib) {
    w->pw_mem = mem_kib ? mem_kib : OCD_PW_MEM_KIB;
}
#endif

#ifdef OC_TEST_SEAMS
/* The failed sign-ins one source may make in the window before it is refused;
 * tests only, which reach it in a few. Set before serving. */
void ocd_dbwriter_seam_set_source_limit(ocd_dbwriter *w, uint32_t max_failures) {
    ocd_ratelimit *rl = ocd_ratelimit_new(max_failures ? max_failures : AUTH_SOURCE_MAX_FAILURES,
                                        AUTH_WINDOW_MS, AUTH_RL_CAPACITY);
    if (!rl) return;
    ocd_ratelimit_free(w->source_rl);
    w->source_rl = rl;
}
#endif

uint8_t ocd_dbwriter_auth_methods(ocd_dbwriter *w) { return w->auth_methods; }

int ocd_dbwriter_local_browser(ocd_dbwriter *w) {
    return (w->auth_methods & OCW_AUTH_LOCAL) && w->local_iss != NULL;
}

int ocd_dbwriter_configure_join_rules(ocd_dbwriter *w, const char *spec,
                                     char *err, size_t errcap) {
    ocd_join_rules *rules = ocd_join_rules_parse(spec, err, errcap);
    if (!rules) return -1;
    ocd_join_rules_free(w->join_rules);
    w->join_rules = rules;
    return 0;
}

void ocd_dbwriter_set_email_link(ocd_dbwriter *w, int any) { w->email_link_any = any != 0; }

void ocd_dbwriter_set_local_mfa(ocd_dbwriter *w, int policy) { w->local_mfa = policy; }

void ocd_dbwriter_set_session_policy(ocd_dbwriter *w, uint64_t ttl_ms, uint64_t idle_ms) {
    (void)w;
    __atomic_store_n(&ocd_dbw_session_ttl_ms, ttl_ms ? ttl_ms : OCD_SESSION_TTL_MS, __ATOMIC_RELAXED);
    __atomic_store_n(&ocd_dbw_session_idle_ms, idle_ms, __ATOMIC_RELAXED);
}

int  ocd_dbwriter_local_mfa(ocd_dbwriter *w) { return w->local_mfa; }

void ocd_dbwriter_set_direct_issuers(ocd_dbwriter *w, const char *const *issuers, int n) {
    w->n_direct_iss = 0;
    for (int i = 0; i < n && i < 4; i++)
        snprintf(w->direct_iss[w->n_direct_iss++], sizeof w->direct_iss[0], "%s", issuers[i]);
}

void ocd_dbwriter_set_factor_key(ocd_dbwriter *w, const uint8_t *key32) {
    w->have_factor_key = key32 != NULL;
    if (key32) memcpy(w->factor_key, key32, OCD_FACTOR_KEY_LEN);
    else memset(w->factor_key, 0, sizeof w->factor_key);
}

const char *ocd_dbwriter_db_path(ocd_dbwriter *w) { return w ? w->db_path : NULL; }

const char *ocd_dbwriter_relay_origin(ocd_dbwriter *w) {
    return w->relay_origin ? w->relay_origin : "";
}

void ocd_dbwriter_set_restore_window_ms(ocd_dbwriter *w, uint64_t ms) {
    pthread_mutex_lock(&w->mu);
    w->restore_window_ms = ms;
    pthread_mutex_unlock(&w->mu);
}

void ocd_dbwriter_set_idem_retention(ocd_dbwriter *w, uint64_t retention_ms,
                                    uint64_t interval_ms) {
    pthread_mutex_lock(&w->mu);
    w->idem_retention_ms = retention_ms;
    w->prune_interval_ms = interval_ms;
    w->last_prune_ms = 0;   /* let the next write prune immediately */
    pthread_mutex_unlock(&w->mu);
}

/* The blocking helpers' next result, past the notices a job posted beside
 * its answer (OCD_RES_NOTICE), which only a live net loop has members to send
 * to. */
static ocd_dbres *sync_next(ocd_dbwriter *w) {
    for (;;) {
        ocd_dbres *r = ocd_dbwriter_next_result(w);
        if (!r || (r->type != OCD_RES_NOTICE && r->type != OCD_RES_ROSTER_ROW)) return r;
        ocd_dbres_free(r);
    }
}

/* Setup-time helper: submit a REGISTER job and block for its result. Intended
 * for bootstrap / test fixtures before the net loop is serving traffic — it
 * consumes one result from the queue, so it must not race a live consumer. */
uint64_t ocd_dbwriter_register_local(ocd_dbwriter *w, const char *username,
                                    const char *password, uint8_t role,
                                    uint32_t mem_kib) {
    ocd_job *j = ocd_job_new(OCD_JOB_REGISTER, 0);
    if (!j || ocd_job_set_register(j, username, password, role, mem_kib) != 0) {
        ocd_dbw_job_free(j);
        return 0;
    }
    ocd_dbwriter_submit(w, j);
    for (int i = 0; i < 3000; i++) {
        ocd_dbres *r = sync_next(w);
        if (r) {
            uint64_t uid = (r->type == OCD_RES_REGISTER_OK) ? r->user_id : 0;
            ocd_dbres_free(r);
            return uid;
        }
        dbw_wait(w);
    }
    return 0;
}

/* Register a push device token (ARCH-85). Submit + block for the ack — setup/test
 * helper (drains one result), not the live path (the net loop submits the job from
 * the client frame and consumes the ack via the normal result dispatch). */
int ocd_dbwriter_register_device_token(ocd_dbwriter *w, uint64_t user_id,
                                      uint8_t platform, const char *token) {
    if (!token || !*token) return 0;
    ocd_job *j = ocd_job_new(OCD_JOB_REGISTER_DEVICE_TOKEN, 0);
    if (!j) return 0;
    j->user_id = user_id;
    j->device_platform = platform;
    j->device_token = strdup(token);
    if (!j->device_token) { ocd_dbw_job_free(j); return 0; }
    ocd_dbwriter_submit(w, j);
    for (int i = 0; i < 3000; i++) {
        ocd_dbres *r = sync_next(w);
        if (r) {
            int ok = (r->type == OCD_RES_DEVICE_TOKEN_OK);
            ocd_dbres_free(r);
            return ok;
        }
        dbw_wait(w);
    }
    return 0;
}

/* Prune a stale token — fire-and-forget (the job returns no result, so this is
 * safe to call from the push worker thread while the net loop consumes results). */
void ocd_dbwriter_prune_device_token(ocd_dbwriter *w, const char *token) {
    if (!token || !*token) return;
    ocd_job *j = ocd_job_new(OCD_JOB_PRUNE_DEVICE_TOKEN, 0);
    if (!j) return;
    j->device_token = strdup(token);
    if (!j->device_token) { ocd_dbw_job_free(j); return; }
    ocd_dbwriter_submit(w, j);
}

/* Setup-time helper (REQ-024): if the tenant has no owner, mint a one-time owner
 * invite and return its raw token via `token_out` (returns 1); returns 0 if an
 * owner already exists or on error. Like register_local, must run before a live
 * result consumer (it drains one result). */
int ocd_dbwriter_setup_invite(ocd_dbwriter *w, uint8_t token_out[OCW_INVITE_TOKEN_LEN]) {
    ocd_job *j = ocd_job_new(OCD_JOB_SETUP_INVITE, 0);
    if (!j) return 0;
    ocd_dbwriter_submit(w, j);
    for (int i = 0; i < 3000; i++) {
        ocd_dbres *r = sync_next(w);
        if (r) {
            int minted = 0;
            if (r->type == OCD_RES_INVITE_OK) {
                memcpy(token_out, r->session_token, OCW_INVITE_TOKEN_LEN);
                minted = 1;
            }
            ocd_dbres_free(r);
            return minted;
        }
        dbw_wait(w);
    }
    return 0;
}

/* Load the persisted TLS identity (ARCH-66b). Returns 1 and heap-allocates the
 * cert/key PEM into the out params (caller frees) if one is stored, else 0.
 * Setup-time only. */
int ocd_dbwriter_load_identity(ocd_dbwriter *w, char **cert_out, char **key_out) {
    *cert_out = NULL; *key_out = NULL;
    ocd_job *j = ocd_job_new(OCD_JOB_LOAD_IDENTITY, 0);
    if (!j) return 0;
    ocd_dbwriter_submit(w, j);
    for (int i = 0; i < 3000; i++) {
        ocd_dbres *r = sync_next(w);
        if (r) {
            int have = 0;
            if (r->type == OCD_RES_IDENTITY && r->cert_pem && r->key_pem) {
                *cert_out = strdup(r->cert_pem);
                *key_out  = strdup(r->key_pem);
                have = (*cert_out && *key_out);
            }
            ocd_dbres_free(r);
            return have;
        }
        dbw_wait(w);
    }
    return 0;
}

/* Persist the TLS identity so it survives a restore onto a new box. Returns 1 on success.
 * Setup-time only. */
int ocd_dbwriter_store_identity(ocd_dbwriter *w, const char *cert_pem, const char *key_pem) {
    ocd_job *j = ocd_job_new(OCD_JOB_STORE_IDENTITY, 0);
    if (!j) return 0;
    j->cert_pem = strdup(cert_pem);
    j->key_pem  = strdup(key_pem);
    if (!j->cert_pem || !j->key_pem) { ocd_dbw_job_free(j); return 0; }
    ocd_dbwriter_submit(w, j);
    for (int i = 0; i < 3000; i++) {
        ocd_dbres *r = sync_next(w);
        if (r) {
            int ok = (r->type == OCD_RES_OK);
            ocd_dbres_free(r);
            return ok;
        }
        dbw_wait(w);
    }
    return 0;
}

/* Load the persisted enrollment identity (ARCH-84). Returns 1 (+ heap
 * privkey/audience/active) if a row exists, else 0. Setup-time only. */
int ocd_dbwriter_load_enrollment(ocd_dbwriter *w, char **privkey_out, char **audience_out, int *active_out) {
    *privkey_out = NULL; *audience_out = NULL; *active_out = 0;
    ocd_job *j = ocd_job_new(OCD_JOB_LOAD_ENROLLMENT, 0);
    if (!j) return 0;
    ocd_dbwriter_submit(w, j);
    for (int i = 0; i < 3000; i++) {
        ocd_dbres *r = sync_next(w);
        if (r) {
            int have = 0;
            if (r->type == OCD_RES_ENROLLMENT && r->enroll_present &&
                r->enroll_privkey && r->enroll_audience) {
                *privkey_out  = strdup(r->enroll_privkey);
                *audience_out = strdup(r->enroll_audience);
                *active_out   = r->enroll_active;
                have = (*privkey_out && *audience_out);
            }
            ocd_dbres_free(r);
            return have;
        }
        dbw_wait(w);
    }
    return 0;
}

/* Persist the enrollment keypair + audience + state (ARCH-84). Returns 1 on success.
 * Setup-time only. */
int ocd_dbwriter_store_enrollment(ocd_dbwriter *w, const char *privkey_pem, const char *audience, int active) {
    ocd_job *j = ocd_job_new(OCD_JOB_STORE_ENROLLMENT, 0);
    if (!j) return 0;
    j->enroll_privkey  = strdup(privkey_pem);
    j->enroll_audience = strdup(audience);
    j->enroll_active   = active;
    if (!j->enroll_privkey || !j->enroll_audience) { ocd_dbw_job_free(j); return 0; }
    ocd_dbwriter_submit(w, j);
    for (int i = 0; i < 3000; i++) {
        ocd_dbres *r = sync_next(w);
        if (r) {
            int ok = (r->type == OCD_RES_OK);
            ocd_dbres_free(r);
            return ok;
        }
        dbw_wait(w);
    }
    return 0;
}

int ocd_dbwriter_load_tls_state(ocd_dbwriter *w, ocd_tls_state *out) {
    memset(out, 0, sizeof *out);
    ocd_job *j = ocd_job_new(OCD_JOB_LOAD_TLS_STATE, 0);
    if (!j) return 0;
    ocd_dbwriter_submit(w, j);
    for (int i = 0; i < 3000; i++) {
        ocd_dbres *r = sync_next(w);
        if (r) {
            int ok = r->type == OCD_RES_TLS_STATE && r->tls_state;
            if (ok) { *out = *r->tls_state; memset(r->tls_state, 0, sizeof *r->tls_state); }
            ocd_dbres_free(r);
            return ok;
        }
        dbw_wait(w);
    }
    return 0;
}

static char *dup_or_null(const char *s) { return s ? strdup(s) : NULL; }

void ocd_dbwriter_store_acme_account(ocd_dbwriter *w, const char *directory, const char *key_pem, const char *url) {
    ocd_job *j = ocd_job_new(OCD_JOB_STORE_ACME_ACCOUNT, 0);
    if (!j) return;
    j->tls_state = calloc(1, sizeof *j->tls_state);
    if (!j->tls_state) { ocd_dbw_job_free(j); return; }
    j->tls_state->acme_directory = dup_or_null(directory);
    j->tls_state->acme_key_pem = dup_or_null(key_pem);
    j->tls_state->acme_url = dup_or_null(url);
    ocd_dbwriter_submit(w, j);
}

void ocd_dbwriter_store_tls_cert(ocd_dbwriter *w, const char *source, const char *names, const char *chain_pem,
                                const char *key_pem, uint64_t issued_ms, uint64_t not_after_ms) {
    ocd_job *j = ocd_job_new(OCD_JOB_STORE_TLS_CERT, 0);
    if (!j) return;
    j->tls_state = calloc(1, sizeof *j->tls_state);
    if (!j->tls_state) { ocd_dbw_job_free(j); return; }
    j->tls_state->source = dup_or_null(source);
    j->tls_state->names = dup_or_null(names);
    j->tls_state->chain_pem = dup_or_null(chain_pem);
    j->tls_state->key_pem = dup_or_null(key_pem);
    j->tls_state->issued_ms = issued_ms;
    j->tls_state->not_after_ms = not_after_ms;
    ocd_dbwriter_submit(w, j);
}

void ocd_dbwriter_alert(ocd_dbwriter *w, const char *key, const char *message) {
    ocd_job *j = ocd_job_new(OCD_JOB_ALERT_RAISE, 0);
    if (!j) return;
    j->alert_key = dup_or_null(key); j->alert_message = dup_or_null(message);
    ocd_dbwriter_submit(w, j);
}

void ocd_dbwriter_alert_clear(ocd_dbwriter *w, const char *key) {
    ocd_job *j = ocd_job_new(OCD_JOB_ALERT_CLEAR, 0);
    if (!j) return;
    j->alert_key = dup_or_null(key);
    ocd_dbwriter_submit(w, j);
}

void ocd_dbwriter_note_enrollment_active(ocd_dbwriter *w, const char *privkey_pem, const char *audience) {
    if (!privkey_pem || !audience) return;
    ocd_job *j = ocd_job_new(OCD_JOB_STORE_ENROLLMENT, 0);
    if (!j) return;
    j->enroll_privkey  = strdup(privkey_pem);
    j->enroll_audience = strdup(audience);
    j->enroll_active   = 1;
    j->enroll_quiet    = 1;
    if (!j->enroll_privkey || !j->enroll_audience) { ocd_dbw_job_free(j); return; }
    ocd_dbwriter_submit(w, j);
}

int ocd_dbwriter_welcome_general(ocd_dbwriter *w, int deployment_mode, const char *workspace_name) {
    if (deployment_mode != OCD_DEPLOY_MANAGED) return 0;   /* self-hosted: #general as ever */
    ocd_job *j = ocd_job_new(OCD_JOB_WELCOME_GENERAL, 0);
    if (!j) return 0;
    j->ch_name = strdup(workspace_name ? workspace_name : "");
    if (!j->ch_name) { ocd_dbw_job_free(j); return 0; }
    ocd_dbwriter_submit(w, j);
    for (int i = 0; i < 3000; i++) {
        ocd_dbres *r = sync_next(w);
        if (r) {
            int wrote = r->type == OCD_RES_OK && r->channel_id == OCD_DEFAULT_CHANNEL;
            ocd_dbres_free(r);
            return wrote;
        }
        dbw_wait(w);
    }
    return 0;
}

void ocd_dbwriter_set_demo(ocd_dbwriter *w, int on) { (void)w; ocd_dbw_demo = on != 0; }

int ocd_dbwriter_seed_demo(ocd_dbwriter *w, const char *workspace_name) {
    ocd_job *j = ocd_job_new(OCD_JOB_SEED_DEMO, 0);
    if (!j) return 0;
    j->ch_name = strdup(workspace_name ? workspace_name : "");
    if (!j->ch_name) { ocd_dbw_job_free(j); return 0; }
    ocd_dbwriter_submit(w, j);
    for (int i = 0; i < 3000; i++) {
        ocd_dbres *r = sync_next(w);
        if (r) {
            int wrote = r->type == OCD_RES_OK && r->channel_id == OCD_DEFAULT_CHANNEL;
            ocd_dbres_free(r);
            return wrote;
        }
        dbw_wait(w);
    }
    return 0;
}

/* The factor key (AUTH.md §8.6), kept in the identity (migration 0064). Its
 * row; else the file it was kept in before, taken in once; else a new one --
 * unless second steps are sealed here, which a new key could never open: then
 * none, and the reason. 0 kept, 2 taken in, 1 made, -1 none. Runs before the
 * threads start, on the writer's connection. */
static int factor_key_settle(ocd_dbwriter *w, const char *file, char *why, size_t cap) {
    sqlite3_stmt *st = NULL;
    int got = 0;
    if (sqlite3_prepare_v2(w->db, "SELECT key FROM ident.factor_key WHERE id=1;", -1, &st, NULL) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW && sqlite3_column_bytes(st, 0) == OCD_FACTOR_KEY_LEN) {
        memcpy(w->factor_key, sqlite3_column_blob(st, 0), OCD_FACTOR_KEY_LEN);
        got = 1;
    }
    sqlite3_finalize(st);
    if (got) return 0;

    int made = 0;
    char ferr[256] = "";
    if (access(file, F_OK) == 0) {
        if (ocd_factor_key_load(file, w->factor_key, ferr, sizeof ferr) != 0) {
            snprintf(why, cap, "%s", ferr);
            return -1;
        }
    } else {
        int sealed = 0;
        if (sqlite3_prepare_v2(w->db, "SELECT 1 FROM local_totp LIMIT 1;", -1, &st, NULL) == SQLITE_OK)
            sealed = sqlite3_step(st) == SQLITE_ROW;
        sqlite3_finalize(st);
        if (sealed) {
            snprintf(why, cap, "it is missing, and second steps sealed under it are kept: a new key could not "
                               "open them -- restore the identity it was kept in");
            return -1;
        }
        if (ocd_rand_bytes(w->factor_key, OCD_FACTOR_KEY_LEN) != 0) {
            snprintf(why, cap, "no random bytes for a new one");
            return -1;
        }
        made = 1;
    }
    int ok = sqlite3_prepare_v2(w->db, "INSERT INTO ident.factor_key(id, key, created_at_ms) VALUES (1,?,?);",
                                -1, &st, NULL) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_blob(st, 1, w->factor_key, OCD_FACTOR_KEY_LEN, SQLITE_STATIC);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)dbw_now_ms());
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st);
    if (!ok) {
        memset(w->factor_key, 0, sizeof w->factor_key);
        snprintf(why, cap, "it could not be kept: %s", sqlite3_errmsg(w->db));
        return -1;
    }
    /* Taken in: the identity is where it is kept now, and a copy left beside
     * the database would be one more place to lose it from. */
    if (!made) unlink(file);
    return made ? 1 : 2;
}

const char *ocd_dbwriter_local_issuer_name(ocd_dbwriter *w) {
    return w && w->local_iss ? ocd_local_issuer_name(w->local_iss) : NULL;
}

#ifdef OC_TEST_SEAMS

char *ocd_dbwriter_seam_mint_token(ocd_dbwriter *w, uint64_t uid, const char *nonce) {
    if (!w || !w->local_iss || !nonce) return NULL;
    return ocd_local_issuer_mint(w->local_iss, uid, nonce, dbw_now_ms() / 1000u);
}

#endif

/* This daemon's issuer for its local accounts (AUTH.md §8.10): the one kept, or
 * a new one, made and kept now. Setup, before any thread runs. */
static int local_issuer_load(ocd_dbwriter *w) {
    char *key = NULL, *iss = NULL;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(w->db, "SELECT key_pem, issuer FROM ident.local_issuer WHERE id=1;", -1, &st, NULL) != SQLITE_OK)
        return -1;
    if (sqlite3_step(st) == SQLITE_ROW) {
        key = strdup((const char *)sqlite3_column_text(st, 0));
        iss = strdup((const char *)sqlite3_column_text(st, 1));
    }
    sqlite3_finalize(st);
    if (!key || !iss) {
        free(key); free(iss);
        if (ocd_local_issuer_generate(&key, &iss) != 0) return -1;
        sqlite3_prepare_v2(w->db, "INSERT INTO ident.local_issuer(id, key_pem, issuer, created_at_ms) VALUES (1,?,?,?);",
                           -1, &st, NULL);
        sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, iss, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)dbw_now_ms());
        int rc = sqlite3_step(st);
        sqlite3_finalize(st);
        if (rc != SQLITE_DONE) { free(key); free(iss); return -1; }
    }
    w->local_iss = ocd_local_issuer_open(key, iss);
    ocx_e2e_wipe(key, strlen(key));
    free(key); free(iss);
    if (!w->seen_jti) w->seen_jti = calloc(1, sizeof *w->seen_jti);
    return w->local_iss && w->seen_jti ? 0 : -1;
}

#ifdef OC_TEST_SEAMS

ocd_dbwriter *ocd_dbwriter_seam_start_inline(const char *path) {
    ocd_dbwriter_boot b;
    memset(&b, 0, sizeof b);
    b.inline_mode = 1;
    return ocd_dbwriter_start_boot(path, &b);
}

#endif

ocd_dbwriter *ocd_dbwriter_start(const char *path) {
    return ocd_dbwriter_start_boot(path, NULL);
}

ocd_dbwriter *ocd_dbwriter_start_boot(const char *path, ocd_dbwriter_boot *b) {
    const char *identity_path = b ? b->identity_path : NULL;
    if (b) { b->too_new = 0; b->factor = -1; b->factor_why[0] = '\0'; }
#ifdef OC_TEST_SEAMS
    int inline_mode = b && b->inline_mode;
#else
    int inline_mode = 0;   /* a daemon that ships always has its threads */
#endif
    ocd_dbwriter *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->db_path = path ? strdup(path) : NULL;
    pthread_mutex_init(&w->keys_mu, NULL);
    w->evfd = -1;
    w->auth_methods = OCW_AUTH_LOCAL | OCW_AUTH_SESSION;  /* local mode by default */
    w->idem_retention_ms = IDEM_RETENTION_MS;
    w->restore_window_ms = RESTORE_WINDOW_MS;
    w->pw_mem = OCD_PW_MEM_KIB;
    w->prune_interval_ms = PRUNE_INTERVAL_MS;
    w->auth_rl   = ocd_ratelimit_new(AUTH_MAX_FAILURES, AUTH_WINDOW_MS, AUTH_RL_CAPACITY);
    w->source_rl = ocd_ratelimit_new(AUTH_SOURCE_MAX_FAILURES, AUTH_WINDOW_MS, AUTH_RL_CAPACITY);
    w->signup_rl = ocd_ratelimit_new(SIGNUP_SOURCE_MAX, SIGNUP_WINDOW_MS, AUTH_RL_CAPACITY);
    w->step_rl   = ocd_ratelimit_new(STEP_MAX_FAILURES, STEP_WINDOW_MS, AUTH_RL_CAPACITY);
    w->local_mfa = OCD_MFA_OPTIONAL;
    if (!w->auth_rl || !w->source_rl || !w->signup_rl || !w->step_rl) {
        ocd_ratelimit_free(w->auth_rl); ocd_ratelimit_free(w->source_rl);
        ocd_ratelimit_free(w->signup_rl); ocd_ratelimit_free(w->step_rl);
        pthread_mutex_destroy(&w->keys_mu);
        free(w->db_path); free(w); return NULL;
    }

    if (sqlite3_open(path, &w->db) != SQLITE_OK) {
        fprintf(stderr, "dbwriter: open %s failed: %s\n", path, sqlite3_errmsg(w->db));
        goto fail;
    }
    /* A replicator beside the daemon (the image's Litestream, ARCH-3) takes the
     * write lock for a moment at each checkpoint: the writer waits it out, as
     * the readers do, rather than failing a commit with SQLITE_BUSY. */
    sqlite3_busy_timeout(w->db, 5000);
    sql_functions(w->db);
    char *err = NULL;
    if (sqlite3_exec(w->db, "PRAGMA journal_mode=WAL; PRAGMA foreign_keys=ON;",
                     NULL, NULL, &err) != SQLITE_OK) {
        fprintf(stderr, "dbwriter: pragma failed: %s\n", err ? err : "?");
        sqlite3_free(err); goto fail;
    }
    /* The box's identity (ARCH-66b): its own file beside the database, attached
     * before migrating so 0064 can move it there, and in WAL so the replicator
     * streams it as it does the database. Without a path, one in memory. */
    if (ocd_migrate_attach_identity(w->db, identity_path, &err) != SQLITE_OK ||
        (identity_path && *identity_path &&
         sqlite3_exec(w->db, "PRAGMA ident.journal_mode=WAL;", NULL, NULL, &err) != SQLITE_OK)) {
        fprintf(stderr, "dbwriter: the identity %s could not be opened: %s\n",
                identity_path && *identity_path ? identity_path : "(memory)", err ? err : "?");
        sqlite3_free(err); goto fail;
    }
    int schema_before = ocd_schema_version(w->db);
    int mrc = ocd_migrate_default(w->db, &err);
    if (mrc == OCD_MIGRATE_TOO_NEW) {
        fprintf(stderr, "dbwriter: %s was written by a newer daemon (schema %d; this one knows up to %d): "
                "refusing to run on it\n", path, schema_before, ocd_migrations[ocd_migrations_count - 1].version);
        if (b) b->too_new = 1;
        goto fail;
    }
    if (mrc != SQLITE_OK) {
        fprintf(stderr, "dbwriter: migration failed: %s\n", err ? err : "?");
        sqlite3_free(err); goto fail;
    }
    if (schema_before < 60) index_mentions(w->db);
    join_default_channels(w->db, 0, 1);   /* a default channel that is not one, said once */
    resolve_pinned_channels(w->db);       /* the pins, as ids clients can find */
    resolve_sidebar_folders(w->db);       /* the workspace's folders, as ids clients can find */
    notice_report(w->db);
    receipts_start(w->db);
    /* An encrypted DM's keys were on its two devices, joined through the daemon
     * that stopped: none still open can go on, so each is closed now, and the
     * maintenance pass removes it a day later (PRIVATE-DM.md). */
    {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(w->db, "UPDATE channels SET archived_at_ms=?1 WHERE e2e=1 AND archived_at_ms IS NULL;",
                               -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)dbw_now_ms());
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
    }
    /* The summary queue outlives the daemon, its connections do not: every
     * request waits again, watched by nobody, and is made and told as a notice
     * (migration 0059). */
    ocd_sum_requeue(w->db);
    /* A call open when the daemon stopped ended then (CALLS.md §1). */
    calls_close_stopped(w->db);
    retention_audit(w->db, ocd_config_get()->retention_days);
    ocd_dbw_legal_hold = ocd_config_get()->legal_hold ? 1 : 0;
    legal_hold_audit(w->db, ocd_dbw_legal_hold);
    if (local_issuer_load(w) != 0) {
        fprintf(stderr, "dbwriter: the local issuer could not be made\n");
        goto fail;
    }
    {   /* What this workspace's exports are signed with, made once. */
        char pem[OCD_EXPORTKEY_PEM];
        if (ocd_exportkey_load(w->db, 1, dbw_now_ms(), pem) != 0) fprintf(stderr, "dbwriter: the export key could not be made: --export has nothing to sign with, and refuses\n");
        ocx_e2e_wipe(pem, sizeof pem);
        /* What signs its app packages (apppkg.h), made once; and the keys
         * trusted for them, read now and not again until the next start. */
        if (ocd_appkey_load(w->db, 1, dbw_now_ms(), pem) != 0) fprintf(stderr, "dbwriter: the app-signing key could not be made: --sign-app has nothing to sign with, and refuses\n");
        ocx_e2e_wipe(pem, sizeof pem);
        if (ocd_apppkg_trust_load(w->db) != 0) fprintf(stderr, "dbwriter: the keys trusted for app packages could not be read\n");
    }
    if (b && b->factor_key_file) {
        b->factor = factor_key_settle(w, b->factor_key_file, b->factor_why, sizeof b->factor_why);
        if (b->factor >= 0) w->have_factor_key = 1;
    }
    w->evfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (w->evfd < 0) { fprintf(stderr, "dbwriter: eventfd failed\n"); goto fail; }

    /* Read-only connections for query jobs (ARCH-66): the same WAL file, opened
     * query_only so they can never write. WAL lets them read concurrently with
     * the writer, and with each other, without blocking it. */
    for (int i = 0; i < DB_READERS; i++) {
        db_reader *rd = &w->readers[i];
        rd->w = w;
        if (sqlite3_open(path, &rd->rdb) != SQLITE_OK) {
            fprintf(stderr, "dbwriter: open read conn failed: %s\n", sqlite3_errmsg(rd->rdb));
            goto fail;
        }
        sqlite3_busy_timeout(rd->rdb, 5000);
        sqlite3_exec(rd->rdb, "PRAGMA query_only=1;", NULL, NULL, NULL);
        sql_functions(rd->rdb);
    }

    pthread_mutex_init(&w->mu, NULL);
    pthread_cond_init(&w->cv, NULL);
    for (int i = 0; i < DB_READERS; i++) pthread_cond_init(&w->readers[i].cv, NULL);
    if (inline_mode) {
        w->inline_mode = 1;
        if (!(w->auth = ocd_authpool_start(0, auth_checked, w))) {
            fprintf(stderr, "dbwriter: auth pool start failed\n");
            goto fail_threads;
        }
        return w;
    }
    if (pthread_create(&w->thread, NULL, writer_loop, w) != 0) {
        fprintf(stderr, "dbwriter: writer thread create failed\n");
        goto fail_threads;
    }
    w->started = 1;
    for (int i = 0; i < DB_READERS; i++) {
        if (pthread_create(&w->readers[i].th, NULL, reader_loop, &w->readers[i]) != 0) {
            fprintf(stderr, "dbwriter: reader thread create failed\n");
            goto fail_threads;
        }
        w->readers[i].started = 1;
    }
    if (!(w->auth = ocd_authpool_start(AUTH_THREADS, auth_checked, w))) {
        fprintf(stderr, "dbwriter: auth pool start failed\n");
        goto fail_threads;
    }
    return w;

fail_threads:
    pthread_mutex_lock(&w->mu);
    w->stop = 1;
    pthread_cond_signal(&w->cv);
    for (int i = 0; i < DB_READERS; i++) pthread_cond_signal(&w->readers[i].cv);
    pthread_mutex_unlock(&w->mu);
    if (w->started) pthread_join(w->thread, NULL);
    for (int i = 0; i < DB_READERS; i++) if (w->readers[i].started) pthread_join(w->readers[i].th, NULL);
    pthread_mutex_destroy(&w->mu);
    pthread_cond_destroy(&w->cv);
    for (int i = 0; i < DB_READERS; i++) pthread_cond_destroy(&w->readers[i].cv);
fail:
    if (w->evfd >= 0) close(w->evfd);
    for (int i = 0; i < DB_READERS; i++) sqlite3_close(w->readers[i].rdb);
    sqlite3_close(w->db);
    ocd_local_issuer_close(w->local_iss);
    ocd_ratelimit_free(w->auth_rl); ocd_ratelimit_free(w->source_rl);
    ocd_ratelimit_free(w->signup_rl); ocd_ratelimit_free(w->step_rl);
    free(w->seen_jti);
    pthread_mutex_destroy(&w->keys_mu);
    free(w->db_path);
    free(w);
    return NULL;
}

void ocd_dbwriter_ask_stop(ocd_dbwriter *w) {
    if (!w || !w->started) return;
    pthread_mutex_lock(&w->mu);
    w->stop = 1;
    pthread_cond_signal(&w->cv);
    for (int i = 0; i < DB_READERS; i++) pthread_cond_signal(&w->readers[i].cv);
    pthread_mutex_unlock(&w->mu);
}

void ocd_dbwriter_stop(ocd_dbwriter *w) {
    if (!w) return;
    if (w->started) {
        ocd_dbwriter_ask_stop(w);
        /* Readers first, since one may hand the pool a check; then the pool,
         * whose finished checks go to the writer's queue; then the writer. What
         * reaches the queue after the writer has gone is freed below. */
        for (int i = 0; i < DB_READERS; i++) if (w->readers[i].started) pthread_join(w->readers[i].th, NULL);
        ocd_authpool_stop(w->auth);
        w->auth = NULL;
        pthread_join(w->thread, NULL);
        pthread_mutex_destroy(&w->mu);
        pthread_cond_destroy(&w->cv);
        for (int i = 0; i < DB_READERS; i++) pthread_cond_destroy(&w->readers[i].cv);
    } else if (w->inline_mode) {
        /* Checks still queued come back unmade, to the writer's queue, freed below. */
        ocd_authpool_stop(w->auth);
        w->auth = NULL;
        pthread_mutex_destroy(&w->mu);
        pthread_cond_destroy(&w->cv);
        for (int i = 0; i < DB_READERS; i++) pthread_cond_destroy(&w->readers[i].cv);
    }
    for (ocd_job *j = w->jobs_head; j; ) { ocd_job *n = j->next; ocd_dbw_job_free(j); j = n; }
    for (int i = 0; i < DB_READERS; i++)
        for (ocd_job *j = w->readers[i].head; j; ) { ocd_job *n = j->next; ocd_dbw_job_free(j); j = n; }
    for (ocd_dbres *r = w->res_head; r; ) { ocd_dbres *n = r->next; ocd_dbres_free(r); r = n; }
    free(w->oidc_issuer); free(w->oidc_audience);
    free(w->oidc_pubkey_pem); free(w->oidc_keyset_pem); free(w->relay_origin);
    free(w->db_path);
    free(w->seen_jti);
    ocd_local_issuer_close(w->local_iss);
    ocd_join_rules_free(w->join_rules);
    ocd_ratelimit_free(w->auth_rl);
    ocd_ratelimit_free(w->source_rl);
    ocd_ratelimit_free(w->signup_rl);
    ocd_ratelimit_free(w->step_rl);
    ocx_e2e_wipe(w->factor_key, sizeof w->factor_key);
    if (w->evfd >= 0) close(w->evfd);
    for (int i = 0; i < DB_READERS; i++) sqlite3_close(w->readers[i].rdb);
    sqlite3_close(w->db);
    pthread_mutex_destroy(&w->keys_mu);
    free(w);
}

int ocd_db_blob_referenced(void *db_path, const char *const *keys, size_t n, uint8_t *ref) {
    sqlite3 *db = NULL;
    if (!db_path || sqlite3_open_v2((const char *)db_path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        sqlite3_close(db);
        return -1;
    }
    sqlite3_busy_timeout(db, 5000);
    sqlite3_stmt *st = NULL;
    int rc = -1;
    if (sqlite3_prepare_v2(db,
            "SELECT EXISTS(SELECT 1 FROM attachments WHERE storage_key=?1)"
            "    OR EXISTS(SELECT 1 FROM rendered_audio WHERE blob_key=?1)"
            "    OR EXISTS(SELECT 1 FROM exported_video WHERE blob_key=?1)"
            "    OR EXISTS(SELECT 1 FROM attachment_previews WHERE storage_key=?1);",
            -1, &st, NULL) == SQLITE_OK) {
        rc = 0;
        for (size_t i = 0; i < n && rc == 0; i++) {
            sqlite3_reset(st);
            sqlite3_bind_text(st, 1, keys[i], -1, SQLITE_STATIC);
            if (sqlite3_step(st) == SQLITE_ROW) ref[i] = (uint8_t)(sqlite3_column_int(st, 0) != 0);
            else rc = -1;
        }
    }
    sqlite3_finalize(st);
    sqlite3_close(db);
    return rc;
}

/* Has this user been removed from the tenant (REQ-033)? A removed member is
 * locked out of every auth path but their row survives for message authorship. */
int ocd_dbw_user_disabled(sqlite3 *db, uint64_t uid) {
    sqlite3_stmt *st = NULL;
    int disabled = 0;
    sqlite3_prepare_v2(db, "SELECT disabled FROM users WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    if (sqlite3_step(st) == SQLITE_ROW) disabled = sqlite3_column_int(st, 0) != 0;
    sqlite3_finalize(st);
    return disabled;
}

/* Is this user a web visitor (SCHEMA.md §3bj)? A visitor reaches nothing but
 * its own conversation: it is no DM's participant, no channel's invitee and no
 * group's member, and every refusal reads as an unknown user's does. */
int ocd_dbw_user_is_visitor(sqlite3 *db, uint64_t uid) {
    sqlite3_stmt *st = NULL;
    int visitor = 0;
    sqlite3_prepare_v2(db, "SELECT kind='visitor' FROM users WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    if (sqlite3_step(st) == SQLITE_ROW) visitor = sqlite3_column_int(st, 0) != 0;
    sqlite3_finalize(st);
    return visitor;
}

/* The roster's rows: everyone but visitors (REQ-289; a visitor is no member,
 * SCHEMA.md §3bj), or (`only` non-zero) the one user. */
void ocd_dbw_user_rows(sqlite3 *db, uint64_t only, ocd_dbres *r) {
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT id, role, disabled, COALESCE(email,''), COALESCE(display_name,''), "
        "       COALESCE(avatar_attachment_id,0), COALESCE(title,''), COALESCE(timezone,''), "
        "       COALESCE(status_emoji,''), COALESCE(status_text,''), status_expires_ms, "
        "       COALESCE(full_name,''), COALESCE(pronouns,''), COALESCE(voice_id,''), is_system, "
        "       ooo_start_ms, ooo_end_ms, ooo_message, kind='agent', COALESCE(pronunciation,''), kind='bot' "
        "FROM users WHERE (?1 = 0 AND kind <> 'visitor') OR id = ?1 ORDER BY id;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)only);
    size_t cap = 8, n = 0;
    ocd_user_row *arr = malloc(cap * sizeof *arr);
    while (arr && sqlite3_step(st) == SQLITE_ROW) {
        if (n == cap) { cap *= 2; ocd_user_row *g = realloc(arr, cap * sizeof *arr); if (!g) break; arr = g; }
        arr[n].user_id      = (uint64_t)sqlite3_column_int64(st, 0);
        arr[n].last_seen    = 0;   /* LIST_USERS fills it for an owner or an admin alone */
        arr[n].role         = ocd_dbw_role_to_u8((const char *)sqlite3_column_text(st, 1));
        arr[n].disabled     = (uint8_t)(sqlite3_column_int(st, 2) != 0);
        arr[n].email        = strdup((const char *)sqlite3_column_text(st, 3));
        arr[n].display_name = strdup((const char *)sqlite3_column_text(st, 4));
        /* The roster carries the avatar so a transcript can draw every
         * author's picture without a PROFILE_INFO round trip per author. */
        arr[n].avatar_id    = (uint64_t)sqlite3_column_int64(st, 5);
        /* REQ-289: the profile fields, so a client learns them for everyone
         * rather than only for itself. Expired status reads as absent — the same
         * rule build_profile applies, applied in the same place. */
        arr[n].title        = strdup((const char *)sqlite3_column_text(st, 6));
        arr[n].timezone     = strdup((const char *)sqlite3_column_text(st, 7));
        {
            uint64_t exp = (uint64_t)sqlite3_column_int64(st, 10);
            int expired = (exp != 0 && exp <= dbw_now_ms());
            arr[n].status_emoji = strdup(expired ? "" : (const char *)sqlite3_column_text(st, 8));
            arr[n].status_text  = strdup(expired ? "" : (const char *)sqlite3_column_text(st, 9));
        }
        arr[n].full_name    = strdup((const char *)sqlite3_column_text(st, 11));
        arr[n].pronouns     = strdup((const char *)sqlite3_column_text(st, 12));
        arr[n].voice_id     = strdup((const char *)sqlite3_column_text(st, 13));
        arr[n].flags        = (uint8_t)((sqlite3_column_int(st, 14) ? OCW_USER_SYSTEM : 0) |
                                        (sqlite3_column_int(st, 18) ? OCW_USER_AGENT : 0) |
                                        (sqlite3_column_int(st, 20) ? OCW_USER_BOT : 0));
        arr[n].ooo_start    = (uint64_t)sqlite3_column_int64(st, 15);
        arr[n].ooo_end      = (uint64_t)sqlite3_column_int64(st, 16);
        arr[n].ooo_message  = strdup((const char *)sqlite3_column_text(st, 17));
        arr[n].pronunciation = strdup((const char *)sqlite3_column_text(st, 19));
        n++;
    }
    sqlite3_finalize(st);
    r->ulist = arr;
    r->n_ulist = n;
}

void ocd_tls_state_free(ocd_tls_state *s) {
    if (!s) return;
    free(s->acme_directory); free(s->acme_url); free(s->source); free(s->names); free(s->chain_pem);
    if (s->acme_key_pem) { memset(s->acme_key_pem, 0, strlen(s->acme_key_pem)); free(s->acme_key_pem); }
    if (s->key_pem) { memset(s->key_pem, 0, strlen(s->key_pem)); free(s->key_pem); }
    memset(s, 0, sizeof *s);
}

int ocd_dbw_is_member(sqlite3 *db, uint64_t channel_id, uint64_t user_id) {
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT 1 FROM channel_members WHERE channel_id=? AND user_id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)user_id);
    int found = (sqlite3_step(st) == SQLITE_ROW);
    sqlite3_finalize(st);
    return found;
}

/* Does the channel exist (any kind — a named channel or a DM)? Fills *is_public.
 * Used by the read/post-access gate, which applies to DMs too. */
int ocd_dbw_channel_exists(sqlite3 *db, uint64_t channel_id, uint8_t *is_public) {
    sqlite3_stmt *st = NULL;
    int found = 0;
    sqlite3_prepare_v2(db,
        "SELECT is_public FROM channels WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
    if (sqlite3_step(st) == SQLITE_ROW) {
        if (is_public) *is_public = (uint8_t)(sqlite3_column_int(st, 0) != 0);
        found = 1;
    }
    sqlite3_finalize(st);
    return found;
}

/* Added directly: joined, invited, created, posted into, a DM. */
void ocd_dbw_add_membership(sqlite3 *db, uint64_t channel_id, uint64_t user_id) {
    ocd_dbw_membership_sync(db, channel_id, user_id, 1);
}

/* The daemon stopped with calls open: each ended then, by a stop, with every
 * stay in it closed. When is not known, so it is the last thing the call
 * recorded -- its latest join, leave or event, else its start. Run once, as
 * the writer starts, before any call can begin. */
static void calls_close_stopped(sqlite3 *db) {
    /* Which they are, first: their messages say they ended, below. */
    uint64_t ids[256];
    int n = 0;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT id FROM calls WHERE ended_at_ms IS NULL;", -1, &st, NULL) == SQLITE_OK)
        while (n < 256 && sqlite3_step(st) == SQLITE_ROW) ids[n++] = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    sqlite3_exec(db,
        "BEGIN IMMEDIATE;"
        "UPDATE calls SET end_reason='stopped', ended_at_ms=MAX(started_at_ms,"
        "  COALESCE((SELECT MAX(MAX(joined_at_ms, COALESCE(left_at_ms, 0))) FROM call_participants p"
        "            WHERE p.call_id=calls.id), 0),"
        "  COALESCE((SELECT MAX(at_ms) FROM call_events e WHERE e.call_id=calls.id), 0))"
        " WHERE ended_at_ms IS NULL;"
        "UPDATE call_participants SET left_at_ms=(SELECT ended_at_ms FROM calls c WHERE c.id=call_participants.call_id)"
        " WHERE left_at_ms IS NULL;"
        "COMMIT;", NULL, NULL, NULL);
    /* A recording the daemon stopped in the middle of: what its spool holds is
     * processed as for any stopped recording (CALLS.md §8). */
    sqlite3_exec(db, "UPDATE call_recordings SET state='processing', stopped_at_ms=COALESCE(stopped_at_ms,"
                     " (SELECT ended_at_ms FROM calls c WHERE c.id=call_recordings.call_id)) WHERE state='recording';",
                 NULL, NULL, NULL);
    /* Nobody is connected yet to be told; whoever reads them sees they ended. */
    for (int i = 0; i < n; i++) ocd_dbres_free(ocd_dbw_call_message_refresh(db, ids[i]));
}

/* A change of retention is audited (REQ-250, REQ-251): it is the operator's
 * setting, read at start, so at start the writer compares it with the value the
 * newest `retention.change` entry recorded (none recorded: off) and, when they
 * differ, records one administrative entry, by no user, old and new in
 * `detail`. An unchanged value records nothing. */
static void retention_audit(sqlite3 *db, int days) {
    int was = 0;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT detail FROM audit_log WHERE action = 'retention.change' ORDER BY id DESC LIMIT 1;",
                           -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) {
        const char *d = (const char *)sqlite3_column_text(st, 0);
        const char *n = d ? strstr(d, "new=") : NULL;
        if (n) was = atoi(n + 4);
    }
    sqlite3_finalize(st);
    if (was == days) return;
    char detail[64];
    snprintf(detail, sizeof detail, "old=%d new=%d", was, days);
    ocd_dbw_audit_log(db, OCD_AUDIT_ADMIN, "retention.change", 0, NULL, 0, "workspace", 1, detail);
}

/* Placing or lifting the legal hold is audited (REQ-252), as retention is: the
 * operator's setting, compared at start with the newest `legal_hold.change`
 * entry (none: off), one administrative entry when they differ. */
static void legal_hold_audit(sqlite3 *db, int on) {
    int was = 0;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT detail FROM audit_log WHERE action = 'legal_hold.change' ORDER BY id DESC LIMIT 1;",
                           -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) {
        const char *d = (const char *)sqlite3_column_text(st, 0);
        was = d && strstr(d, "new=on") != NULL;
    }
    sqlite3_finalize(st);
    if (was == on) return;
    ocd_dbw_audit_log(db, OCD_AUDIT_ADMIN, "legal_hold.change", 0, NULL, 0, "workspace", 1,
                      on ? "old=off new=on" : "old=on new=off");
}

/* Prune the idempotency map (ARCH-44) at most once per interval, dropping
 * (channel, token) rows older than the retention window. Writer thread only. */
static void maybe_prune_idem(ocd_dbwriter *w) {
    uint64_t now = dbw_now_ms();
    pthread_mutex_lock(&w->mu);    /* the test knob may change these meanwhile */
    int due = w->last_prune_ms == 0 || now - w->last_prune_ms >= w->prune_interval_ms;
    if (due) w->last_prune_ms = now;
    uint64_t retention = w->idem_retention_ms;
    pthread_mutex_unlock(&w->mu);
    if (!due) return;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(w->db, "DELETE FROM sent_messages WHERE created_at_ms < ?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)(now - retention));
    sqlite3_step(st);
    sqlite3_finalize(st);
}

/*
 * An agent is a `users` row of kind 'agent' with a name and nothing of a
 * person's: no password, no identity-provider subject, no session, no device.
 * It acts only through a token: 32 random bytes, shown once as
 * OCW_PRINCIPAL_TOKEN_PREFIX and the bytes in base64url, stored as their
 * SHA-256 in `principal_tokens` (migration 0090), which holds the tokens of
 * kind 'agent' and, later, 'bot' rows alone. Everything here is an owner's or
 * an admin's, and audited in the administrative family, never with a token. */

int ocd_dbw_user_kind_is(sqlite3 *db, uint64_t uid, const char *kind) {
    sqlite3_stmt *st = NULL;
    int yes = 0;
    if (sqlite3_prepare_v2(db, "SELECT kind=?2 FROM users WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
        sqlite3_bind_text(st, 2, kind, -1, SQLITE_STATIC);
        yes = sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) != 0;
    }
    sqlite3_finalize(st);
    return yes;
}

int ocd_dbw_actor_manages(sqlite3 *db, uint64_t uid) {
    uint8_t role = OCW_ROLE_MEMBER;
    return ocd_dbw_user_role(db, uid, &role) && !ocd_dbw_user_disabled(db, uid) && ocd_dbw_user_kind_is(db, uid, "human") &&
           (role == OCW_ROLE_OWNER || role == OCW_ROLE_ADMIN);
}

/*
 * channel_members is a channel's EFFECTIVE membership: what every access check,
 * fan-out, push and badge query reads. A row exists exactly when the person was
 * added directly (`direct`), or is in a group the channel has (channel_groups).
 * ocd_dbw_membership_sync is the one place a row is written or deleted, and it writes
 * that rule, so no sequence of joins, leaves, group edits and attachments can
 * leave a row the rule would not.
 *
 * Set the direct half of (channel, user) -- 1 added, 0 not, -1 as it is -- and
 * make the row what the rule says. +1 if the person gained the channel, -1 if
 * they lost it, 0 if their membership did not change. A row that stays keeps
 * the time its person joined. */
int ocd_dbw_membership_sync(sqlite3 *db, uint64_t channel_id, uint64_t user_id, int direct) {
    sqlite3_stmt *st = NULL;
    int exists = 0, cur_direct = 0;
    sqlite3_prepare_v2(db, "SELECT direct FROM channel_members WHERE channel_id=? AND user_id=?;",
                       -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)user_id);
    if (sqlite3_step(st) == SQLITE_ROW) { exists = 1; cur_direct = sqlite3_column_int(st, 0); }
    sqlite3_finalize(st);
    int want_direct = direct < 0 ? (exists && cur_direct) : direct;
    int want = want_direct || ocd_dbw_member_via_group(db, channel_id, user_id);
    if (want && !exists) {
        sqlite3_prepare_v2(db,
            "INSERT INTO channel_members(channel_id,user_id,joined_at_ms,direct) VALUES(?,?,?,?);",
            -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)user_id);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)dbw_now_ms());
        sqlite3_bind_int(st, 4, want_direct);
        int own = ocd_dbw_owh_txn_begin(db);
        sqlite3_step(st);
        sqlite3_finalize(st);
        owh_member(db, channel_id, user_id, 1);   /* in the same transaction */
        ocd_dbw_owh_txn_end(db, own);
        return 1;
    }
    if (want && cur_direct != want_direct) {
        sqlite3_prepare_v2(db, "UPDATE channel_members SET direct=? WHERE channel_id=? AND user_id=?;",
                           -1, &st, NULL);
        sqlite3_bind_int(st, 1, want_direct);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)channel_id);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)user_id);
        sqlite3_step(st);
        sqlite3_finalize(st);
        return 0;
    }
    if (!want && exists) {
        int own = ocd_dbw_owh_txn_begin(db);
        sqlite3_prepare_v2(db, "DELETE FROM channel_members WHERE channel_id=? AND user_id=?;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)user_id);
        sqlite3_step(st);
        sqlite3_finalize(st);
        /* Out of the channel is out of its management too (REQ-036b), and
         * coming back does not bring the role back. */
        sqlite3_prepare_v2(db, "DELETE FROM channel_managers WHERE channel_id=? AND user_id=?;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)user_id);
        sqlite3_step(st);
        sqlite3_finalize(st);
        owh_member(db, channel_id, user_id, 0);
        ocd_dbw_owh_txn_end(db, own);
        return -1;
    }
    return 0;
}

void ocd_dbw_sb_fmt(owh_sb *b, const char *fmt, ...) {
    char tmp[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof tmp) { b->bad = 1; return; }
    ocd_dbw_sb_add(b, tmp, (size_t)n);
}

/* `s` as a JSON string, quoted. */
void ocd_dbw_sb_json(owh_sb *b, const char *s, size_t n) {
    ocd_dbw_sb_add(b, "\"", 1);
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') { char e[2] = { '\\', (char)c }; ocd_dbw_sb_add(b, e, 2); }
        else if (c == '\n') ocd_dbw_sb_add(b, "\\n", 2);
        else if (c == '\r') ocd_dbw_sb_add(b, "\\r", 2);
        else if (c == '\t') ocd_dbw_sb_add(b, "\\t", 2);
        else if (c < 0x20) ocd_dbw_sb_fmt(b, "\\u%04x", c);
        else ocd_dbw_sb_add(b, (const char *)&c, 1);
    }
    ocd_dbw_sb_add(b, "\"", 1);
}

void ocd_dbw_sb_jstr(owh_sb *b, const char *s) { ocd_dbw_sb_json(b, s ? s : "", s ? strlen(s) : 0); }

/* The workspace's id in an envelope: `T` and its audience id's short form
 * (the `ws_` dropped), or `T0` when it is not enrolled. */
void ocd_dbw_team_id(sqlite3 *db, char *out, size_t cap) {
    snprintf(out, cap, "T0");
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT audience FROM ident.enrollment WHERE id=1;", -1, &st, NULL) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW && sqlite3_column_text(st, 0)) {
        const char *a = (const char *)sqlite3_column_text(st, 0);
        if (strncmp(a, "ws_", 3) == 0) a += 3;
        if (*a) snprintf(out, cap, "T%s", a);
    }
    sqlite3_finalize(st);
}

/* A channel a webhook may watch: a named one, public or private, never a DM or
 * group DM. 1, 0 for one of those, -1 for no channel at all. */
int ocd_dbw_owh_channel_named(sqlite3 *db, uint64_t channel_id) {
    sqlite3_stmt *st = NULL;
    int ok = -1;
    if (sqlite3_prepare_v2(db, "SELECT kind='channel' AND e2e=0 FROM channels WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
        if (sqlite3_step(st) == SQLITE_ROW) ok = sqlite3_column_int(st, 0) ? 1 : 0;
    }
    sqlite3_finalize(st);
    return ok;
}

/* The enabled webhooks that receive `type` from channel `channel_id` (0: an
 * event of no channel, user_change), into a heap array. */
static uint64_t *owh_targets(sqlite3 *db, uint64_t channel_id, const char *type, size_t *n_out) {
    *n_out = 0;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT id FROM outgoing_webhooks w WHERE enabled=1"
            " AND (' ' || events || ' ') LIKE ('% ' || ?2 || ' %')"
            " AND (?1 = 0 OR EXISTS(SELECT 1 FROM outgoing_webhook_channels c"
            "                       WHERE c.webhook_id=w.id AND c.channel_id=?1))"
            " ORDER BY id;", -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        return NULL;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
    sqlite3_bind_text(st, 2, type, -1, SQLITE_STATIC);
    uint64_t *ids = NULL;
    size_t n = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        uint64_t *g = realloc(ids, (n + 1) * sizeof *g);
        if (!g) break;
        ids = g;
        ids[n++] = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    *n_out = n;
    return ids;
}

char ocd_dbw_owh_prefix(sqlite3 *db, uint64_t channel_id) {
    sqlite3_stmt *st = NULL;
    char p = 'C';
    if (sqlite3_prepare_v2(db, "SELECT kind='dm' FROM channels WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
        if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0)) p = 'D';
    }
    sqlite3_finalize(st);
    return p;
}

/* The apps to hear `type` in `channel_id` (0: of no conversation), appended to
 * `ids` (*n of them) as install ids marked OCD_OWH_APP: an app's live install
 * (an in-workspace one's with its runtime on) that subscribed to it and holds its scope for that kind of
 * conversation (`kind` 'C', 'G', 'D', or 0), and whose bot is in it.
 * Returns the array, grown, or `ids` as it was. */
static uint64_t *app_targets(sqlite3 *db, uint64_t channel_id, char kind, const char *type, uint64_t *ids, size_t *n) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT i.id, i.scopes FROM app_installs i JOIN users u ON u.id=i.bot_user_id"
            " WHERE i.uninstalled_at_ms=0 AND i.quarantined_at_ms=0 AND (i.type='external' OR i.runtime_enabled=1) AND u.disabled=0"
            " AND (' ' || i.events || ' ') LIKE ('% ' || ?2 || ' %')"
            " AND (?1 = 0 OR EXISTS(SELECT 1 FROM channel_members m WHERE m.channel_id=?1 AND m.user_id=i.bot_user_id))"
            " ORDER BY i.id;", -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        return ids;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
    sqlite3_bind_text(st, 2, type, -1, SQLITE_STATIC);
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (!ocw_app_event_allowed(type, kind, (const char *)sqlite3_column_text(st, 1))) continue;
        uint64_t *g = realloc(ids, (*n + 1) * sizeof *g);
        if (!g) break;
        ids = g;
        ids[(*n)++] = (uint64_t)sqlite3_column_int64(st, 0) | OCD_OWH_APP;
    }
    sqlite3_finalize(st);
    return ids;
}

/* Who is to receive an event of `type` in `channel_id`: the webhooks, then
 * the apps, or NULL when none -- then the event is not even built. A DM's
 * and a group DM's events reach apps alone; an encrypted one's, nobody. */
uint64_t *ocd_dbw_owh_wanted(sqlite3 *db, uint64_t channel_id, const char *type, size_t *n) {
    *n = 0;
    char kind = 0;
    uint64_t *ids = NULL;
    if (channel_id) {
        sqlite3_stmt *st = NULL;
        int found = 0;
        if (sqlite3_prepare_v2(db, "SELECT kind, is_public, e2e FROM channels WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
            if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 2) == 0) {
                const char *k = (const char *)sqlite3_column_text(st, 0);
                found = 1;
                kind = k && strcmp(k, "dm") == 0 ? 'D' : sqlite3_column_int(st, 1) ? 'C' : 'G';
                if (!k || strcmp(k, "channel") != 0) found = kind == 'D' ? 2 : 0;
            }
        }
        sqlite3_finalize(st);
        if (!found) return NULL;
        if (found == 1) ids = owh_targets(db, channel_id, type, n);
    } else ids = owh_targets(db, 0, type, n);
    ids = app_targets(db, channel_id, kind, type, ids, n);
    if (!*n) { free(ids); return NULL; }
    return ids;
}

/* Queue `event` (a JSON object) for each of `ids`, in its envelope. The
 * caller holds the transaction that wrote the event. */
void ocd_dbw_owh_queue(sqlite3 *db, const uint64_t *ids, size_t n, const char *event) {
    if (!n || !event) return;
    char team[80];
    ocd_dbw_team_id(db, team, sizeof team);
    uint64_t now = dbw_now_ms();
    for (size_t i = 0; i < n; i++) {
        uint8_t rnd[10];
        if (ocd_rand_bytes(rnd, sizeof rnd) != 0) continue;
        char evid[3 + 2 * sizeof rnd];
        memcpy(evid, "Ev", 2);
        for (size_t k = 0; k < sizeof rnd; k++) snprintf(evid + 2 + 2 * k, 3, "%02x", rnd[k]);
        int app = (ids[i] & OCD_OWH_APP) != 0;
        uint64_t id = ids[i] & ~OCD_OWH_APP;
        owh_sb b = { 0 };
        ocd_dbw_sb_str(&b, "{\"type\":\"event_callback\",\"team_id\":");
        ocd_dbw_sb_jstr(&b, team);
        ocd_dbw_sb_fmt(&b, ",\"api_app_id\":\"%c%llu\",\"event_id\":\"%s\",\"event_time\":%llu,\"authorizations\":[",
               app ? 'A' : 'W', (unsigned long long)id, evid, (unsigned long long)(now / 1000u));
        if (app) {
            /* Whom the event is for (APPS.md §5.2): the app's bot. */
            sqlite3_stmt *q = NULL;
            uint64_t bot = 0;
            if (sqlite3_prepare_v2(db, "SELECT bot_user_id FROM app_installs WHERE id=?1;", -1, &q, NULL) == SQLITE_OK) {
                sqlite3_bind_int64(q, 1, (sqlite3_int64)id);
                if (sqlite3_step(q) == SQLITE_ROW) bot = (uint64_t)sqlite3_column_int64(q, 0);
            }
            sqlite3_finalize(q);
            ocd_dbw_sb_str(&b, "{\"enterprise_id\":null,\"team_id\":");
            ocd_dbw_sb_jstr(&b, team);
            ocd_dbw_sb_fmt(&b, ",\"user_id\":\"U%llu\",\"is_bot\":true,\"is_enterprise_install\":false}", (unsigned long long)bot);
        }
        ocd_dbw_sb_str(&b, "],\"event\":");
        ocd_dbw_sb_str(&b, event);
        ocd_dbw_sb_str(&b, "}");
        sqlite3_stmt *st = NULL;
        if (!b.bad && sqlite3_prepare_v2(db, app
                ? "INSERT INTO app_deliveries(install_id,event_id,payload,next_at_ms) VALUES(?1,?2,?3,?4);"
                : "INSERT INTO webhook_deliveries(webhook_id,event_id,payload,next_at_ms) VALUES(?1,?2,?3,?4);",
                -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
            sqlite3_bind_text(st, 2, evid, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 3, b.p, (int)b.n, SQLITE_STATIC);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)now);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
        free(b.p);
    }
}

void ocd_dbw_owh_event_ts(char out[32]) {
    uint64_t now = dbw_now_ms();
    snprintf(out, 32, "%llu.%06llu", (unsigned long long)(now / 1000u), (unsigned long long)(now % 1000u) * 1000u);
}

void ocd_dbw_owh_subtype(sqlite3 *db, uint64_t channel_id, uint64_t uid, const char *subtype, const char *text,
                         const char *extra) {
    size_t n = 0;
    uint64_t *ids = ocd_dbw_owh_wanted(db, channel_id, "message", &n);
    if (!n) { free(ids); return; }
    char ets[32];
    ocd_dbw_owh_event_ts(ets);
    owh_sb b = { 0 };
    ocd_dbw_sb_fmt(&b, "{\"type\":\"message\",\"subtype\":\"%s\",\"user\":\"U%llu\",\"text\":", subtype,
                   (unsigned long long)uid);
    ocd_dbw_sb_jstr(&b, text);
    if (extra) ocd_dbw_sb_str(&b, extra);
    ocd_dbw_sb_fmt(&b, ",\"ts\":\"%s\",\"channel\":\"%c%llu\",\"channel_type\":\"%s\",\"event_ts\":\"%s\"}", ets,
                   ocd_dbw_owh_prefix(db, channel_id), (unsigned long long)channel_id,
                   ocd_dbw_owh_channel_type(db, channel_id), ets);
    if (!b.bad) ocd_dbw_owh_queue(db, ids, n, b.p);
    free(b.p);
    free(ids);
}

/* `uid` joined or left `channel_id`: member_joined_channel or
 * member_left_channel, and, in a channel, the message Slack posts for it,
 * channel_join or channel_leave. */
static void owh_member(sqlite3 *db, uint64_t channel_id, uint64_t uid, int joined) {
    if (ocd_dbw_owh_channel_named(db, channel_id) == 1) {   /* a DM's people are no join, as in Slack */
        char text[64];
        snprintf(text, sizeof text, "<@U%llu> has %s the channel", (unsigned long long)uid, joined ? "joined" : "left");
        ocd_dbw_owh_subtype(db, channel_id, uid, joined ? "channel_join" : "channel_leave", text, NULL);
    }
    const char *type = joined ? "member_joined_channel" : "member_left_channel";
    size_t n = 0;
    uint64_t *ids = ocd_dbw_owh_wanted(db, channel_id, type, &n);
    if (!n) { free(ids); return; }
    owh_sb b = { 0 };
    ocd_dbw_sb_fmt(&b, "{\"type\":\"%s\",\"user\":\"U%llu\",\"channel\":\"C%llu\",\"channel_type\":\"%s\"}", type,
           (unsigned long long)uid, (unsigned long long)channel_id,
           strcmp(ocd_dbw_owh_channel_type(db, channel_id), "channel") == 0 ? "C" : "G");
    if (!b.bad) ocd_dbw_owh_queue(db, ids, n, b.p);
    free(b.p);
    free(ids);
}

/* Begin a transaction unless the caller holds one; 1 when this began it. */
int ocd_dbw_owh_txn_begin(sqlite3 *db) {
    int own = sqlite3_get_autocommit(db);
    if (own) sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
    return own;
}

void ocd_dbw_owh_txn_end(sqlite3 *db, int own) {
    if (own) sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
}

/* Note that `user_id` gained (joined) or lost `channel_id`, and carry the
 * channel's brief once, loaded after the whole change so it says how things
 * stand. `groups_changed` marks a channel whose groups themselves changed. */
void ocd_dbw_note_change(sqlite3 *db, ocd_dbres *r, uint64_t channel_id, uint64_t user_id, int joined) {
    if (user_id) {
        ocd_memb_change *g = realloc(r->mchg, (r->n_mchg + 1) * sizeof *g);
        if (!g) return;
        r->mchg = g;
        r->mchg[r->n_mchg++] = (ocd_memb_change){ channel_id, user_id, (uint8_t)(joined ? 1 : 0) };
    }
    for (size_t i = 0; i < r->n_mchan; i++) if (r->mchan[i].channel_id == channel_id) return;
    ocd_chan_brief *b = realloc(r->mchan, (r->n_mchan + 1) * sizeof *b);
    if (!b) return;
    r->mchan = b;
    memset(&r->mchan[r->n_mchan], 0, sizeof r->mchan[r->n_mchan]);
    r->mchan[r->n_mchan++].channel_id = channel_id;
    (void)db;
}

void ocd_dbw_group_row_free(ocd_group_row *g) {
    free(g->handle); free(g->name); free(g->description); free(g->members);
}

/* May the user read (backfill) this channel? Public channels are open to any
 * tenant user; private channels are members-only (REQ-031). */
int ocd_dbw_channel_read_access(sqlite3 *db, uint64_t channel_id, uint64_t user_id) {
    uint8_t is_public = 0;
    if (!ocd_dbw_channel_exists(db, channel_id, &is_public)) return 0;
    return is_public || ocd_dbw_is_member(db, channel_id, user_id);
}

/* Load the attachments linked to message `mid` into `out` (up to OCW_MAX_ATTACH),
 * ascending id. Serves the SEND broadcast and backfill replay (REQ-140). */
void ocd_dbw_load_message_attachments(sqlite3 *db, uint64_t mid, ocd_attach_meta *out, size_t *n) {
    *n = 0;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT a.id, a.filename, a.mime, a.size, a.reclaimed_at_ms, "
        "       m.kind, m.duration_ms, m.width, m.height, m.poster_id, m.title, m.language, a.alt_text, m.transcript_id, "
        "       COALESCE(m.edited_at_ms, 0) "
        "  FROM attachments a LEFT JOIN attachment_media m ON m.attachment_id = a.id "
        " WHERE a.message_id=? ORDER BY a.id LIMIT ?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
    sqlite3_bind_int(st, 2, (int)OCW_MAX_ATTACH);
    while (sqlite3_step(st) == SQLITE_ROW && *n < OCW_MAX_ATTACH) {
        ocd_attach_meta *a = &out[(*n)++];
        a->id = (uint64_t)sqlite3_column_int64(st, 0);
        a->filename = strdup((const char *)sqlite3_column_text(st, 1));
        a->mime = strdup((const char *)sqlite3_column_text(st, 2));
        a->size = (uint64_t)sqlite3_column_int64(st, 3);
        /* Tombstoned: the row survives so the message stays readable, but the
         * bytes are gone. Telling the client here means it can render "no
         * longer available" in place rather than offering a download that is
         * guaranteed to fail (REQ-215/217). */
        a->reclaimed = sqlite3_column_int64(st, 4) != 0 ? 1 : 0;
        /* A video message's media row (REQ-165); NULLs for an ordinary file. */
        a->media_kind  = (uint8_t)sqlite3_column_int(st, 5);
        a->duration_ms = (uint32_t)sqlite3_column_int64(st, 6);
        a->width       = (uint16_t)sqlite3_column_int(st, 7);
        a->height      = (uint16_t)sqlite3_column_int(st, 8);
        a->poster_id   = (uint64_t)sqlite3_column_int64(st, 9);
        a->transcript_id = (uint64_t)sqlite3_column_int64(st, 13);
        /* A snippet's title and language (REQ-226). */
        const unsigned char *tt = sqlite3_column_text(st, 10), *lg = sqlite3_column_text(st, 11);
        a->title    = (a->media_kind == OCW_MEDIA_SNIPPET && tt) ? strdup((const char *)tt) : NULL;
        a->language = (a->media_kind == OCW_MEDIA_SNIPPET && lg) ? strdup((const char *)lg) : NULL;
        const unsigned char *al = sqlite3_column_text(st, 12);   /* an image's description */
        a->alt = strdup(al ? (const char *)al : "");
        a->edited_at = (uint64_t)sqlite3_column_int64(st, 14);
    }
    sqlite3_finalize(st);
}

/* Whether the send of message `mid` stored a broadcast mention row (@here,
 * @channel, @everyone; REQ-221): ocd_dbw_store_mentions writes one when the
 * workspace's rule let the author notify the channel, and none for an author
 * it does not, or for a message stored without mentions (a webhook's, the
 * workspace's notice, and every message in an encrypted DM, whose body is
 * ciphertext here). Read from the rows rather than decided again, so
 * history says what the send did, whatever the rule or the channel's size is
 * now; and asked of the rows alone, not the body, because an edit changes the
 * body and stores no mentions (PROTOCOL.md §5.5): a broadcast an edit removes
 * and a later one puts back is the one the send stored. The byte BROADCAST
 * and THREAD_REPLY carry: a client knows a channel's size only for the member
 * list it has loaded, and counts a broadcast its current body holds only when
 * this is 1. */
uint8_t ocd_dbw_broadcast_stored(sqlite3 *db, uint64_t mid) {
    sqlite3_stmt *st = NULL;
    int stored = 0;
    if (sqlite3_prepare_v2(db,
            "SELECT EXISTS(SELECT 1 FROM mentions WHERE message_id=?1 AND kind IN (?2,?3,?4));",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
        sqlite3_bind_int(st, 2, (int)OCT_MENTION_HERE);
        sqlite3_bind_int(st, 3, (int)OCT_MENTION_CHANNEL);
        sqlite3_bind_int(st, 4, (int)OCT_MENTION_EVERYONE);
        if (sqlite3_step(st) == SQLITE_ROW) stored = sqlite3_column_int(st, 0);
    }
    sqlite3_finalize(st);
    return (uint8_t)(stored != 0);
}

/* Index the mentions of every message that has none: the one-time pass a
 * database loaded from an export needs (migrate.c, 0060), with the same scanner
 * a send uses, so the server's unread count and the client's reading of the
 * text agree. A message whose mentions are already rows is left alone, so the
 * pass is safe to repeat. */
static void index_mentions(sqlite3 *db) {
    sqlite3_stmt *q = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT m.id, m.channel_id, m.body, m.created_at_ms FROM messages m "
            " WHERE m.body IS NOT NULL AND m.deleted_at_ms IS NULL "
            "   AND NOT EXISTS(SELECT 1 FROM mentions x WHERE x.message_id = m.id) "
            " ORDER BY m.id;", -1, &q, NULL) != SQLITE_OK) return;
    sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
    size_t n = 0;
    while (sqlite3_step(q) == SQLITE_ROW) {
        uint64_t mid = (uint64_t)sqlite3_column_int64(q, 0);
        uint64_t cid = (uint64_t)sqlite3_column_int64(q, 1);
        const void *body = sqlite3_column_blob(q, 2);
        size_t blen = (size_t)sqlite3_column_bytes(q, 2);
        uint64_t ts = (uint64_t)sqlite3_column_int64(q, 3);
        if (!body || !blen || !memchr(body, '@', blen)) continue;
        ocw_mention_unresolved unres; memset(&unres, 0, sizeof unres);
        uint16_t unres_total = 0;
        ocd_dbw_store_mentions(db, mid, cid, body, blen, ts, &unres, &unres_total);
        n++;
    }
    sqlite3_finalize(q);
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    if (n) fprintf(stderr, "dbwriter: scanned %zu messages for mentions they had no rows for\n", n);
}

/* The workspace's switch, as this daemon starts (OPENCHIME_READ_RECEIPTS):
 * off marks everyone (-1) so that nothing read meanwhile is ever shown; on
 * again starts the marked from now. */
static void receipts_start(sqlite3 *db) {
    sqlite3_stmt *st = NULL;
    if (ocd_config_get()->read_receipts != 0) {
        sqlite3_exec(db, "UPDATE users SET receipts_since_ms = -1;", NULL, NULL, NULL);
        return;
    }
    sqlite3_prepare_v2(db, "UPDATE users SET receipts_since_ms = ?1 WHERE receipts_since_ms < 0;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)dbw_now_ms());
    sqlite3_step(st);
    sqlite3_finalize(st);
}

/* The SQL functions every connection needs: oc_excerpt and oc_has_spoiler,
 * which the excerpts are built with, and oc_unspoiled, which the search
 * index's triggers call. One set, in migrate.c, so a test's own connection
 * registers exactly what the daemon's do. */
static void sql_functions(sqlite3 *db) {
    ocd_migrate_functions(db);
}

/* Read the schedule as stored (REQ-136). Modes 0-2 need no rows at all; only
 * *custom* reads the per-weekday table, which is why three of the four cases
 * cost one query. */
void ocd_dbw_fill_schedule(sqlite3 *db, uint64_t uid, ocd_dbres *r) {
    sqlite3_stmt *st = NULL;
    int own = 1;
    sqlite3_prepare_v2(db,
        "SELECT dnd_mode, tz_offset_min, allow_start_min, allow_end_min, dnd_own "
        "  FROM users WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    if (sqlite3_step(st) == SQLITE_ROW) {
        r->sc_mode           = (uint8_t)sqlite3_column_int(st, 0);
        r->sc_tz_offset_min  = (int16_t)sqlite3_column_int(st, 1);
        r->sc_start_min      = (uint16_t)sqlite3_column_int(st, 2);
        r->sc_end_min        = (uint16_t)sqlite3_column_int(st, 3);
        own = sqlite3_column_int(st, 4);
    }
    sqlite3_finalize(st);
    /* Never set their own: the workspace's default, resolved and marked, so
     * every device of theirs and the push decision agree (OPENCHIME_DEFAULT_QUIET_HOURS). */
    int dm, ds, de;
    if (!own && ocd_config_quiet_hours(ocd_config_get()->default_quiet_hours, &dm, &ds, &de)) {
        r->sc_mode = (uint8_t)(dm | OCW_DND_FROM_DEFAULT);
        r->sc_start_min = (uint16_t)ds;
        r->sc_end_min = (uint16_t)de;
        return;
    }
    sqlite3_prepare_v2(db,
        "SELECT weekday, enabled, start_min, end_min FROM notify_schedule "
        " WHERE user_id=? ORDER BY weekday;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
    while (r->sc_n_days < OCW_SCHEDULE_DAYS && sqlite3_step(st) == SQLITE_ROW) {
        ocw_schedule_day *d = &r->sc_days[r->sc_n_days++];
        d->weekday   = (uint8_t)sqlite3_column_int(st, 0);
        d->enabled   = (uint8_t)sqlite3_column_int(st, 1);
        d->start_min = (uint16_t)sqlite3_column_int(st, 2);
        d->end_min   = (uint16_t)sqlite3_column_int(st, 3);
    }
    sqlite3_finalize(st);
}
