/* The database writer (dbwriter.h): the MCP surface (MCP.md) -- its reads, agents
 * and their tokens, and a person's AI clients and their authorization
 * (AUTH.md §8.13). */

#include "ocd/dbwriter.priv.h"

/* The columns every MCP read takes, in this order (mcp_row_fill). */
#define MCP_COLS \
    "m.id, m.channel_id, m.created_at_ms, m.body, (m.edited_at_ms IS NOT NULL)," \
    " (SELECT COUNT(*) FROM messages c WHERE c.parent_id=m.id AND c.deleted_at_ms IS NULL)," \
    " COALESCE(NULLIF(m.author_name,''), u.display_name, '')," \
    " CASE WHEN COALESCE(m.author_name,'') <> '' THEN 'webhook' WHEN u.kind='agent' THEN 'agent' ELSE 'person' END," \
    " CASE WHEN substr(u.subject, 1, 6)='local:' THEN substr(u.subject, 7) ELSE '' END," \
    " ch.name"

/* The lookup a request authenticates with: the presented token's agent and
 * scopes, in one indexed probe, never cached, so a revoked token or one whose
 * agent is gone is refused at once. Its last use is written at most once a
 * minute, on this writer's clock. */
#define TOKEN_USE_EVERY_MS 60000u

/*
 * An agent reads the channels it is a member of and nothing else: no DM, no
 * group DM, no end-to-end channel (the daemon holds only ciphertext), no
 * public channel it has not been put in. Every read checks that
 * here, at the moment it is made. Deleted messages are not returned. */

static char *mcp_dup(sqlite3_stmt *st, int i) {
    const char *t = (const char *)sqlite3_column_text(st, i);
    return strdup(t ? t : "");
}

/* An agent reads its channels; a person through an AI client (`person`) also
 * their DMs and group DMs. Never an encrypted one. */
static int agent_reads(sqlite3 *db, uint64_t channel, uint64_t agent, int person) {
    sqlite3_stmt *st = NULL;
    int ok = 0;
    if (sqlite3_prepare_v2(db,
            "SELECT 1 FROM channels c JOIN channel_members cm ON cm.channel_id=c.id"
            " WHERE c.id=?1 AND cm.user_id=?2 AND (c.kind='channel' OR ?3=1) AND c.e2e=0;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)channel);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)agent);
        sqlite3_bind_int(st, 3, person ? 1 : 0);
        ok = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    return ok;
}

ocd_dbres *ocd_dbw_process_mcp_channels(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_MCP_CHANNELS;
    sqlite3_stmt *st = NULL;
    /* A DM or group DM is named by the others in it, by handle, in order:
     * "alice", "alice,@bob" -- shown as "@alice", "@alice,@bob". */
    if (sqlite3_prepare_v2(db,
            "SELECT c.id, CASE WHEN c.kind='dm' THEN"
            "   (SELECT group_concat(h, ',@') FROM (SELECT CASE WHEN substr(u.subject,1,6)='local:' THEN substr(u.subject,7)"
            "      ELSE COALESCE(NULLIF(u.display_name,''), 'user'||u.id) END AS h"
            "     FROM channel_members o JOIN users u ON u.id=o.user_id WHERE o.channel_id=c.id AND o.user_id<>?1 ORDER BY h))"
            "   ELSE c.name END, c.is_public, c.kind='dm'"
            " FROM channels c JOIN channel_members cm ON cm.channel_id=c.id"
            " WHERE cm.user_id=?1 AND (c.kind='channel' OR ?2=1) AND c.e2e=0 ORDER BY c.kind='dm', 2, c.id;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int(st, 2, j->mcp_person ? 1 : 0);
        while (sqlite3_step(st) == SQLITE_ROW) {
            ocd_mcp_chan *g = realloc(r->mcp_chans, (r->n_mcp_chans + 1) * sizeof *g);
            if (!g) break;
            r->mcp_chans = g;
            ocd_mcp_chan *c = &r->mcp_chans[r->n_mcp_chans++];
            c->id = (uint64_t)sqlite3_column_int64(st, 0);
            c->name = mcp_dup(st, 1);
            c->is_public = (uint8_t)sqlite3_column_int(st, 2);
            c->is_dm = (uint8_t)sqlite3_column_int(st, 3);
        }
    }
    sqlite3_finalize(st);
    return r;
}

static void mcp_row_fill(sqlite3 *db, sqlite3_stmt *st, ocd_mcp_row *m) {
    memset(m, 0, sizeof *m);
    m->id = (uint64_t)sqlite3_column_int64(st, 0);
    m->channel_id = (uint64_t)sqlite3_column_int64(st, 1);
    m->at_ms = (uint64_t)sqlite3_column_int64(st, 2);
    const void *b = sqlite3_column_blob(st, 3);
    int bl = sqlite3_column_bytes(st, 3);
    m->text = malloc((size_t)(bl > 0 ? bl : 0) + 1);
    if (m->text) { if (bl > 0) memcpy(m->text, b, (size_t)bl); m->text[bl > 0 ? bl : 0] = '\0'; m->text_len = (size_t)(bl > 0 ? bl : 0); }
    m->edited = (uint8_t)sqlite3_column_int(st, 4);
    m->replies = (uint32_t)sqlite3_column_int64(st, 5);
    m->author = mcp_dup(st, 6);
    m->kind = mcp_dup(st, 7);
    m->handle = mcp_dup(st, 8);
    m->channel = mcp_dup(st, 9);
    sqlite3_stmt *fs = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT filename, mime, size FROM attachments WHERE message_id=?1 AND reclaimed_at_ms=0 ORDER BY id;",
            -1, &fs, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(fs, 1, (sqlite3_int64)m->id);
        while (sqlite3_step(fs) == SQLITE_ROW) {
            size_t k = m->n_files;
            char **gn = realloc(m->file_names, (k + 1) * sizeof *gn);
            if (gn) m->file_names = gn;
            char **gt = realloc(m->file_types, (k + 1) * sizeof *gt);
            if (gt) m->file_types = gt;
            uint64_t *gs = realloc(m->file_sizes, (k + 1) * sizeof *gs);
            if (gs) m->file_sizes = gs;
            if (!gn || !gt || !gs) break;
            m->file_names[k] = mcp_dup(fs, 0);
            m->file_types[k] = mcp_dup(fs, 1);
            m->file_sizes[k] = (uint64_t)sqlite3_column_int64(fs, 2);
            m->n_files++;
        }
    }
    sqlite3_finalize(fs);
}

static int mcp_row_add(ocd_dbres *r) {
    ocd_mcp_row *g = realloc(r->mcp_rows, (r->n_mcp_rows + 1) * sizeof *g);
    if (!g) return -1;
    r->mcp_rows = g;
    r->n_mcp_rows++;
    return 0;
}

static int mcp_exists(sqlite3 *db, const char *sql, uint64_t a, uint64_t b, uint64_t c) {
    sqlite3_stmt *st = NULL;
    int yes = 0;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)a);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)b);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)c);
        yes = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    return yes;
}

/* MCP_READ: a conversation's top-level messages, or one thread's replies,
 * newest first by page unless after or since asks for the other way. */
ocd_dbres *ocd_dbw_process_mcp_read(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_MCP_MESSAGES;
    r->channel_id = j->channel_id;
    if (!agent_reads(db, j->channel_id, j->user_id, j->mcp_person)) { r->err_code = OCW_ERR_UNKNOWN_CHANNEL; return r; }
    if (j->mcp_thread &&
        !mcp_exists(db, "SELECT 1 FROM messages WHERE id=?1 AND channel_id=?2 AND parent_id IS NULL AND ?3=?3;",
                    j->mcp_thread, j->channel_id, 0)) {
        r->err_code = OCW_ERR_UNKNOWN_MESSAGE;
        return r;
    }
    int forward = j->mcp_has_after || (j->mcp_has_since && !j->mcp_has_before);
    uint16_t lim = j->mcp_limit ? j->mcp_limit : 50;
    char sql[1600];
    snprintf(sql, sizeof sql,
             "SELECT " MCP_COLS " FROM messages m LEFT JOIN users u ON u.id=m.author_id JOIN channels ch ON ch.id=m.channel_id"
             " WHERE m.channel_id=?1 AND m.deleted_at_ms IS NULL AND m.body IS NOT NULL"
             " AND %s"
             " AND NOT EXISTS(SELECT 1 FROM withheld_messages wm WHERE wm.user_id=?6 AND wm.message_id=m.id)" " AND" OCD_SQL_ABOVE_FLOOR("?6", "m.id") ""
             " AND (?2=0 OR m.id < ?2) AND (?3=0 OR m.id > ?3) AND (?4=0 OR m.created_at_ms >= ?4)"
             " ORDER BY m.id %s LIMIT ?5;",
             j->mcp_thread ? "m.parent_id=?7" : "(m.parent_id IS NULL OR m.also_channel=1) AND ?7=?7",
             forward ? "ASC" : "DESC");
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) { sqlite3_finalize(st); r->err_code = OCW_ERR_INTERNAL; return r; }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)(j->mcp_has_before ? j->mcp_before : 0));
    sqlite3_bind_int64(st, 3, (sqlite3_int64)(j->mcp_has_after ? j->mcp_after : 0));
    sqlite3_bind_int64(st, 4, (sqlite3_int64)(j->mcp_has_since ? j->mcp_since : 0));
    sqlite3_bind_int64(st, 5, (sqlite3_int64)lim + 1);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)j->user_id);
    sqlite3_bind_int64(st, 7, (sqlite3_int64)j->mcp_thread);
    size_t got = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (got++ == lim) { if (forward) r->mcp_more_newer = 1; else r->mcp_more_older = 1; break; }
        if (mcp_row_add(r) != 0) break;
        mcp_row_fill(db, st, &r->mcp_rows[r->n_mcp_rows - 1]);
    }
    sqlite3_finalize(st);
    /* In id order, whichever way it was read. */
    if (!forward)
        for (size_t a = 0, b = r->n_mcp_rows; a + 1 < b; a++, b--) {
            ocd_mcp_row t = r->mcp_rows[a]; r->mcp_rows[a] = r->mcp_rows[b - 1]; r->mcp_rows[b - 1] = t;
        }
    r->mcp_newest_kept = (uint8_t)!forward;
    /* What lies beyond the page's other end: before it when read forwards, after
     * it when read backwards from a cursor. */
    if (r->n_mcp_rows) {
        const char *older = j->mcp_thread
            ? "SELECT 1 FROM messages WHERE channel_id=?1 AND parent_id=?3 AND deleted_at_ms IS NULL AND id < ?2;"
            : "SELECT 1 FROM messages WHERE channel_id=?1 AND (parent_id IS NULL OR also_channel=1) AND deleted_at_ms IS NULL AND id < ?2 AND ?3=?3;";
        const char *newer = j->mcp_thread
            ? "SELECT 1 FROM messages WHERE channel_id=?1 AND parent_id=?3 AND deleted_at_ms IS NULL AND id > ?2;"
            : "SELECT 1 FROM messages WHERE channel_id=?1 AND (parent_id IS NULL OR also_channel=1) AND deleted_at_ms IS NULL AND id > ?2 AND ?3=?3;";
        if (forward) r->mcp_more_older = (uint8_t)mcp_exists(db, older, j->channel_id, r->mcp_rows[0].id, j->mcp_thread);
        else r->mcp_more_newer = (uint8_t)mcp_exists(db, newer, j->channel_id, r->mcp_rows[r->n_mcp_rows - 1].id, j->mcp_thread);
    }
    return r;
}

/* The words of a query as an FTS5 expression: each a quoted phrase, all
 * required, so nothing the caller types is taken as an operator. */
static int mcp_fts_query(const char *q, char *out, size_t cap) {
    size_t o = 0;
    int words = 0;
    while (*q) {
        while (*q == ' ' || *q == '\t' || *q == '\n') q++;
        if (!*q) break;
        if (o + 3 >= cap) return -1;
        if (words++) out[o++] = ' ';
        out[o++] = '"';
        while (*q && *q != ' ' && *q != '\t' && *q != '\n') {
            if (o + 3 >= cap) return -1;
            if (*q == '"') out[o++] = '"';
            out[o++] = *q++;
        }
        out[o++] = '"';
    }
    out[o] = '\0';
    return words ? 0 : -1;
}

ocd_dbres *ocd_dbw_process_mcp_search(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_MCP_MESSAGES;
    if (j->channel_id && !agent_reads(db, j->channel_id, j->user_id, j->mcp_person)) { r->err_code = OCW_ERR_UNKNOWN_CHANNEL; return r; }
    char fq[1200];
    if (!j->mcp_query || mcp_fts_query(j->mcp_query, fq, sizeof fq) != 0) return r;
    uint64_t from_uid = 0;
    if (j->mcp_from && j->mcp_from[0]) {
        const char *h = j->mcp_from[0] == '@' ? j->mcp_from + 1 : j->mcp_from;
        sqlite3_stmt *u = NULL;
        if (sqlite3_prepare_v2(db, "SELECT id FROM users WHERE subject='local:'||?1 OR display_name=?1 ORDER BY id LIMIT 1;",
                               -1, &u, NULL) == SQLITE_OK) {
            sqlite3_bind_text(u, 1, h, -1, SQLITE_STATIC);
            if (sqlite3_step(u) == SQLITE_ROW) from_uid = (uint64_t)sqlite3_column_int64(u, 0);
        }
        sqlite3_finalize(u);
        if (!from_uid) return r;                       /* nobody by that name wrote anything */
    }
    uint16_t lim = j->mcp_limit ? j->mcp_limit : 20;
    sqlite3_stmt *st = NULL;
    const char *sql =
        "SELECT * FROM (SELECT " MCP_COLS ", bm25(messages_fts) AS rank"
        "  FROM messages_fts JOIN messages m ON m.id=messages_fts.rowid"
        "  JOIN channels ch ON ch.id=m.channel_id AND (ch.kind='channel' OR ?13=1) AND ch.e2e=0"
        "  JOIN channel_members cm ON cm.channel_id=m.channel_id AND cm.user_id=?2"
        "  LEFT JOIN users u ON u.id=m.author_id"
        " WHERE messages_fts MATCH ?1 AND m.deleted_at_ms IS NULL AND m.body IS NOT NULL"
        "   AND ((ch.is_public=1 AND ?3=1) OR (ch.is_public=0 AND ?4=1))"
        "   AND (?5=0 OR m.channel_id=?5) AND (?6=0 OR m.author_id=?6)"
        "   AND (?7=0 OR m.created_at_ms >= ?7) AND (?8=0 OR m.created_at_ms < ?8))"
        " WHERE (?9=0 OR rank > ?10 OR (rank = ?10 AND id > ?11))"
        " ORDER BY rank, id LIMIT ?12;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) { sqlite3_finalize(st); r->err_code = OCW_ERR_INTERNAL; return r; }
    sqlite3_bind_text (st, 1, fq, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
    sqlite3_bind_int  (st, 3, j->mcp_pub);
    sqlite3_bind_int  (st, 4, j->mcp_priv);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)j->channel_id);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)from_uid);
    sqlite3_bind_int64(st, 7, (sqlite3_int64)(j->mcp_has_since ? j->mcp_since : 0));
    sqlite3_bind_int64(st, 8, (sqlite3_int64)(j->mcp_has_until ? j->mcp_until : 0));
    sqlite3_bind_int  (st, 9, j->mcp_has_cursor);
    sqlite3_bind_double(st, 10, j->mcp_rank);
    sqlite3_bind_int64(st, 11, (sqlite3_int64)j->mcp_after);
    sqlite3_bind_int64(st, 12, (sqlite3_int64)lim + 1);
    sqlite3_bind_int  (st, 13, j->mcp_person ? 1 : 0);
    size_t got = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (got++ == lim) { r->mcp_more_newer = 1; break; }   /* another page follows */
        if (mcp_row_add(r) != 0) break;
        ocd_mcp_row *m = &r->mcp_rows[r->n_mcp_rows - 1];
        mcp_row_fill(db, st, m);
        m->rank = sqlite3_column_double(st, 10);
    }
    sqlite3_finalize(st);
    return r;
}

/* MCP_AUDIT: the row, its detail led by the token's name (token_id), so an
 * owner sees which of an agent's tokens did it; never the token itself. */
ocd_dbres *ocd_dbw_process_mcp_audit(sqlite3 *db, const ocd_job *j) {
    char *nm = j->user_id ? ocd_dbw_audit_name_of(db, j->user_id) : NULL;
    char tok[128] = "", detail[512];
    if (j->token_id & OCD_TOKEN_ID_USER) {
        /* A user token: the app acting as its person. */
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, "SELECT 'app:' || i.app_key FROM app_user_tokens t JOIN app_installs i ON i.id=t.install_id"
                                   " WHERE t.id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)(j->token_id & ~OCD_TOKEN_ID_USER));
            if (sqlite3_step(st) == SQLITE_ROW)
                snprintf(tok, sizeof tok, "%s", (const char *)sqlite3_column_text(st, 0));
        }
        sqlite3_finalize(st);
    } else if (j->token_id) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, "SELECT name FROM principal_tokens WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->token_id);
            if (sqlite3_step(st) == SQLITE_ROW)
                snprintf(tok, sizeof tok, "%s", (const char *)sqlite3_column_text(st, 0));
        }
        sqlite3_finalize(st);
    }
    if (tok[0]) snprintf(detail, sizeof detail, "token=%s%s%s", tok, j->mcp_detail ? " " : "", j->mcp_detail ? j->mcp_detail : "");
    else snprintf(detail, sizeof detail, "%s", j->mcp_detail ? j->mcp_detail : "");
    ocd_dbw_audit_log(db, j->mcp_family ? j->mcp_family : OCD_AUDIT_MCP, j->mcp_action ? j->mcp_action : "mcp",
              j->user_id, nm, j->target_user_id, j->mcp_target, j->mcp_outcome, detail[0] ? detail : NULL);
    free(nm);
    ocd_dbres *r = calloc(1, sizeof *r);
    if (r) { r->type = OCD_RES_OK; r->conn_id = 0; }
    return r;
}

/* A live agent: of kind 'agent' and not removed. */
static int agent_live(sqlite3 *db, uint64_t uid) {
    return uid && ocd_dbw_user_kind_is(db, uid, "agent") && !ocd_dbw_user_disabled(db, uid);
}

static ocd_dbres *agent_refuse(const ocd_job *j, uint16_t code) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_AGENT_ERR;
    r->err_code = code;
    return r;
}

/* Whether `canon` (normalized) holds a scope that acts for a person: a bot is
 * never given one (APPS.md §4); an agent, its own account, may be. */
static int holds_user_only(const char *canon) {
    for (const char *q = canon; *q;) {
        size_t l = strcspn(q, " ");
        if (ocw_scope_user_only(q, l)) return 1;
        q += l + (q[l] == ' ');
    }
    return 0;
}

/* Mint a token for `agent` into `r` (OCD_RES_AGENT_TOKEN): the checks a mint
 * makes -- the scopes in the catalog, at most OCD_AGENT_MAX_TOKENS -- and the
 * row. 0, or the error code. The store takes rows of kind 'agent' and 'bot'
 * alone. */
static uint16_t mint_token(sqlite3 *db, uint64_t agent, uint64_t actor, const char *name, const char *scopes,
                           ocd_dbres *r) {
    if (!ocd_dbw_user_kind_is(db, agent, "agent") && !ocd_dbw_user_kind_is(db, agent, "bot")) return OCW_ERR_FORBIDDEN;
    char canon[1024];
    if (ocw_scopes_normalize(scopes ? scopes : "", scopes ? strlen(scopes) : 0, canon, sizeof canon) != 0 ||
        (holds_user_only(canon) && ocd_dbw_user_kind_is(db, agent, "bot")))
        return OCW_ERR_UNKNOWN_SCOPE;
    if (!name || !name[0] || strlen(name) > OCW_MAX_CHANNEL_NAME) return OCW_ERR_INVALID_CHANNEL;
    sqlite3_stmt *st = NULL;
    int64_t held = 0;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM principal_tokens WHERE user_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)agent);
        if (sqlite3_step(st) == SQLITE_ROW) held = sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    if (held >= OCD_AGENT_MAX_TOKENS) return OCW_ERR_TOO_MANY_TOKENS;
    uint8_t token[OCW_SESSION_TOKEN_LEN], hash[OCD_SHA256_LEN];
    if (ocd_rand_bytes(token, sizeof token) != 0 || ocd_sha256(token, sizeof token, hash) != 0) return OCW_ERR_INTERNAL;
    st = NULL;
    int rc = SQLITE_ERROR;
    if (sqlite3_prepare_v2(db,
            "INSERT INTO principal_tokens(token_hash, user_id, name, scopes, created_by, created_at_ms)"
            " VALUES(?1, ?2, ?3, ?4, ?5, ?6);", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_blob (st, 1, hash, sizeof hash, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)agent);
        sqlite3_bind_text (st, 3, name, -1, SQLITE_STATIC);
        sqlite3_bind_text (st, 4, canon, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 5, (sqlite3_int64)actor);
        sqlite3_bind_int64(st, 6, (sqlite3_int64)dbw_now_ms());
        rc = sqlite3_step(st);
    }
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) return OCW_ERR_INTERNAL;
    r->type = OCD_RES_AGENT_TOKEN;
    r->user_id = agent;
    r->message_id = (uint64_t)sqlite3_last_insert_rowid(db);   /* before the audit row's insert */
    r->tok_scopes = strdup(canon);
    memcpy(r->session_token, token, sizeof token);               /* the token, shown once */
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "agent.token.mint", actor, agent, name, 1, NULL);
    return 0;
}

ocd_dbres *ocd_dbw_process_agent_create(sqlite3 *db, const ocd_job *j) {
    if (!ocd_dbw_actor_manages(db, j->user_id)) return agent_refuse(j, OCW_ERR_FORBIDDEN);
    if (!j->agent_name || !j->agent_name[0] || strlen(j->agent_name) > OCW_MAX_CHANNEL_NAME)
        return agent_refuse(j, OCW_ERR_INVALID_CHANNEL);
    char canon[1024];
    if (ocw_scopes_normalize(j->token_scopes ? j->token_scopes : "", j->token_scopes ? strlen(j->token_scopes) : 0,
                            canon, sizeof canon) != 0)
        return agent_refuse(j, OCW_ERR_UNKNOWN_SCOPE);
    uint8_t rnd[16];
    if (ocd_rand_bytes(rnd, sizeof rnd) != 0) return agent_refuse(j, OCW_ERR_INTERNAL);
    char subject[6 + 2 * sizeof rnd + 1];
    memcpy(subject, "agent:", 6);
    for (size_t i = 0; i < sizeof rnd; i++) snprintf(subject + 6 + 2 * i, 3, "%02x", rnd[i]);
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    sqlite3_exec(db, "SAVEPOINT agent_create;", NULL, NULL, NULL);
    sqlite3_stmt *st = NULL;
    int rc = SQLITE_ERROR;
    if (sqlite3_prepare_v2(db,
            "INSERT INTO users(subject, display_name, role, kind, created_at_ms) VALUES(?1, ?2, 'member', 'agent', ?3);",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text (st, 1, subject, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text (st, 2, j->agent_name, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)dbw_now_ms());
        rc = sqlite3_step(st);
    }
    sqlite3_finalize(st);
    uint64_t agent = rc == SQLITE_DONE ? (uint64_t)sqlite3_last_insert_rowid(db) : 0;
    uint16_t err = agent ? 0 : OCW_ERR_INTERNAL;
    if (!err) {
        ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "agent.create", j->user_id, agent, j->agent_name, 1, NULL);
        err = mint_token(db, agent, j->user_id, j->token_name && j->token_name[0] ? j->token_name : "first",
                         canon, r);
    }
    if (err) {
        sqlite3_exec(db, "ROLLBACK TO agent_create; RELEASE agent_create;", NULL, NULL, NULL);
        r->type = OCD_RES_AGENT_ERR;
        r->err_code = err;
        return r;
    }
    sqlite3_exec(db, "RELEASE agent_create;", NULL, NULL, NULL);
    ocd_dbw_user_rows(db, agent, r);             /* the new row, for every roster */
    return r;
}

ocd_dbres *ocd_dbw_process_token_mint(sqlite3 *db, const ocd_job *j) {
    if (!ocd_dbw_actor_manages(db, j->user_id)) return agent_refuse(j, OCW_ERR_FORBIDDEN);
    /* The store's own rule decides the kind (mint_token): an agent's row or a
     * bot's, and no other. A removed one holds none. */
    if (!j->target_user_id || ocd_dbw_user_disabled(db, j->target_user_id)) return agent_refuse(j, OCW_ERR_FORBIDDEN);
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    uint16_t err = mint_token(db, j->target_user_id, j->user_id, j->token_name, j->token_scopes, r);
    if (err) { r->type = OCD_RES_AGENT_ERR; r->err_code = err; }
    return r;
}

/* An agent's tokens into `r` as OCD_RES_TOKEN_LIST: never a token or its hash. */
static void token_rows(sqlite3 *db, uint64_t agent, ocd_dbres *r) {
    r->type = OCD_RES_TOKEN_LIST;
    r->user_id = agent;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT id, name, scopes, created_by, created_at_ms, last_used_at_ms, last_used_from"
            " FROM principal_tokens WHERE user_id=?1 ORDER BY id;", -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        return;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)agent);
    while (sqlite3_step(st) == SQLITE_ROW) {
        ocd_token_row *g = realloc(r->ptokens, (r->n_ptokens + 1) * sizeof *g);
        if (!g) break;
        r->ptokens = g;
        ocd_token_row *t = &r->ptokens[r->n_ptokens++];
        t->id = (uint64_t)sqlite3_column_int64(st, 0);
        t->name = strdup((const char *)sqlite3_column_text(st, 1));
        t->scopes = strdup((const char *)sqlite3_column_text(st, 2));
        t->created_by = (uint64_t)sqlite3_column_int64(st, 3);
        t->created_at_ms = (uint64_t)sqlite3_column_int64(st, 4);
        t->last_used_at_ms = (uint64_t)sqlite3_column_int64(st, 5);
        t->last_used_from = strdup((const char *)sqlite3_column_text(st, 6));
    }
    sqlite3_finalize(st);
}

ocd_dbres *ocd_dbw_process_token_list(sqlite3 *db, const ocd_job *j) {
    if (!ocd_dbw_actor_manages(db, j->user_id)) return agent_refuse(j, OCW_ERR_FORBIDDEN);
    if (!agent_live(db, j->target_user_id)) return agent_refuse(j, OCW_ERR_FORBIDDEN);
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    token_rows(db, j->target_user_id, r);
    return r;
}

ocd_dbres *ocd_dbw_process_token_revoke(sqlite3 *db, const ocd_job *j) {
    if (!ocd_dbw_actor_manages(db, j->user_id)) return agent_refuse(j, OCW_ERR_FORBIDDEN);
    if (!agent_live(db, j->target_user_id)) return agent_refuse(j, OCW_ERR_FORBIDDEN);
    char *name = NULL;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT name FROM principal_tokens WHERE id=?1 AND user_id=?2;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->token_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->target_user_id);
        if (sqlite3_step(st) == SQLITE_ROW) name = strdup((const char *)sqlite3_column_text(st, 0));
    }
    sqlite3_finalize(st);
    if (!name) return agent_refuse(j, OCW_ERR_FORBIDDEN);
    st = NULL;
    if (sqlite3_prepare_v2(db, "DELETE FROM principal_tokens WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->token_id);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "agent.token.revoke", j->user_id, j->target_user_id, name, 1, NULL);
    free(name);
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    token_rows(db, j->target_user_id, r);
    return r;
}

/* Removing an agent: its tokens and its channel memberships in one
 * transaction, its row marked removed; its messages stay under its name. The
 * channels it left are told as for a member leaving. */
ocd_dbres *ocd_dbw_process_agent_remove(sqlite3 *db, const ocd_job *j) {
    if (!ocd_dbw_actor_manages(db, j->user_id)) return agent_refuse(j, OCW_ERR_FORBIDDEN);
    if (!agent_live(db, j->target_user_id)) return agent_refuse(j, OCW_ERR_FORBIDDEN);
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    sqlite3_exec(db, "SAVEPOINT agent_remove;", NULL, NULL, NULL);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "DELETE FROM principal_tokens WHERE user_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->target_user_id);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    st = NULL;
    uint64_t chans[512];
    size_t nch = 0;
    if (sqlite3_prepare_v2(db, "SELECT channel_id FROM channel_members WHERE user_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->target_user_id);
        while (nch < sizeof chans / sizeof chans[0] && sqlite3_step(st) == SQLITE_ROW)
            chans[nch++] = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    st = NULL;
    if (sqlite3_prepare_v2(db, "DELETE FROM channel_members WHERE user_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->target_user_id);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    for (size_t i = 0; i < nch; i++) ocd_dbw_note_change(db, r, chans[i], j->target_user_id, 0);
    st = NULL;
    if (sqlite3_prepare_v2(db, "UPDATE users SET disabled=1 WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->target_user_id);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "agent.remove", j->user_id, j->target_user_id, NULL, 1, NULL);
    sqlite3_exec(db, "RELEASE agent_remove;", NULL, NULL, NULL);
    r->type = OCD_RES_USER_UPDATED;
    r->user_id = j->target_user_id;
    r->role = OCW_ROLE_MEMBER;
    r->disabled = 1;
    return r;
}

/* An app's user token (APPS.md §4): its person, live and a person, of an
 * install not uninstalled, and not past its life. OCD_RES_TOKEN_PRINCIPAL
 * with purpose "user", its id marked OCD_TOKEN_ID_USER. */
static ocd_dbres *user_token_lookup(sqlite3 *db, const ocd_job *j) {
    uint8_t hash[32];
    if (ocd_oauth_hash(j->token, j->token_len, hash) != 0) return agent_refuse(j, OCW_ERR_AUTH_INVALID_TOKEN);
    sqlite3_stmt *st = NULL;
    ocd_dbres *r = NULL;
    uint64_t last = 0, id = 0, now = dbw_now_ms();
    if (sqlite3_prepare_v2(db,
            "SELECT t.id, t.user_id, t.scopes, t.last_used_at_ms FROM app_user_tokens t JOIN users u ON u.id=t.user_id"
            " JOIN app_installs i ON i.id=t.install_id WHERE t.token_hash=?1 AND u.disabled=0 AND u.kind='human'"
            " AND i.uninstalled_at_ms=0 AND (t.expires_at_ms=0 OR t.expires_at_ms > ?2);", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_blob(st, 1, hash, sizeof hash, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)now);
        if (sqlite3_step(st) == SQLITE_ROW && (r = calloc(1, sizeof *r))) {
            r->conn_id = j->conn_id;
            r->type = OCD_RES_TOKEN_PRINCIPAL;
            id = (uint64_t)sqlite3_column_int64(st, 0);
            r->message_id = OCD_TOKEN_ID_USER | id;
            r->user_id = (uint64_t)sqlite3_column_int64(st, 1);
            r->tok_scopes = strdup((const char *)sqlite3_column_text(st, 2));
            last = (uint64_t)sqlite3_column_int64(st, 3);
            r->tok_purpose = strdup("user");
        }
    }
    sqlite3_finalize(st);
    if (!r) return agent_refuse(j, OCW_ERR_AUTH_INVALID_TOKEN);
    if (now >= last + TOKEN_USE_EVERY_MS) {
        st = NULL;
        if (sqlite3_prepare_v2(db, "UPDATE app_user_tokens SET last_used_at_ms=?2, last_used_from=?3 WHERE id=?1;", -1, &st,
                               NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)now);
            sqlite3_bind_text(st, 3, j->token_from ? j->token_from : "", -1, SQLITE_STATIC);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
    }
    return r;
}

ocd_dbres *ocd_dbw_process_token_lookup(sqlite3 *db, const ocd_job *j) {
    if (j->token && ocd_oauth_token_of(j->token, j->token_len) == OCD_OAUTH_TOKEN_USER) return user_token_lookup(db, j);
    size_t plen = strlen(OCW_PRINCIPAL_TOKEN_PREFIX);
    uint8_t raw[OCW_SESSION_TOKEN_LEN + 4], hash[OCD_SHA256_LEN];
    if (!j->token || j->token_len <= plen || memcmp(j->token, OCW_PRINCIPAL_TOKEN_PREFIX, plen) != 0 ||
        ocd_base64url_decode(j->token + plen, j->token_len - plen, raw, sizeof raw) != OCW_SESSION_TOKEN_LEN ||
        ocd_sha256(raw, OCW_SESSION_TOKEN_LEN, hash) != 0)
        return agent_refuse(j, OCW_ERR_AUTH_INVALID_TOKEN);
    sqlite3_stmt *st = NULL;
    ocd_dbres *r = NULL;
    uint64_t last = 0, id = 0;
    if (sqlite3_prepare_v2(db,
            "SELECT t.id, t.user_id, t.scopes, t.last_used_at_ms, t.purpose FROM principal_tokens t JOIN users u ON u.id=t.user_id"
            " WHERE t.token_hash=?1 AND u.disabled=0 AND u.kind IN ('agent','bot')"
            " AND (t.expires_at_ms=0 OR t.expires_at_ms > ?2);", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_blob(st, 1, hash, sizeof hash, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)dbw_now_ms());
        if (sqlite3_step(st) == SQLITE_ROW && (r = calloc(1, sizeof *r))) {
            r->conn_id = j->conn_id;
            r->type = OCD_RES_TOKEN_PRINCIPAL;
            id = (uint64_t)sqlite3_column_int64(st, 0);
            r->message_id = id;
            r->user_id = (uint64_t)sqlite3_column_int64(st, 1);
            r->tok_scopes = strdup((const char *)sqlite3_column_text(st, 2));
            last = (uint64_t)sqlite3_column_int64(st, 3);
            r->tok_purpose = strdup((const char *)sqlite3_column_text(st, 4));   /* "api", "bot" or "app" */
        }
    }
    sqlite3_finalize(st);
    if (!r) return agent_refuse(j, OCW_ERR_AUTH_INVALID_TOKEN);
    uint64_t now = dbw_now_ms();
    if (now >= last + TOKEN_USE_EVERY_MS) {
        st = NULL;
        if (sqlite3_prepare_v2(db, "UPDATE principal_tokens SET last_used_at_ms=?2, last_used_from=?3 WHERE id=?1;",
                               -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)now);
            sqlite3_bind_text (st, 3, j->token_from ? j->token_from : "", -1, SQLITE_STATIC);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
    }
    return r;
}

/*
 * The daemon as the MCP endpoint's authorization server. A client identifies
 * itself (registered, or by its metadata document); an authorize request waits
 * as an approval with an eight-letter code until the person enters that code
 * in their signed-in app and approves or declines; the page collects the
 * outcome and hands the client a one-minute authorization code; the token
 * endpoint exchanges it, with PKCE, for an hour's access token and a refresh
 * token for the connection's lifetime. Every secret is kept as its SHA-256. */

static ocd_dbres *oa_res(const ocd_job *j, int type) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = type;
    return r;
}

/* A refusal: `oauth` the OAuth error code (the token endpoint's) or the page's
 * sentence; `code` the reason a person's app is told. */
static ocd_dbres *oa_refuse(const ocd_job *j, const char *oauth, uint16_t code) {
    ocd_dbres *r = oa_res(j, OCD_RES_OAUTH_ERR);
    if (!r) return NULL;
    r->oa_error = strdup(oauth ? oauth : "");
    r->err_code = code;
    return r;
}

static void oa_bind_hash(sqlite3_stmt *st, int i, const char *secret) {
    uint8_t h[32];
    if (!secret || ocd_oauth_hash(secret, strlen(secret), h) != 0) memset(h, 0, sizeof h);
    sqlite3_bind_blob(st, i, h, sizeof h, SQLITE_TRANSIENT);
}

static char *oa_col(sqlite3_stmt *st, int i) {
    const char *t = (const char *)sqlite3_column_text(st, i);
    return strdup(t ? t : "");
}

/* Whether `uid` may connect an AI client as themself: a person (not a
 * visitor, an agent or the workspace), not removed. */
static int oa_person(sqlite3 *db, uint64_t uid) {
    sqlite3_stmt *st = NULL;
    int ok = 0;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM users WHERE id=?1 AND kind='human' AND disabled=0 AND is_system=0;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
        ok = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    return ok;
}

ocd_dbres *ocd_dbw_process_oauth_register(sqlite3 *db, const ocd_job *j) {
    char id[OCD_OAUTH_TOKEN_MAX];
    if (!j->oa_name || !j->oa_uris || ocd_oauth_mint(OCD_OAUTH_CLIENT_PREFIX, id, sizeof id) != 0)
        return oa_refuse(j, "server_error", OCW_ERR_INTERNAL);
    sqlite3_stmt *st = NULL;
    int ok = 0;
    if (sqlite3_prepare_v2(db,
            "INSERT INTO oauth_clients(client_id, kind, name, redirect_uris, created_at_ms, created_from)"
            " VALUES(?1, 'registered', ?2, ?3, ?4, ?5);", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, j->oa_name, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 3, j->oa_uris, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)dbw_now_ms());
        sqlite3_bind_text(st, 5, j->token_from ? j->token_from : "", -1, SQLITE_STATIC);
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st);
    if (!ok) return oa_refuse(j, "server_error", OCW_ERR_INTERNAL);
    ocd_dbres *r = oa_res(j, OCD_RES_OAUTH_CLIENT);
    if (r) { r->oa_client_id = strdup(id); r->oa_name = strdup(j->oa_name); r->oa_uris = strdup(j->oa_uris); }
    return r;
}

ocd_dbres *ocd_dbw_process_oauth_doc_store(sqlite3 *db, const ocd_job *j) {
    /* A fetch that failed comes here too, its sentence in oa_state, so the
     * request waiting on it is answered in order. */
    if (!j->oa_client_id || !j->oa_name || !j->oa_uris)
        return oa_refuse(j, j->oa_state ? j->oa_state : "The client's metadata document could not be read.", OCW_ERR_INTERNAL);
    sqlite3_stmt *st = NULL;
    uint64_t now = dbw_now_ms();
    int ok = 0;
    if (sqlite3_prepare_v2(db,
            "INSERT INTO oauth_clients(client_id, kind, name, redirect_uris, created_at_ms, fetched_at_ms)"
            " VALUES(?1, 'document', ?2, ?3, ?4, ?4)"
            " ON CONFLICT(client_id) DO UPDATE SET name=excluded.name, redirect_uris=excluded.redirect_uris,"
            "   fetched_at_ms=excluded.fetched_at_ms WHERE kind='document';", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, j->oa_client_id, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, j->oa_name, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 3, j->oa_uris, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)now);
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st);
    if (!ok) return oa_refuse(j, "server_error", OCW_ERR_INTERNAL);
    ocd_dbres *r = oa_res(j, OCD_RES_OAUTH_CLIENT);
    if (r) { r->oa_client_id = strdup(j->oa_client_id); r->oa_name = strdup(j->oa_name); r->oa_uris = strdup(j->oa_uris); }
    return r;
}

/* An authorize request, checked by the loop, against its client: a document
 * not yet fetched or a day old is fetched first; a redirect URI the client
 * did not declare is refused. Then a pending approval with a new handle and
 * code, ten minutes long. */
ocd_dbres *ocd_dbw_process_oauth_begin(sqlite3 *db, const ocd_job *j) {
    if (j->oa_app) return ocd_dbw_app_oauth_begin(db, j);
    if (!j->oa_client_id || !j->oa_redirect || !j->oa_challenge || !j->oa_state || !j->oa_resource)
        return oa_refuse(j, "The request is incomplete.", OCW_ERR_INTERNAL);
    uint64_t now = dbw_now_ms();
    /* Approvals an hour past their end are of no more use to anyone. */
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "DELETE FROM oauth_approvals WHERE expires_at_ms < ?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)(now > 3600000u ? now - 3600000u : 0));
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    st = NULL;
    char *name = NULL, *uris = NULL, *kind = NULL;
    uint64_t fetched = 0;
    if (sqlite3_prepare_v2(db, "SELECT name, redirect_uris, kind, fetched_at_ms FROM oauth_clients WHERE client_id=?1;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, j->oa_client_id, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) {
            name = oa_col(st, 0); uris = oa_col(st, 1); kind = oa_col(st, 2);
            fetched = (uint64_t)sqlite3_column_int64(st, 3);
        }
    }
    sqlite3_finalize(st);
    int is_doc = ocd_oauth_client_id_is_url(j->oa_client_id, 1);
    if (is_doc && (!name || (kind && strcmp(kind, "document") == 0 && now >= fetched + OCD_OAUTH_DOC_TTL_MS))) {
        free(name); free(uris); free(kind);
        return oa_res(j, OCD_RES_OAUTH_NEED_FETCH);
    }
    free(kind);
    if (!name || !uris) {
        free(name); free(uris);
        return oa_refuse(j, "This workspace does not know the client that sent you here.", OCW_ERR_INTERNAL);
    }
    if (!ocd_oauth_uris_has(uris, j->oa_redirect)) {
        free(name); free(uris);
        return oa_refuse(j, "The client asked to return somewhere it did not declare.", OCW_ERR_INTERNAL);
    }
    free(uris);
    char request[OCD_OAUTH_TOKEN_MAX], code[OCD_OAUTH_CODE_LEN + 1];
    int ok = 0;
    for (int tries = 0; tries < 4 && !ok; tries++) {
        if (ocd_oauth_mint(OCD_OAUTH_REQUEST_PREFIX, request, sizeof request) != 0 || ocd_oauth_approval_code(code) != 0) break;
        st = NULL;
        if (sqlite3_prepare_v2(db,
                "INSERT INTO oauth_approvals(request_hash, code_hash, client_id, client_name, redirect_uri, code_challenge,"
                " state, resource, created_at_ms, expires_at_ms, created_from)"
                " VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11);", -1, &st, NULL) == SQLITE_OK) {
            oa_bind_hash(st, 1, request);
            oa_bind_hash(st, 2, code);
            sqlite3_bind_text(st, 3, j->oa_client_id, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 4, name, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 5, j->oa_redirect, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 6, j->oa_challenge, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 7, j->oa_state, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 8, j->oa_resource, -1, SQLITE_STATIC);
            sqlite3_bind_int64(st, 9, (sqlite3_int64)now);
            sqlite3_bind_int64(st, 10, (sqlite3_int64)(now + OCD_OAUTH_PENDING_TTL_MS));
            sqlite3_bind_text(st, 11, j->token_from ? j->token_from : "", -1, SQLITE_STATIC);
            ok = sqlite3_step(st) == SQLITE_DONE;   /* a code taken already: another try */
        }
        sqlite3_finalize(st);
    }
    if (!ok) { free(name); return oa_refuse(j, "The workspace could not take the request just now.", OCW_ERR_INTERNAL); }
    ocd_dbres *r = oa_res(j, OCD_RES_OAUTH_PAGE);
    if (!r) { free(name); return NULL; }
    r->oa_page = OCD_OAUTH_PAGE_PENDING;
    r->oa_name = name;
    r->oa_request = strdup(request);
    r->oa_code = strdup(code);
    return r;
}

/* The page reloading itself, by its handle: still pending (the client's name;
 * the code, kept hashed only, is the page's to carry in its reload), expired,
 * or acted on -- collected once, as a redirect with an authorization code or
 * access_denied. */
ocd_dbres *ocd_dbw_process_oauth_poll(sqlite3 *db, const ocd_job *j) {
    sqlite3_stmt *st = NULL;
    uint64_t now = dbw_now_ms();
    ocd_dbres *r = NULL;
    if (!j->oa_request) return oa_refuse(j, "This request is not one this workspace made.", OCW_ERR_INTERNAL);
    if (sqlite3_prepare_v2(db,
            "SELECT id, status, expires_at_ms, client_name, redirect_uri, state, user_only FROM oauth_approvals WHERE request_hash=?1;",
            -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        return oa_refuse(j, "The workspace could not look the request up.", OCW_ERR_INTERNAL);
    }
    oa_bind_hash(st, 1, j->oa_request);
    if (sqlite3_step(st) != SQLITE_ROW) {
        sqlite3_finalize(st);
        return oa_refuse(j, "This request is not one this workspace made, or it is over.", OCW_ERR_INTERNAL);
    }
    uint64_t id = (uint64_t)sqlite3_column_int64(st, 0);
    int status = sqlite3_column_int(st, 1);
    uint64_t expires = (uint64_t)sqlite3_column_int64(st, 2);
    char *name = oa_col(st, 3), *redirect = oa_col(st, 4), *state = oa_col(st, 5);
    int as_you = sqlite3_column_int(st, 6);
    sqlite3_finalize(st);
    if (status == 0 && now < expires) {
        r = oa_res(j, OCD_RES_OAUTH_PAGE);
        if (r) { r->oa_page = as_you ? OCD_OAUTH_PAGE_APP_AS_YOU : OCD_OAUTH_PAGE_PENDING; r->oa_name = name; name = NULL; }
    } else if (status == 1 || status == 2) {
        /* Collected once: the next reload finds it over. */
        char code[OCD_OAUTH_TOKEN_MAX] = "";
        int ok = status == 2 || ocd_oauth_mint(OCD_OAUTH_CODE_PREFIX, code, sizeof code) == 0;
        st = NULL;
        if (ok && sqlite3_prepare_v2(db,
                "UPDATE oauth_approvals SET status=3, auth_code_hash=?2, auth_code_until=?3 WHERE id=?1 AND status IN (1,2);",
                -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
            if (status == 1) oa_bind_hash(st, 2, code);
            else sqlite3_bind_null(st, 2);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)(status == 1 ? now + OCD_OAUTH_CODE_TTL_MS : 0));
            ok = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1;
        } else ok = 0;
        sqlite3_finalize(st);
        if (!ok) r = oa_refuse(j, "The workspace could not finish the request.", OCW_ERR_INTERNAL);
        else if ((r = oa_res(j, OCD_RES_OAUTH_REDIRECT))) {
            r->oa_redirect = redirect; redirect = NULL;
            r->oa_state = state; state = NULL;
            if (status == 1) r->oa_code = strdup(code);
            else r->oa_error = strdup("access_denied");
        }
    } else if (status == 0) {
        r = oa_res(j, OCD_RES_OAUTH_PAGE);
        if (r) r->oa_page = OCD_OAUTH_PAGE_EXPIRED;
    } else {
        r = oa_refuse(j, "This request is over: start again from the AI client.", OCW_ERR_INTERNAL);
    }
    free(name); free(redirect); free(state);
    return r;
}

/* The approval a person's code names, pending and in time: its id, the
 * client's name and where it returns. 0, or -1. */
static int oa_pending(sqlite3 *db, const char *typed, uint64_t *id, char **name, char **redirect) {
    char code[OCD_OAUTH_CODE_LEN + 1];
    if (!typed || ocd_oauth_code_normalize(typed, code) != 0) return -1;
    sqlite3_stmt *st = NULL;
    int found = 0;
    if (sqlite3_prepare_v2(db,
            "SELECT id, client_name, redirect_uri FROM oauth_approvals WHERE code_hash=?1 AND status=0 AND expires_at_ms > ?2"
            " AND app_key='';",
            -1, &st, NULL) == SQLITE_OK) {
        oa_bind_hash(st, 1, code);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)dbw_now_ms());
        if (sqlite3_step(st) == SQLITE_ROW) {
            *id = (uint64_t)sqlite3_column_int64(st, 0);
            if (name) *name = oa_col(st, 1);
            if (redirect) *redirect = oa_col(st, 2);
            found = 1;
        }
    }
    sqlite3_finalize(st);
    return found ? 0 : -1;
}

ocd_dbres *ocd_dbw_process_oauth_code_find(sqlite3 *db, const ocd_job *j) {
    if (!oa_person(db, j->user_id)) return oa_refuse(j, NULL, OCW_ERR_FORBIDDEN);
    uint64_t id = 0;
    char *name = NULL, *redirect = NULL;
    if (oa_pending(db, j->oa_code, &id, &name, &redirect) != 0) return oa_refuse(j, NULL, OCW_ERR_UNKNOWN_CODE);
    ocd_dbres *r = oa_res(j, OCD_RES_OAUTH_APPROVAL);
    if (!r) { free(name); free(redirect); return NULL; }
    r->oa_name = name;
    r->oa_redirect = redirect;
    r->oa_code = strdup(j->oa_code);
    return r;
}

ocd_dbres *ocd_dbw_process_oauth_decide(sqlite3 *db, const ocd_job *j) {
    if (!oa_person(db, j->user_id)) return oa_refuse(j, NULL, OCW_ERR_FORBIDDEN);
    if (j->oa_approve && !ocd_oauth_lifetime_ok(j->oa_lifetime)) return oa_refuse(j, NULL, OCW_ERR_BAD_LIFETIME);
    uint64_t id = 0;
    char *name = NULL;
    if (oa_pending(db, j->oa_code, &id, &name, NULL) != 0) return oa_refuse(j, NULL, OCW_ERR_UNKNOWN_CODE);
    sqlite3_stmt *st = NULL;
    int ok = 0;
    if (sqlite3_prepare_v2(db, "UPDATE oauth_approvals SET status=?2, approved_by=?3, lifetime_days=?4 WHERE id=?1 AND status=0;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        sqlite3_bind_int(st, 2, j->oa_approve ? 1 : 2);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)(j->oa_approve ? j->oa_lifetime : 0));
        ok = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1;
    }
    sqlite3_finalize(st);
    if (!ok) { free(name); return oa_refuse(j, NULL, OCW_ERR_UNKNOWN_CODE); }
    char detail[64];
    if (j->oa_lifetime) snprintf(detail, sizeof detail, "lifetime=%u days", j->oa_lifetime);
    else snprintf(detail, sizeof detail, "lifetime=never");
    ocd_dbw_audit_actor(db, OCD_AUDIT_ACCOUNT, j->oa_approve ? "mcp.connection_approve" : "mcp.connection_decline",
                j->user_id, 0, name, 1, j->oa_approve ? detail : NULL);
    ocd_dbres *r = oa_res(j, OCD_RES_OAUTH_DECIDED);
    if (r) { r->oa_name = name; name = NULL; r->oa_approve_echo = j->oa_approve; }
    free(name);
    return r;
}

/* A new access token for connection `conn`, its refresh token rotated: both
 * into `r` (shown once), only their hashes kept. 0, or -1. */
static int oa_issue(sqlite3 *db, uint64_t conn, ocd_dbres *r) {
    char access[OCD_OAUTH_TOKEN_MAX], refresh[OCD_OAUTH_TOKEN_MAX];
    if (ocd_oauth_mint(OCD_OAUTH_ACCESS_PREFIX, access, sizeof access) != 0 ||
        ocd_oauth_mint(OCD_OAUTH_REFRESH_PREFIX, refresh, sizeof refresh) != 0)
        return -1;
    uint64_t now = dbw_now_ms();
    sqlite3_stmt *st = NULL;
    int ok = 0;
    if (sqlite3_prepare_v2(db, "DELETE FROM mcp_access_tokens WHERE connection_id=?1 AND expires_at_ms <= ?2;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)conn);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)now);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    st = NULL;
    if (sqlite3_prepare_v2(db, "INSERT INTO mcp_access_tokens(token_hash, connection_id, expires_at_ms) VALUES(?1, ?2, ?3);",
                           -1, &st, NULL) == SQLITE_OK) {
        oa_bind_hash(st, 1, access);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)conn);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)(now + OCD_OAUTH_ACCESS_TTL_MS));
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st);
    st = NULL;
    if (ok && sqlite3_prepare_v2(db, "UPDATE mcp_connections SET refresh_hash=?2 WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)conn);
        oa_bind_hash(st, 2, refresh);
        ok = sqlite3_step(st) == SQLITE_DONE;
    } else ok = 0;
    sqlite3_finalize(st);
    if (!ok) return -1;
    r->oa_access = strdup(access);
    r->oa_refresh = strdup(refresh);
    return r->oa_access && r->oa_refresh ? 0 : -1;
}

ocd_dbres *ocd_dbw_process_oauth_exchange(sqlite3 *db, const ocd_job *j) {
    if (!j->oa_code || !j->oa_verifier || !j->oa_redirect || !j->oa_client_id) return oa_refuse(j, "invalid_request", 0);
    sqlite3_stmt *st = NULL;
    uint64_t now = dbw_now_ms();
    uint64_t id = 0, user = 0, until = 0;
    uint32_t days = 0;
    char *client = NULL, *name = NULL, *redirect = NULL, *challenge = NULL, *resource = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT id, approved_by, lifetime_days, auth_code_until, client_id, client_name, redirect_uri, code_challenge, resource"
            " FROM oauth_approvals WHERE auth_code_hash=?1 AND status=3 AND app_key='';", -1, &st, NULL) == SQLITE_OK) {
        oa_bind_hash(st, 1, j->oa_code);
        if (sqlite3_step(st) == SQLITE_ROW) {
            id = (uint64_t)sqlite3_column_int64(st, 0);
            user = (uint64_t)sqlite3_column_int64(st, 1);
            days = (uint32_t)sqlite3_column_int64(st, 2);
            until = (uint64_t)sqlite3_column_int64(st, 3);
            client = oa_col(st, 4); name = oa_col(st, 5); redirect = oa_col(st, 6);
            challenge = oa_col(st, 7); resource = oa_col(st, 8);
        }
    }
    sqlite3_finalize(st);
    if (!id) return oa_refuse(j, "invalid_grant", 0);
    /* Single use: whatever happens next, this code is spent. */
    st = NULL;
    if (sqlite3_prepare_v2(db, "UPDATE oauth_approvals SET auth_code_hash=NULL WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    ocd_dbres *r = NULL;
    if (now > until || strcmp(client, j->oa_client_id) != 0 || strcmp(redirect, j->oa_redirect) != 0 ||
        (j->oa_resource && j->oa_resource[0] && strcmp(j->oa_resource, resource) != 0) ||
        !ocd_oauth_pkce_ok(j->oa_verifier, challenge) || !oa_person(db, user)) {
        r = oa_refuse(j, "invalid_grant", 0);
    } else {
        sqlite3_exec(db, "SAVEPOINT oauth_exchange;", NULL, NULL, NULL);
        st = NULL;
        uint64_t conn = 0;
        if (sqlite3_prepare_v2(db,
                "INSERT INTO mcp_connections(user_id, client_id, client_name, resource, lifetime_days, expires_at_ms, created_at_ms)"
                " VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7);", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)user);
            sqlite3_bind_text(st, 2, client, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 3, name, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 4, resource, -1, SQLITE_STATIC);
            sqlite3_bind_int64(st, 5, (sqlite3_int64)days);
            sqlite3_bind_int64(st, 6, (sqlite3_int64)(days ? now + (uint64_t)days * 86400000u : 0));
            sqlite3_bind_int64(st, 7, (sqlite3_int64)now);
            if (sqlite3_step(st) == SQLITE_DONE) conn = (uint64_t)sqlite3_last_insert_rowid(db);
        }
        sqlite3_finalize(st);
        r = oa_res(j, OCD_RES_OAUTH_TOKENS);
        if (r && (!conn || oa_issue(db, conn, r) != 0)) {
            sqlite3_exec(db, "ROLLBACK TO oauth_exchange;", NULL, NULL, NULL);
            ocd_dbres_free(r);
            r = oa_refuse(j, "server_error", 0);
        }
        sqlite3_exec(db, "RELEASE oauth_exchange;", NULL, NULL, NULL);
    }
    free(client); free(name); free(redirect); free(challenge); free(resource);
    return r;
}

ocd_dbres *ocd_dbw_process_oauth_refresh(sqlite3 *db, const ocd_job *j) {
    if (!j->oa_refresh || !j->oa_client_id) return oa_refuse(j, "invalid_request", 0);
    sqlite3_stmt *st = NULL;
    uint64_t now = dbw_now_ms();
    uint64_t conn = 0, user = 0, expires = 0, revoked = 0;
    char *client = NULL, *resource = NULL, *name = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT id, user_id, expires_at_ms, revoked_at_ms, client_id, resource, client_name FROM mcp_connections"
            " WHERE refresh_hash=?1;", -1, &st, NULL) == SQLITE_OK) {
        oa_bind_hash(st, 1, j->oa_refresh);
        if (sqlite3_step(st) == SQLITE_ROW) {
            conn = (uint64_t)sqlite3_column_int64(st, 0);
            user = (uint64_t)sqlite3_column_int64(st, 1);
            expires = (uint64_t)sqlite3_column_int64(st, 2);
            revoked = (uint64_t)sqlite3_column_int64(st, 3);
            client = oa_col(st, 4); resource = oa_col(st, 5); name = oa_col(st, 6);
        }
    }
    sqlite3_finalize(st);
    const char *why = !conn ? "unknown" : revoked ? "revoked" : (expires && now >= expires) ? "expired"
                    : strcmp(client, j->oa_client_id) != 0 ? "another client"
                    : (j->oa_resource && j->oa_resource[0] && strcmp(j->oa_resource, resource) != 0) ? "another resource"
                    : !oa_person(db, user) ? "removed" : NULL;
    ocd_dbres *r = NULL;
    if (why) {
        /* Refused: audited, the person as actor when the token was theirs. */
        char detail[96];
        snprintf(detail, sizeof detail, "refresh refused: %s", why);
        if (user) ocd_dbw_audit_actor(db, OCD_AUDIT_SECURITY, "mcp.refresh_refused", user, 0, name, 0, detail);
        else ocd_dbw_audit_log(db, OCD_AUDIT_SECURITY, "mcp.refresh_refused", 0, NULL, 0, NULL, 0, detail);
        r = oa_refuse(j, "invalid_grant", 0);
    } else {
        r = oa_res(j, OCD_RES_OAUTH_TOKENS);
        if (r && oa_issue(db, conn, r) != 0) { ocd_dbres_free(r); r = oa_refuse(j, "server_error", 0); }
    }
    free(client); free(resource); free(name);
    return r;
}

/* The lookup a person's access token authenticates with at /mcp: the token in
 * time, its connection neither revoked nor past its lifetime, its person a
 * person still. Never cached. The connection's last use is written at most
 * once a minute. */
ocd_dbres *ocd_dbw_process_oauth_lookup(sqlite3 *db, const ocd_job *j) {
    if (!j->token || ocd_oauth_token_of(j->token, j->token_len) != OCD_OAUTH_TOKEN_PERSON) return agent_refuse(j, OCW_ERR_AUTH_INVALID_TOKEN);
    sqlite3_stmt *st = NULL;
    uint64_t now = dbw_now_ms(), conn = 0, last = 0;
    ocd_dbres *r = NULL;
    uint8_t h[32];
    if (ocd_oauth_hash(j->token, j->token_len, h) != 0) return agent_refuse(j, OCW_ERR_AUTH_INVALID_TOKEN);
    if (sqlite3_prepare_v2(db,
            "SELECT c.id, c.user_id, c.client_name, c.last_used_at_ms FROM mcp_access_tokens t"
            " JOIN mcp_connections c ON c.id=t.connection_id JOIN users u ON u.id=c.user_id"
            " WHERE t.token_hash=?1 AND t.expires_at_ms > ?2 AND c.revoked_at_ms=0"
            "   AND (c.expires_at_ms=0 OR c.expires_at_ms > ?2) AND u.kind='human' AND u.disabled=0;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_blob(st, 1, h, sizeof h, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)now);
        if (sqlite3_step(st) == SQLITE_ROW && (r = oa_res(j, OCD_RES_TOKEN_PRINCIPAL))) {
            conn = (uint64_t)sqlite3_column_int64(st, 0);
            r->message_id = conn;
            r->user_id = (uint64_t)sqlite3_column_int64(st, 1);
            r->oa_name = oa_col(st, 2);
            r->oa_person = 1;
            last = (uint64_t)sqlite3_column_int64(st, 3);
        }
    }
    sqlite3_finalize(st);
    if (!r) return agent_refuse(j, OCW_ERR_AUTH_INVALID_TOKEN);
    if (now >= last + TOKEN_USE_EVERY_MS) {
        st = NULL;
        if (sqlite3_prepare_v2(db, "UPDATE mcp_connections SET last_used_at_ms=?2, last_used_from=?3 WHERE id=?1;",
                               -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)conn);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)now);
            sqlite3_bind_text (st, 3, j->token_from ? j->token_from : "", -1, SQLITE_STATIC);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
    }
    return r;
}

/* The connections still in force: the caller's own, or with `all` (an owner
 * or admin) everyone's. */
static void oa_list_into(sqlite3 *db, ocd_dbres *r, uint64_t uid, int all) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT c.id, c.user_id, COALESCE(u.display_name, u.subject), c.client_name, c.created_at_ms, c.last_used_at_ms,"
            " c.expires_at_ms, c.lifetime_days FROM mcp_connections c JOIN users u ON u.id=c.user_id"
            " WHERE c.revoked_at_ms=0 AND (c.expires_at_ms=0 OR c.expires_at_ms > ?2) AND (?3=1 OR c.user_id=?1)"
            " ORDER BY c.created_at_ms DESC, c.id DESC LIMIT 500;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)uid);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)dbw_now_ms());
        sqlite3_bind_int(st, 3, all ? 1 : 0);
        while (sqlite3_step(st) == SQLITE_ROW) {
            ocd_conn_row *g = realloc(r->oa_conns, (r->n_oa_conns + 1) * sizeof *g);
            if (!g) break;
            r->oa_conns = g;
            ocd_conn_row *c = &r->oa_conns[r->n_oa_conns++];
            c->id = (uint64_t)sqlite3_column_int64(st, 0);
            c->user_id = (uint64_t)sqlite3_column_int64(st, 1);
            c->user_name = oa_col(st, 2);
            c->client_name = oa_col(st, 3);
            c->created_ms = (uint64_t)sqlite3_column_int64(st, 4);
            c->last_used_ms = (uint64_t)sqlite3_column_int64(st, 5);
            c->expires_ms = (uint64_t)sqlite3_column_int64(st, 6);
            c->lifetime_days = (uint32_t)sqlite3_column_int64(st, 7);
        }
    }
    sqlite3_finalize(st);
}

ocd_dbres *ocd_dbw_process_oauth_list(sqlite3 *db, const ocd_job *j) {
    if (j->oa_all && ocd_dbw_get_role(db, j->user_id) < OCW_ROLE_ADMIN) return oa_refuse(j, NULL, OCW_ERR_FORBIDDEN);
    ocd_dbres *r = oa_res(j, OCD_RES_OAUTH_LIST);
    if (!r) return NULL;
    r->oa_approve_echo = j->oa_all;
    oa_list_into(db, r, j->user_id, j->oa_all);
    return r;
}

/* Revoking: one's own, or anyone's as an owner or admin. Audited in the
 * account family for one's own, the administrative for another's. */
ocd_dbres *ocd_dbw_process_oauth_revoke(sqlite3 *db, const ocd_job *j) {
    int admin = ocd_dbw_get_role(db, j->user_id) >= OCW_ROLE_ADMIN;
    if (j->oa_all && !admin) return oa_refuse(j, NULL, OCW_ERR_FORBIDDEN);
    sqlite3_stmt *st = NULL;
    uint64_t owner = 0;
    char *name = NULL;
    if (sqlite3_prepare_v2(db, "SELECT user_id, client_name FROM mcp_connections WHERE id=?1 AND revoked_at_ms=0;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->oa_conn_id);
        if (sqlite3_step(st) == SQLITE_ROW) { owner = (uint64_t)sqlite3_column_int64(st, 0); name = oa_col(st, 1); }
    }
    sqlite3_finalize(st);
    if (!owner || (owner != j->user_id && !admin)) { free(name); return oa_refuse(j, NULL, OCW_ERR_UNKNOWN_CONNECTION); }
    sqlite3_exec(db, "SAVEPOINT oauth_revoke;", NULL, NULL, NULL);
    st = NULL;
    if (sqlite3_prepare_v2(db, "UPDATE mcp_connections SET revoked_at_ms=?2, refresh_hash=NULL WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->oa_conn_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)dbw_now_ms());
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    st = NULL;
    if (sqlite3_prepare_v2(db, "DELETE FROM mcp_access_tokens WHERE connection_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->oa_conn_id);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    sqlite3_exec(db, "RELEASE oauth_revoke;", NULL, NULL, NULL);
    char detail[48];
    snprintf(detail, sizeof detail, "connection=%llu", (unsigned long long)j->oa_conn_id);
    ocd_dbw_audit_actor(db, owner == j->user_id ? OCD_AUDIT_ACCOUNT : OCD_AUDIT_ADMIN, "mcp.connection_revoke", j->user_id,
                owner, name, 1, detail);
    free(name);
    ocd_dbres *r = oa_res(j, OCD_RES_OAUTH_LIST);
    if (!r) return NULL;
    r->oa_approve_echo = j->oa_all;
    oa_list_into(db, r, j->user_id, j->oa_all);
    return r;
}
