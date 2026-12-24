/* The database writer (dbwriter.h): writing messages -- sending, replying,
 * editing, deleting and restoring, reactions, pins, moving, polls (REQ-225),
 * to-dos, unfurls and typing. */

#include "ocd/dbwriter.priv.h"

/* Record what a forward points at (REQ-057), inside the send's transaction.
 *
 * The forwarder's read access to the SOURCE is checked with the same gate every
 * other read uses. Without it, forwarding is a way to read a channel you were
 * never in: ask the daemon to quote it at you and it obligingly does.
 *
 * A source that cannot be read, or no longer exists, is NOT an error. The
 * message sends as an ordinary message with no reference — refusing would turn
 * a stale permalink into a failure the sender cannot act on, and a forward of
 * something since deleted is a nuisance, not an attack.
 *
 * The author, the excerpt and the attachment count are read here rather than
 * taken from the client, and they are a SNAPSHOT: editing the original later
 * does not rewrite what was forwarded. The excerpt is truncated on a UTF-8
 * boundary — splitting a sequence would put invalid bytes in a TEXT column. */
#define FORWARD_EXCERPT_MAX 240

/* Everyone a message named but could not reach, distinct: the notice lists
 * eight, and a group can name more (REQ-308). */
typedef struct { uint64_t *ids; size_t n, cap; } unreached_set;

static void thread_stats(sqlite3 *db, uint64_t root, uint32_t *count, uint64_t *last);
static void owh_message(sqlite3 *db, uint64_t mid, int what);
static void owh_reaction(sqlite3 *db, uint64_t channel_id, uint64_t mid, uint64_t uid, const char *emoji, int added);
static void store_keyword_hits(sqlite3 *db, uint64_t mid, uint64_t channel_id,
                               uint64_t author_id, const void *body, size_t body_len,
                               uint64_t ts);
static void fill_unresolved_context(sqlite3 *db, uint64_t channel_id,
                                    ocw_mention_unresolved *unres);
static void link_attachments(sqlite3 *db, uint64_t mid, uint64_t channel_id,
                             uint64_t uploader_id, const uint64_t *ids, uint16_t n);
static void drop_draft(sqlite3 *db, uint64_t user_id, uint64_t channel_id, uint64_t thread_root);

/* Record whether message `mid` is an action (REQ-058, ARCH-115), from the row
 * as it stands: any earlier answer is replaced, so send, edit and restore all
 * call this one function and an edit that adds or removes "/me" needs nothing
 * of its own. The caller holds the transaction. A call event is never an
 * action, and a tombstone has no body to be one. */

void ocd_dbw_store_action(sqlite3 *db, uint64_t mid) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "DELETE FROM actions WHERE message_id=?1;", -1, &st, NULL) != SQLITE_OK) return;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
    sqlite3_step(st);
    sqlite3_finalize(st);
    {   /* An encrypted DM's body is ciphertext: no action to find in it. */
        uint64_t cid = 0;
        if (sqlite3_prepare_v2(db, "SELECT channel_id FROM messages WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
            if (sqlite3_step(st) == SQLITE_ROW) cid = (uint64_t)sqlite3_column_int64(st, 0);
        }
        sqlite3_finalize(st);
        st = NULL;
        if (cid && ocd_dbw_channel_is_e2e(db, cid)) return;
    }
    if (sqlite3_prepare_v2(db,
            "INSERT INTO actions(message_id, channel_id, actor_id, actor_name, text_start, text_len, created_at_ms) "
            "SELECT id, channel_id, author_id, NULLIF(author_name, ''), ?2, ?3, created_at_ms "
            "FROM messages WHERE id=?1;", -1, &st, NULL) != SQLITE_OK)
        return;
    sqlite3_stmt *q = NULL;
    uint32_t start = 0, tlen = 0;
    int is = 0;
    if (sqlite3_prepare_v2(db, "SELECT body FROM messages WHERE id=?1 AND kind=0 AND body IS NOT NULL;",
                           -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(q, 1, (sqlite3_int64)mid);
        if (sqlite3_step(q) == SQLITE_ROW)
            is = oct_action_parse((const char *)sqlite3_column_blob(q, 0), (size_t)sqlite3_column_bytes(q, 0),
                                 &start, &tlen);
        sqlite3_finalize(q);
    }
    if (is) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
        sqlite3_bind_int64(st, 2, start);
        sqlite3_bind_int64(st, 3, tlen);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
}

/* Whether job `j`'s poll is one the daemon will store: two to ten options,
 * each named and within OCW_POLL_OPTION_MAX, a question, no files or forward
 * riding on it, and a deadline, if any, still to come. */
static int poll_options_valid(const ocd_job *j) {
    if (j->n_poll_opts < 2 || j->n_poll_opts > OCW_POLL_MAX_OPTIONS) return 0;
    for (uint8_t i = 0; i < j->n_poll_opts; i++) {
        size_t n = j->poll_opts[i] ? strlen(j->poll_opts[i]) : 0;
        if (n == 0 || n > OCW_POLL_OPTION_MAX) return 0;
    }
    return 1;
}

static int poll_valid(const ocd_job *j, uint64_t now) {
    if (!poll_options_valid(j)) return 0;
    if (!j->body_len || j->n_attach || j->src_message) return 0;
    if (j->poll_close_at_ms && j->poll_close_at_ms <= now) return 0;
    return 1;
}

/* Poll `mid`'s options, as job `j` names them, in the caller's transaction. */
static void store_poll_options(sqlite3 *db, uint64_t mid, const ocd_job *j) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "INSERT INTO poll_options(message_id, idx, label) VALUES(?1, ?2, ?3);",
                           -1, &st, NULL) != SQLITE_OK)
        return;
    for (uint8_t i = 0; i < j->n_poll_opts; i++) {
        sqlite3_reset(st);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
        sqlite3_bind_int(st, 2, i);
        sqlite3_bind_text(st, 3, j->poll_opts[i], -1, SQLITE_STATIC);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
}

/* The poll beside message `mid`, in the caller's transaction. */
static void store_poll(sqlite3 *db, uint64_t mid, uint64_t channel_id, const ocd_job *j, uint64_t ts) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "INSERT INTO polls(message_id, channel_id, multi, anonymous, close_at_ms, created_at_ms) "
            "VALUES(?1, ?2, ?3, ?4, NULLIF(?5, 0), ?6);", -1, &st, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)channel_id);
    sqlite3_bind_int(st, 3, (j->poll_flags & OCW_POLL_MULTI) ? 1 : 0);
    sqlite3_bind_int(st, 4, (j->poll_flags & OCW_POLL_ANONYMOUS) ? 1 : 0);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)j->poll_close_at_ms);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)ts);
    sqlite3_step(st);
    sqlite3_finalize(st);
    store_poll_options(db, mid, j);
}

/* A poll's rows go with its message: on a delete, in the caller's transaction. */
static void drop_poll(sqlite3 *db, uint64_t mid) {
    static const char *const sql[] = {
        /* Not a poll's, but a message's that goes with it on a delete too:
         * whoever folded it away (migration 0070). */
        "DELETE FROM collapsed_messages WHERE message_id=?1;",
        "DELETE FROM poll_votes WHERE message_id=?1;",
        "DELETE FROM poll_options WHERE message_id=?1;",
        "DELETE FROM polls WHERE message_id=?1;",
    };
    for (size_t i = 0; i < sizeof sql / sizeof sql[0]; i++) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, sql[i], -1, &st, NULL) != SQLITE_OK) continue;
        sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
}

/* Append message `mid`'s poll -- definition and tallies, read back from the
 * tables -- if it has one. One function for the live send, a vote and every
 * replay, as ocd_dbw_append_forward is. `viewer` nonzero: the result is for that user,
 * so their own selection rides along (OCW_POLL_HAS_MINE); 0 for one that goes
 * to the whole conversation. */
void ocd_dbw_append_poll(sqlite3 *db, ocd_dbres *r, uint64_t mid, uint64_t channel_id, uint64_t viewer) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT multi, anonymous, COALESCE(close_at_ms, 0) FROM polls WHERE message_id=?1;",
                           -1, &st, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
    if (sqlite3_step(st) != SQLITE_ROW) { sqlite3_finalize(st); return; }
    struct ocd_replay_poll *g = realloc(r->rpoll, (r->n_rpoll + 1) * sizeof *g);
    if (!g) { sqlite3_finalize(st); return; }
    r->rpoll = g;
    struct ocd_replay_poll *p = &g[r->n_rpoll++];
    memset(p, 0, sizeof *p);
    p->message_id = mid;
    p->channel_id = channel_id;
    if (sqlite3_column_int(st, 0)) p->flags |= OCW_POLL_MULTI;
    if (sqlite3_column_int(st, 1)) p->flags |= OCW_POLL_ANONYMOUS;
    p->close_at_ms = (uint64_t)sqlite3_column_int64(st, 2);
    sqlite3_finalize(st);

    if (sqlite3_prepare_v2(db,
            "SELECT o.idx, o.label, o.carried + (SELECT COUNT(*) FROM poll_votes v WHERE v.message_id=o.message_id AND v.idx=o.idx) "
            "FROM poll_options o WHERE o.message_id=?1 ORDER BY o.idx;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
        while (sqlite3_step(st) == SQLITE_ROW && p->n_options < OCW_POLL_MAX_OPTIONS) {
            const char *l = (const char *)sqlite3_column_text(st, 1);
            p->labels[p->n_options] = strdup(l ? l : "");
            p->counts[p->n_options] = (uint32_t)sqlite3_column_int64(st, 2);
            p->n_options++;
        }
        sqlite3_finalize(st);
    }
    if (sqlite3_prepare_v2(db, "SELECT COUNT(DISTINCT user_id) + (SELECT COALESCE(CASE WHEN (SELECT multi FROM polls WHERE message_id=?1) THEN MAX(carried) ELSE SUM(carried) END, 0) "
                               "FROM poll_options WHERE message_id=?1) FROM poll_votes WHERE message_id=?1;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
        if (sqlite3_step(st) == SQLITE_ROW) p->voters = (uint32_t)sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    if (viewer) {
        p->flags |= OCW_POLL_HAS_MINE;
        if (sqlite3_prepare_v2(db, "SELECT idx FROM poll_votes WHERE message_id=?1 AND user_id=?2;",
                               -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)viewer);
            while (sqlite3_step(st) == SQLITE_ROW) {
                int i = sqlite3_column_int(st, 0);
                if (i >= 0 && i < OCW_POLL_MAX_OPTIONS) p->mine |= (uint16_t)(1u << i);
            }
            sqlite3_finalize(st);
        }
    }
}

/* Whether body `b` makes a to-do list, and if it is one the daemon refuses, why:
 * 0 for an ordinary message or a good list (*is_list set for the latter), else
 * the error to answer the send with. */
static uint16_t todo_check(const uint8_t *b, size_t n, oct_todo_parsed *tp, int *is_list) {
    *is_list = 0;
    int k = oct_todo_parse((const char *)b, n, tp);
    if (k == OCT_TODO_NONE) return 0;
    if (k == OCT_TODO_DUP) return OCW_ERR_TODO_DUPLICATE;
    if (k != OCT_TODO_OK) return OCW_ERR_TODO_INVALID;
    *is_list = 1;
    return 0;
}

/* The list body `b` makes, beside message `mid`, in the caller's transaction. */
static void store_todo(sqlite3 *db, uint64_t mid, uint64_t channel_id, uint64_t author,
                       const uint8_t *b, const oct_todo_parsed *tp, uint64_t ts) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "INSERT INTO todo_lists(message_id, channel_id, author_id, title, created_at_ms) "
            "VALUES(?1, ?2, ?3, ?4, ?5);", -1, &st, NULL) != SQLITE_OK) return;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)channel_id);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)author);
    sqlite3_bind_text (st, 4, (const char *)b + tp->title.off, (int)tp->title.len, SQLITE_STATIC);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)ts);
    sqlite3_step(st);
    sqlite3_finalize(st);
    if (sqlite3_prepare_v2(db,
            "INSERT INTO todo_tasks(message_id, idx, name, description) VALUES(?1, ?2, ?3, ?4);",
            -1, &st, NULL) != SQLITE_OK) return;
    for (uint16_t i = 0; i < tp->n_tasks; i++) {
        sqlite3_reset(st);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
        sqlite3_bind_int  (st, 2, i);
        sqlite3_bind_text (st, 3, (const char *)b + tp->name[i].off, (int)tp->name[i].len, SQLITE_STATIC);
        sqlite3_bind_text (st, 4, (const char *)b + tp->desc[i].off, (int)tp->desc[i].len, SQLITE_STATIC);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
}

/* Append message `mid`'s list -- its whole state, read back from the tables --
 * if it has one and the message stands: one entry per OCW_TODO_CHUNK tasks. One
 * function for the send, every change and every replay, as ocd_dbw_append_poll is. */
void ocd_dbw_append_todo(sqlite3 *db, ocd_dbres *r, uint64_t mid) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT t.channel_id, t.author_id, t.title, (SELECT COUNT(*) FROM todo_tasks k WHERE k.message_id=t.message_id) "
            "  FROM todo_lists t JOIN messages m ON m.id = t.message_id "
            " WHERE t.message_id=?1 AND m.deleted_at_ms IS NULL;", -1, &st, NULL) != SQLITE_OK) return;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
    if (sqlite3_step(st) != SQLITE_ROW) { sqlite3_finalize(st); return; }
    uint64_t ch = (uint64_t)sqlite3_column_int64(st, 0), au = (uint64_t)sqlite3_column_int64(st, 1);
    const char *tt = (const char *)sqlite3_column_text(st, 2);
    char *title = strdup(tt ? tt : "");
    int total = sqlite3_column_int(st, 3);
    sqlite3_finalize(st);
    if (!title) return;
    if (total > (int)OCW_TODO_MAX_TASKS) total = (int)OCW_TODO_MAX_TASKS;
    size_t chunks = total ? ((size_t)total + OCW_TODO_CHUNK - 1) / OCW_TODO_CHUNK : 1;
    struct ocd_replay_todo *g = realloc(r->rtodo, (r->n_rtodo + chunks) * sizeof *g);
    if (!g) { free(title); return; }
    r->rtodo = g;
    size_t base = r->n_rtodo;
    for (size_t c = 0; c < chunks; c++) {
        struct ocd_replay_todo *e = &g[base + c];
        memset(e, 0, sizeof *e);
        e->message_id = mid; e->channel_id = ch; e->author_id = au;
        e->title = c == 0 ? title : strdup(title);
        e->total = (uint16_t)total;
        e->first = (uint16_t)(c * OCW_TODO_CHUNK);
    }
    r->n_rtodo += chunks;
    if (sqlite3_prepare_v2(db,
            "SELECT idx, name, description, done, COALESCE(done_by,0), COALESCE(done_at_ms,0) "
            "  FROM todo_tasks WHERE message_id=?1 ORDER BY idx LIMIT ?2;", -1, &st, NULL) != SQLITE_OK) return;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
    sqlite3_bind_int  (st, 2, total);
    int i = 0;
    while (i < total && sqlite3_step(st) == SQLITE_ROW) {
        struct ocd_replay_todo *e = &g[base + (size_t)i / OCW_TODO_CHUNK];
        const char *nm = (const char *)sqlite3_column_text(st, 1);
        const char *ds = (const char *)sqlite3_column_text(st, 2);
        e->tasks[e->n].name = strdup(nm ? nm : "");
        e->tasks[e->n].desc = strdup(ds ? ds : "");
        e->tasks[e->n].done = (uint8_t)(sqlite3_column_int(st, 3) != 0);
        e->tasks[e->n].done_by = (uint64_t)sqlite3_column_int64(st, 4);
        e->tasks[e->n].done_at_ms = (uint64_t)sqlite3_column_int64(st, 5);
        e->n++;
        i++;
    }
    sqlite3_finalize(st);
}

/* Relay a typing signal (REQ-121): resolve the channel's members so the net
 * thread can fan a TYPING_UPDATE to them. Read-only; no state kept. Members are
 * empty (nothing relayed) if the typer can't read the channel — so typing in a
 * private channel or DM never leaks to non-members. */
ocd_dbres *ocd_dbw_process_typing(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = OCD_RES_TYPING;
    r->channel_id = j->channel_id;
    r->author_id = j->user_id;   /* the user who is typing */
    r->parent_id = j->parent_id; /* ...and in which thread, 0 the main scroll (REQ-121) */
    if (ocd_dbw_channel_read_access(db, j->channel_id, j->user_id)) {
        ocd_dbw_load_members(db, j->channel_id, r);
        /* A visitor is told nobody is typing (SCHEMA.md §3bj): the relay lists
         * no visitor, so the team's typing stays the team's. */
        size_t k = 0;
        for (size_t i = 0; i < r->n_members; i++)
            if (!ocd_dbw_user_is_visitor(db, r->members[i])) r->members[k++] = r->members[i];
        r->n_members = k;
    }
    return r;
}

/* A message changed (sent, edited, deleted, restored): every summary built on
 * it, or on its thread, or covering its moment, goes (REQ-310, ARCH-116). In
 * the transaction that changed it, so a summary never outlives what it says. */
void ocd_dbw_sum_purge_msg(sqlite3 *db, uint64_t message_id) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT channel_id, COALESCE(parent_id, id), created_at_ms FROM messages WHERE id=?1;",
                           -1, &st, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)message_id);
    if (sqlite3_step(st) == SQLITE_ROW)
        ocd_sum_purge(db, sqlite3_column_int64(st, 0), (int64_t)message_id, sqlite3_column_int64(st, 1),
                     sqlite3_column_int64(st, 2));
    sqlite3_finalize(st);
}

/* Collect the channel's member user ids into r->members. */
void ocd_dbw_load_members(sqlite3 *db, uint64_t channel_id, ocd_dbres *r) {
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT user_id FROM channel_members WHERE channel_id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
    size_t cap = 8, n = 0;
    uint64_t *arr = malloc(cap * sizeof *arr);
    while (arr && sqlite3_step(st) == SQLITE_ROW) {
        if (n == cap) { cap *= 2; uint64_t *g = realloc(arr, cap * sizeof *arr); if (!g) break; arr = g; }
        arr[n++] = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    r->members = arr;
    r->n_members = n;
}

static void load_thread_participation(sqlite3 *db, uint64_t root_id, ocd_dbres *r) {
    if (!r->members || !r->n_members || !root_id) return;
    uint8_t *flags = calloc(r->n_members, sizeof *flags);
    if (!flags) return;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT " OCD_THREAD_PARTICIPANT_SQL("?1", "?2") ";",
            -1, &st, NULL) != SQLITE_OK) { free(flags); return; }
    for (size_t i = 0; i < r->n_members; i++) {
        sqlite3_reset(st);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)r->members[i]);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)root_id);
        if (sqlite3_step(st) == SQLITE_ROW)
            flags[i] = (uint8_t)(sqlite3_column_int(st, 0) != 0);
    }
    sqlite3_finalize(st);
    r->member_participant = flags;
}

/* A change to message `mid` (an edit, a preview, a vote, a poll edit, its
 * to-do list, a reaction, a pin, a deletion, a restore): whoever it was
 * withheld from when it was sent, or who joined after it from now on (below
 * their history floor), is taken out of the fan-out in r->members.
 * Withholding follows the message, not the block, so this holds after the
 * block is lifted too (SCHEMA.md §3br). */
static void drop_withheld(sqlite3 *db, uint64_t mid, ocd_dbres *r) {
    if (!r->members || !r->n_members || !mid) return;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT 1 WHERE EXISTS(SELECT 1 FROM withheld_messages WHERE user_id=?1 AND message_id=?2) "
                               "OR NOT" OCD_SQL_ABOVE_FLOOR("?1", "?2") ";",
                           -1, &st, NULL) != SQLITE_OK) { sqlite3_finalize(st); return; }
    size_t keep = 0;
    for (size_t i = 0; i < r->n_members; i++) {
        sqlite3_reset(st);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)r->members[i]);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)mid);
        if (sqlite3_step(st) == SQLITE_ROW) continue;
        r->members[keep++] = r->members[i];
    }
    sqlite3_finalize(st);
    r->n_members = keep;
}

/* A message `author` just wrote in `channel_id`: when that is a direct
 * conversation, every member who blocks the author is taken out of the fan-out
 * in r->members, and the message is recorded as withheld from them. */
static void withhold_from_blockers(sqlite3 *db, uint64_t channel_id, uint64_t author, uint64_t mid, ocd_dbres *r) {
    sqlite3_stmt *st = NULL;
    int dm = 0;
    if (sqlite3_prepare_v2(db, "SELECT kind='dm' FROM channels WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
        dm = sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0);
    }
    sqlite3_finalize(st);
    if (!dm || !r->members) return;
    size_t keep = 0;
    for (size_t i = 0; i < r->n_members; i++) {
        uint64_t m = r->members[i];
        if (m != author && ocd_dbw_is_blocked(db, m, author)) {
            st = NULL;
            if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO withheld_messages(user_id, message_id) VALUES(?1, ?2);",
                                   -1, &st, NULL) == SQLITE_OK) {
                sqlite3_bind_int64(st, 1, (sqlite3_int64)m);
                sqlite3_bind_int64(st, 2, (sqlite3_int64)mid);
                sqlite3_step(st);
            }
            sqlite3_finalize(st);
            continue;
        }
        r->members[keep++] = m;
    }
    r->n_members = keep;
}

/* 1 when the channel is an encrypted DM: its bodies are ciphertext, and what
 * reads a body (previews, mentions, actions, transcripts, forwards) leaves it be. */
int ocd_dbw_channel_is_e2e(sqlite3 *db, uint64_t channel_id) {
    sqlite3_stmt *st = NULL;
    int e2e = 0;
    if (sqlite3_prepare_v2(db, "SELECT e2e FROM channels WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
        if (sqlite3_step(st) == SQLITE_ROW) e2e = sqlite3_column_int(st, 0) != 0;
    }
    sqlite3_finalize(st);
    return e2e;
}

/* 1 when the channel is an encrypted DM that has ended: closed for good, so
 * what was said in it is not edited, deleted or reacted to either. */
static int e2e_closed(sqlite3 *db, uint64_t channel_id) {
    sqlite3_stmt *st = NULL;
    int closed = 0;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM channels WHERE id=?1 AND e2e=1 AND archived_at_ms IS NOT NULL;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
        closed = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    return closed;
}

/* Whether `channel_id` is a direct conversation: nothing moves into or out of
 * one, since its readers never chose to share it with a channel. */
static int channel_is_dm(sqlite3 *db, uint64_t channel_id) {
    sqlite3_stmt *st = NULL;
    int yes = 0;
    if (sqlite3_prepare_v2(db, "SELECT kind='dm' FROM channels WHERE id=?1;", -1, &st, NULL) != SQLITE_OK)
        return 0;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
    if (sqlite3_step(st) == SQLITE_ROW) yes = sqlite3_column_int(st, 0) != 0;
    sqlite3_finalize(st);
    return yes;
}

/* Move a message (REQ-053): a top-level message, or a thread with all of its
 * replies, to another channel's top level; a message with no replies into a
 * thread; a reply out to a top level. The ids, authors, times, edits,
 * reactions, attachments and pins stay; the rows that name a message's
 * channel besides `messages` follow it, in one transaction. An owner or admin
 * moves anything, an author their own, and the mover must be able to post in
 * the destination. A line is left where it was unless the mover said not to.
 *
 * The result is MESSAGE_MOVED for both channels' members; each client reads
 * the moved rows back as it reads any others, so what a reader is shown is
 * keyed on the reader (saved, collapsed) and not on the mover. */
ocd_dbres *ocd_dbw_process_move_message(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->message_id = j->message_id;
    r->type = OCD_RES_MOVE_ERR;

    uint64_t src = 0, author = 0, parent = 0;
    int deleted = 0, found = 0;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT channel_id, author_id, deleted_at_ms, COALESCE(parent_id,0) FROM messages WHERE id=?1;",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            src     = (uint64_t)sqlite3_column_int64(st, 0);
            author  = (uint64_t)sqlite3_column_int64(st, 1);
            deleted = sqlite3_column_type(st, 2) != SQLITE_NULL;
            parent  = (uint64_t)sqlite3_column_int64(st, 3);
            found = 1;
        }
        sqlite3_finalize(st);
    }
    r->channel_id = src;
    if (!found || deleted || !ocd_dbw_channel_read_access(db, src, j->user_id)) {
        r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r;
    }
    uint8_t role = 0;
    int can = author == j->user_id ||
              (ocd_dbw_user_role(db, j->user_id, &role) && (role == OCW_ROLE_ADMIN || role == OCW_ROLE_OWNER));
    if (!can) { r->err_code = OCW_ERR_FORBIDDEN; return r; }
    if (ocd_dbw_channel_is_archived(db, src)) { r->err_code = OCW_ERR_CHANNEL_ARCHIVED; return r; }
    uint8_t dest_public = 0;
    if (!ocd_dbw_channel_exists(db, j->channel_id, &dest_public)) { r->err_code = OCW_ERR_UNKNOWN_CHANNEL; return r; }
    if (ocd_dbw_channel_is_e2e(db, src) || ocd_dbw_channel_is_e2e(db, j->channel_id) ||
        channel_is_dm(db, src) || channel_is_dm(db, j->channel_id)) {
        r->err_code = OCW_ERR_CANNOT_MOVE; return r;
    }

    uint32_t replies = 0; uint64_t last = 0;
    thread_stats(db, j->message_id, &replies, &last);
    if (j->parent_id) {
        /* Into a thread: a top-level, living message in the destination, and
         * never one's own thread. A root with replies cannot become a reply --
         * there is no thread inside a thread. */
        uint64_t pa = 0; int pd = 0;
        if (j->parent_id == j->message_id || replies > 0) { r->err_code = OCW_ERR_CANNOT_MOVE; return r; }
        if (!ocd_dbw_message_lookup(db, j->channel_id, j->parent_id, &pa, &pd) || pd) {
            r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r;
        }
        uint64_t pp = 0;
        if (sqlite3_prepare_v2(db, "SELECT COALESCE(parent_id,0) FROM messages WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->parent_id);
            if (sqlite3_step(st) == SQLITE_ROW) pp = (uint64_t)sqlite3_column_int64(st, 0);
            sqlite3_finalize(st);
        }
        if (pp) { r->err_code = OCW_ERR_CANNOT_MOVE; return r; }
    }
    if (src == j->channel_id && parent == j->parent_id) { r->err_code = OCW_ERR_CANNOT_MOVE; return r; }
    /* Moving into a channel posts there: its posting policy holds. */
    if (!ocd_dbw_may_post(db, j->channel_id, j->user_id)) { r->err_code = OCW_ERR_POSTING_RESTRICTED; return r; }
    /* Last, as it is the one check that writes: a public destination joins the
     * mover, as a send there would. */
    int acc = ocd_dbw_channel_post_access(db, j->channel_id, j->user_id);
    if (acc == CH_ARCHIVED) { r->err_code = OCW_ERR_CHANNEL_ARCHIVED; return r; }
    if (acc != CH_OK)       { r->err_code = OCW_ERR_FORBIDDEN; return r; }

    sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL);
    /* The moved set: the message and, when it is a root, its replies. */
    sqlite3_exec(db, "CREATE TEMP TABLE IF NOT EXISTS move_set(id INTEGER PRIMARY KEY); DELETE FROM move_set;",
                 NULL, NULL, NULL);
    int ok = 1;
    if (sqlite3_prepare_v2(db,
            "INSERT INTO temp.move_set(id) SELECT id FROM messages WHERE id=?1 OR (?2 AND parent_id=?1);",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
        sqlite3_bind_int(st, 2, parent == 0);
        ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
    } else ok = 0;
    static const char *const follow[] = {
        "UPDATE messages SET channel_id=?1 WHERE id IN (SELECT id FROM temp.move_set);",
        "UPDATE mentions SET channel_id=?1 WHERE message_id IN (SELECT id FROM temp.move_set);",
        "UPDATE pins SET channel_id=?1 WHERE message_id IN (SELECT id FROM temp.move_set);",
        "UPDATE attachments SET channel_id=?1 WHERE message_id IN (SELECT id FROM temp.move_set);",
        "UPDATE unfurls SET channel_id=?1 WHERE message_id IN (SELECT id FROM temp.move_set);",
        "UPDATE polls SET channel_id=?1 WHERE message_id IN (SELECT id FROM temp.move_set);",
        "UPDATE todo_lists SET channel_id=?1 WHERE message_id IN (SELECT id FROM temp.move_set);",
        "UPDATE actions SET channel_id=?1 WHERE message_id IN (SELECT id FROM temp.move_set);",
        "UPDATE thread_follows SET channel_id=?1 WHERE root_id IN (SELECT id FROM temp.move_set);",
        "UPDATE sent_messages SET channel_id=?1 WHERE message_id IN (SELECT id FROM temp.move_set);",
    };
    for (size_t i = 0; ok && i < sizeof follow / sizeof follow[0]; i++) {
        if (sqlite3_prepare_v2(db, follow[i], -1, &st, NULL) != SQLITE_OK) { ok = 0; break; }
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
        ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
    }
    if (ok && sqlite3_prepare_v2(db, "UPDATE messages SET parent_id=NULLIF(?2,0) WHERE id=?1;",
                                 -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->parent_id);
        ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
    }
    uint32_t count = 0;
    if (ok && sqlite3_prepare_v2(db, "SELECT id FROM temp.move_set;", -1, &st, NULL) == SQLITE_OK) {
        /* A summary that read it there no longer describes that channel. */
        while (sqlite3_step(st) == SQLITE_ROW) { ocd_dbw_sum_purge_msg(db, (uint64_t)sqlite3_column_int64(st, 0)); count++; }
        sqlite3_finalize(st);
    }
    if (!ok) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        r->err_code = OCW_ERR_INTERNAL; return r;
    }

    char detail[96];
    snprintf(detail, sizeof detail, "from %llu to %llu, %u message%s",
             (unsigned long long)src, (unsigned long long)j->channel_id, count, count == 1 ? "" : "s");
    /* In the channel it was moved to, where it now is. */
    ocd_dbw_audit_actor_in(db, OCD_AUDIT_MODERATION, "message.move", j->user_id, j->channel_id, j->message_id,
                   NULL, 1, detail);
    if (j->move_marker) {
        char *who = ocd_dbw_audit_name_of(db, j->user_id);
        char *dn = NULL;
        if (sqlite3_prepare_v2(db, "SELECT name FROM channels WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
            if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_text(st, 0))
                dn = strdup((const char *)sqlite3_column_text(st, 0));
            sqlite3_finalize(st);
        }
        char line[OCW_MAX_BODY_SIZE < 512 ? OCW_MAX_BODY_SIZE : 512];
        /* The words name where it went and link to it there: a permalink with no
         * host is this workspace's, which a client follows in the app (ARCH-96). */
        int len = snprintf(line, sizeof line, "%s moved [%s](openchime:///c/%llu/m/%llu) to #%s.",
                           who ? who : "Someone", count > 1 ? "a thread" : "a message",
                           (unsigned long long)j->channel_id, (unsigned long long)j->message_id,
                           dn ? dn : "another channel");
        if (len > 0) ocd_dbw_notice_post(db, src, line, (size_t)len < sizeof line ? (size_t)len : sizeof line - 1);
        free(who); free(dn);
    }
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);

    r->type = OCD_RES_MESSAGE_MOVED;
    r->user_id = j->user_id;
    r->move_to = j->channel_id;
    r->parent_id = j->parent_id;
    r->reply_count = count;
    ocd_dbw_load_members(db, src, r);
    {
        ocd_dbres d; memset(&d, 0, sizeof d);
        ocd_dbw_load_members(db, j->channel_id, &d);
        r->dest_members = d.members;
        r->n_dest_members = d.n_members;
    }
    return r;
}

/* Pin or unpin a message (REQ-230, ARCH-90).
 *
 * A pin belongs to the channel, so any member may place one and any member may
 * remove one — including someone else's. That is Slack's default, and the
 * alternative fails worse: a pin only its author can remove outlives its
 * usefulness the moment that person leaves.
 *
 * Pinning an already-pinned message is a no-op, not an error, matching how
 * REACT treats a repeat add. The cap is checked before the insert so a channel
 * cannot grow an unbounded pin list. */
/* Message `mid` in `cid` pinned by `uid`: the message Slack posts for it,
 * pinned_item, with the message pinned as its `item`. */
static void owh_pinned_item(sqlite3 *db, uint64_t cid, uint64_t mid, uint64_t uid) {
    sqlite3_stmt *st = NULL;
    uint64_t author = 0, created = 0;
    if (sqlite3_prepare_v2(db, "SELECT author_id, created_at_ms FROM messages WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
        if (sqlite3_step(st) == SQLITE_ROW) {
            author = (uint64_t)sqlite3_column_int64(st, 0);
            created = (uint64_t)sqlite3_column_int64(st, 1);
        }
    }
    sqlite3_finalize(st);
    char ts[OCD_WEBAPI_TS_MAX], text[80], extra[160];
    ocd_webapi_ts(ts, created, mid);
    snprintf(text, sizeof text, "<@U%llu> pinned a message to this channel.", (unsigned long long)uid);
    snprintf(extra, sizeof extra, ",\"item_type\":\"%c\",\"item\":{\"type\":\"message\",\"user\":\"U%llu\",\"ts\":\"%s\"}",
             ocd_dbw_owh_prefix(db, cid), (unsigned long long)author, ts);
    ocd_dbw_owh_subtype(db, cid, uid, "pinned_item", text, extra);
}

/* Message `mid` in `cid` pinned (`added`) or unpinned by `uid`: pin_added or
 * pin_removed, to whoever takes it from that conversation. */
static void owh_pin(sqlite3 *db, uint64_t cid, uint64_t mid, uint64_t uid, int added, uint64_t pinned_at, uint64_t pinned_by) {
    const char *type = added ? "pin_added" : "pin_removed";
    size_t n = 0;
    uint64_t *ids = ocd_dbw_owh_wanted(db, cid, type, &n);
    if (!n) { free(ids); return; }
    sqlite3_stmt *st = NULL;
    uint64_t author = 0, created = 0;
    char *body = NULL;
    if (sqlite3_prepare_v2(db, "SELECT author_id, created_at_ms, COALESCE(body,'') FROM messages WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
        if (sqlite3_step(st) == SQLITE_ROW) {
            author = (uint64_t)sqlite3_column_int64(st, 0);
            created = (uint64_t)sqlite3_column_int64(st, 1);
            body = strdup((const char *)sqlite3_column_text(st, 2));
        }
    }
    sqlite3_finalize(st);
    st = NULL;
    int left = 0;
    if (!added && sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM pins WHERE channel_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)cid);
        if (sqlite3_step(st) == SQLITE_ROW) left = sqlite3_column_int(st, 0);
    }
    sqlite3_finalize(st);
    char ts[OCD_WEBAPI_TS_MAX], ets[32];
    ocd_webapi_ts(ts, created, mid);
    ocd_dbw_owh_event_ts(ets);
    char cp = ocd_dbw_owh_prefix(db, cid);
    owh_sb b = { 0 };
    ocd_dbw_sb_fmt(&b, "{\"type\":\"%s\",\"user\":\"U%llu\",\"channel_id\":\"%c%llu\",\"item\":{\"type\":\"message\","
                   "\"created\":%llu,\"created_by\":\"U%llu\",\"channel\":\"%c%llu\",\"message\":{\"type\":\"message\","
                   "\"user\":\"U%llu\",\"text\":", type, (unsigned long long)uid, cp, (unsigned long long)cid,
                   (unsigned long long)(pinned_at / 1000u), (unsigned long long)pinned_by, cp, (unsigned long long)cid,
                   (unsigned long long)author);
    ocd_dbw_owh_text(db, &b, cid, body ? body : "", body ? strlen(body) : 0);
    ocd_dbw_sb_fmt(&b, ",\"ts\":\"%s\",\"pinned_to\":[", ts);
    if (added) ocd_dbw_sb_fmt(&b, "\"%c%llu\"", cp, (unsigned long long)cid);
    ocd_dbw_sb_str(&b, "]}}");
    if (!added) ocd_dbw_sb_fmt(&b, ",\"has_pins\":%s", left ? "true" : "false");
    ocd_dbw_sb_fmt(&b, ",\"event_ts\":\"%s\"}", ets);
    if (!b.bad) ocd_dbw_owh_queue(db, ids, n, b.p);
    free(b.p);
    free(body);
    free(ids);
}

ocd_dbres *ocd_dbw_process_pin(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;
    r->message_id = j->message_id;
    r->user_id = j->user_id;
    r->pin_op = j->pin_op;

    /* The message must exist, live in this channel, and not be a tombstone:
     * there is nothing to pin to a message whose body is gone (REQ-052). */
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT 1 FROM messages WHERE id=? AND channel_id=? AND deleted_at_ms IS NULL;",
        -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
    int exists = (sqlite3_step(st) == SQLITE_ROW);
    sqlite3_finalize(st);
    if (!exists) { r->type = OCD_RES_PIN_ERR; r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r; }
    if (!ocd_dbw_is_member(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_PIN_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER; return r;
    }
    if (ocd_dbw_channel_is_e2e(db, j->channel_id)) { r->type = OCD_RES_PIN_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r; }
    if (ocd_dbw_channel_is_archived(db, j->channel_id)) {   /* read-only for every writer (REQ-035) */
        r->type = OCD_RES_PIN_ERR; r->err_code = OCW_ERR_CHANNEL_ARCHIVED; return r;
    }

    uint64_t now = dbw_now_ms();
    if (j->pin_op == OCW_PIN_ADD) {
        /* The cap is per channel and excludes a re-pin of something already
         * pinned, which is why the count is taken before the insert but only
         * blocks when this message is not already in the set. */
        sqlite3_prepare_v2(db,
            "SELECT COUNT(*), SUM(message_id=?2) FROM pins WHERE channel_id=?1;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->message_id);
        uint64_t n = 0; int already = 0;
        if (sqlite3_step(st) == SQLITE_ROW) {
            n = (uint64_t)sqlite3_column_int64(st, 0);
            already = sqlite3_column_int(st, 1) > 0;
        }
        sqlite3_finalize(st);
        if (!already && n >= OCW_MAX_PINS) {
            r->type = OCD_RES_PIN_ERR; r->err_code = OCW_ERR_TOO_MANY_PINS; return r;
        }
        sqlite3_prepare_v2(db,
            "INSERT OR IGNORE INTO pins(message_id,channel_id,pinned_by,created_at_ms) "
            "VALUES(?,?,?,?);", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)now);
        sqlite3_step(st); sqlite3_finalize(st);
        int pinned = sqlite3_changes(db) > 0;
        /* Report the pin's real time and pinner, which for a re-pin are the
         * original ones — the fan-out must agree with what a later LIST_PINS
         * will say, or two clients disagree about who pinned it. */
        sqlite3_prepare_v2(db, "SELECT pinned_by, created_at_ms FROM pins WHERE message_id=?;",
                           -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            r->user_id   = (uint64_t)sqlite3_column_int64(st, 0);
            r->pinned_at = (uint64_t)sqlite3_column_int64(st, 1);
        }
        sqlite3_finalize(st);
        if (pinned) {
            owh_pin(db, j->channel_id, j->message_id, j->user_id, 1, r->pinned_at, r->user_id);
            owh_pinned_item(db, j->channel_id, j->message_id, j->user_id);
        }
    } else {
        uint64_t was_by = 0, was_at = 0;
        sqlite3_prepare_v2(db, "SELECT pinned_by, created_at_ms FROM pins WHERE message_id=? AND channel_id=?;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            was_by = (uint64_t)sqlite3_column_int64(st, 0);
            was_at = (uint64_t)sqlite3_column_int64(st, 1);
        }
        sqlite3_finalize(st);
        sqlite3_prepare_v2(db, "DELETE FROM pins WHERE message_id=? AND channel_id=?;",
                           -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
        sqlite3_step(st); sqlite3_finalize(st);
        if (sqlite3_changes(db) > 0) owh_pin(db, j->channel_id, j->message_id, j->user_id, 0, was_at, was_by);
        r->pinned_at = now;
    }

    r->type = OCD_RES_PIN_OK;
    ocd_dbw_load_members(db, j->channel_id, r);
    drop_withheld(db, j->message_id, r);           /* not to whoever it was withheld from */
    return r;
}

/* Toggle an emoji reaction on a message (REQ-070). A user may react to any
 * message they can read; the (message,user,emoji) PK makes a repeat add a no-op
 * (no stacking) and remove a delete. Returns the new aggregate count for the
 * emoji plus the member set for the fan-out. */
ocd_dbres *ocd_dbw_process_react(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;
    r->message_id = j->message_id;

    size_t elen = j->emoji ? strlen(j->emoji) : 0;
    if (elen == 0 || elen > OCW_MAX_EMOJI) {
        r->type = OCD_RES_REACTION_ERR; r->err_code = OCW_ERR_INVALID_REACTION; return r;
    }
    uint64_t author = 0; int deleted = 0;
    if (!ocd_dbw_message_lookup(db, j->channel_id, j->message_id, &author, &deleted) || deleted) {
        r->type = OCD_RES_REACTION_ERR; r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r;
    }
    if (!ocd_dbw_channel_read_access(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_REACTION_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER; return r;
    }
    /* Read-only holds for every writer (REQ-035): an archived channel takes no reaction either. */
    if (ocd_dbw_channel_is_archived(db, j->channel_id) || e2e_closed(db, j->channel_id)) {
        r->type = OCD_RES_REACTION_ERR; r->err_code = OCW_ERR_CHANNEL_ARCHIVED; return r;
    }

    sqlite3_stmt *st = NULL;
    if (j->react_op == OCW_REACT_ADD) {
        sqlite3_prepare_v2(db,
            "INSERT OR IGNORE INTO reactions(message_id,user_id,emoji,created_at_ms) "
            "VALUES(?,?,?,?);", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
        sqlite3_bind_text(st, 3, j->emoji, (int)elen, SQLITE_STATIC);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)dbw_now_ms());
    } else {
        sqlite3_prepare_v2(db,
            "DELETE FROM reactions WHERE message_id=? AND user_id=? AND emoji=?;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
        sqlite3_bind_text(st, 3, j->emoji, (int)elen, SQLITE_STATIC);
    }
    int own = ocd_dbw_owh_txn_begin(db);
    sqlite3_step(st);
    sqlite3_finalize(st);
    if (sqlite3_changes(db) > 0) {   /* a reaction already there, or already gone, is no event */
        char *em = strndup(j->emoji, elen);
        owh_reaction(db, j->channel_id, j->message_id, j->user_id, em, j->react_op == OCW_REACT_ADD);
        free(em);
    }
    ocd_dbw_owh_txn_end(db, own);

    uint64_t count = 0;
    sqlite3_prepare_v2(db,
        "SELECT COUNT(*) FROM reactions WHERE message_id=? AND emoji=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
    sqlite3_bind_text(st, 2, j->emoji, (int)elen, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) count = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);

    r->type = OCD_RES_REACTION_OK;
    r->user_id = j->user_id;
    r->emoji = strdup(j->emoji);
    r->react_op = j->react_op;
    r->react_count = count;
    ocd_dbw_load_members(db, j->channel_id, r);
    drop_withheld(db, j->message_id, r);           /* not to whoever it was withheld from */
    /* Whoever has muted someone who reacted with this emoji is sent the count
     * without them (SET_USER_MUTE): a muted person's reactions stay out of the chips
     * they see, as their messages stay out of the badges. */
    if (sqlite3_prepare_v2(db,
            "SELECT mu.user_id, COUNT(*) FROM reactions rx "
            "  JOIN muted_users mu ON mu.muted_id = rx.user_id "
            " WHERE rx.message_id=?1 AND rx.emoji=?2 GROUP BY mu.user_id;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
        sqlite3_bind_text(st, 2, j->emoji, (int)elen, SQLITE_STATIC);
        size_t cap = 0;
        while (sqlite3_step(st) == SQLITE_ROW) {
            if (r->n_react_adj == cap) {
                size_t nc = cap ? cap * 2 : 4;
                uint64_t *u = realloc(r->react_adj_user, nc * sizeof *u);
                if (!u) break;
                r->react_adj_user = u;
                uint64_t *k = realloc(r->react_adj_minus, nc * sizeof *k);
                if (!k) break;
                r->react_adj_minus = k;
                cap = nc;
            }
            r->react_adj_user[r->n_react_adj] = (uint64_t)sqlite3_column_int64(st, 0);
            r->react_adj_minus[r->n_react_adj] = (uint64_t)sqlite3_column_int64(st, 1);
            r->n_react_adj++;
        }
        sqlite3_finalize(st);
    }
    return r;
}

/* A vote (REQ-225): the voter's whole selection, replacing what they had --
 * none withdraws it. Single choice is enforced here, since the table's key
 * has to admit the multiple-choice case; a poll past its deadline takes no
 * more. The answer is the new tally with the voter's own selection. Votes
 * never notify: the net thread sends the tally and nothing else. */
ocd_dbres *ocd_dbw_process_vote(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;
    r->message_id = j->message_id;
    r->type = OCD_RES_POLL_ERR;

    uint64_t author = 0; int deleted = 0;
    if (!ocd_dbw_message_lookup(db, j->channel_id, j->message_id, &author, &deleted) || deleted) {
        r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r;
    }
    if (!ocd_dbw_channel_read_access(db, j->channel_id, j->user_id)) { r->err_code = OCW_ERR_NOT_A_MEMBER; return r; }
    if (ocd_dbw_channel_is_archived(db, j->channel_id) || e2e_closed(db, j->channel_id)) { r->err_code = OCW_ERR_CHANNEL_ARCHIVED; return r; }

    sqlite3_stmt *st = NULL;
    int found = 0, multi = 0, n_opts = 0;
    uint64_t close_at = 0;
    if (sqlite3_prepare_v2(db,
            "SELECT multi, COALESCE(close_at_ms, 0), (SELECT COUNT(*) FROM poll_options o WHERE o.message_id=p.message_id) "
            "FROM polls p WHERE message_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            found = 1;
            multi = sqlite3_column_int(st, 0);
            close_at = (uint64_t)sqlite3_column_int64(st, 1);
            n_opts = sqlite3_column_int(st, 2);
        }
        sqlite3_finalize(st);
    }
    if (!found) { r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r; }
    uint64_t now = dbw_now_ms();
    if (close_at && now >= close_at) { r->err_code = OCW_ERR_POLL_CLOSED; return r; }
    if (!multi && j->n_poll_picks > 1) { r->err_code = OCW_ERR_INVALID_POLL; return r; }
    uint16_t seen = 0;
    for (uint8_t i = 0; i < j->n_poll_picks; i++) {
        uint8_t k = j->poll_picks[i];
        if (k >= n_opts || (seen & (1u << k))) { r->err_code = OCW_ERR_INVALID_POLL; return r; }
        seen |= (uint16_t)(1u << k);
    }

    sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
    if (sqlite3_prepare_v2(db, "DELETE FROM poll_votes WHERE message_id=?1 AND user_id=?2;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    if (j->n_poll_picks &&
        sqlite3_prepare_v2(db, "INSERT INTO poll_votes(message_id, user_id, idx, voted_at_ms) VALUES(?1, ?2, ?3, ?4);",
                           -1, &st, NULL) == SQLITE_OK) {
        for (uint8_t i = 0; i < j->n_poll_picks; i++) {
            sqlite3_reset(st);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
            sqlite3_bind_int(st, 3, j->poll_picks[i]);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)now);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
    }
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);

    r->type = OCD_RES_POLL;
    r->user_id = j->user_id;
    ocd_dbw_append_poll(db, r, j->message_id, j->channel_id, j->user_id);
    ocd_dbw_load_members(db, j->channel_id, r);
    drop_withheld(db, j->message_id, r);           /* not to whoever it was withheld from */
    return r;
}

/* The author changes a poll (REQ-225, ARCH-119): everything until anyone has
 * voted; after that the deadline only, since options or settings moving under
 * cast votes would change what those votes meant. The job carries all of it
 * as it is now to be, so "unchanged" is a comparison with what is stored. The
 * deadline may be put back, brought forward, or set to now to close it; 0
 * means it never closes. */
ocd_dbres *ocd_dbw_process_edit_poll(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;
    r->message_id = j->message_id;
    r->type = OCD_RES_POLL_ERR;

    uint64_t author = 0; int deleted = 0;
    if (!ocd_dbw_message_lookup(db, j->channel_id, j->message_id, &author, &deleted) || deleted) {
        r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r;
    }
    if (author != j->user_id) { r->err_code = OCW_ERR_FORBIDDEN; return r; }
    int acc = ocd_dbw_channel_post_access(db, j->channel_id, j->user_id);
    if (acc == CH_DENIED || acc == CH_UNKNOWN) { r->err_code = OCW_ERR_NOT_A_MEMBER; return r; }
    if (acc == CH_ARCHIVED) { r->err_code = OCW_ERR_CHANNEL_ARCHIVED; return r; }
    if (!poll_options_valid(j)) { r->err_code = OCW_ERR_INVALID_POLL; return r; }

    sqlite3_stmt *st = NULL;
    int found = 0, multi = 0, anon = 0, votes = 0;
    if (sqlite3_prepare_v2(db,
            "SELECT multi, anonymous, (SELECT COUNT(*) FROM poll_votes v WHERE v.message_id=p.message_id) + (SELECT COALESCE(SUM(carried),0) FROM poll_options o WHERE o.message_id=p.message_id) "
            "FROM polls p WHERE message_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            found = 1;
            multi = sqlite3_column_int(st, 0);
            anon = sqlite3_column_int(st, 1);
            votes = sqlite3_column_int(st, 2);
        }
        sqlite3_finalize(st);
    }
    if (!found) { r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r; }
    int want_multi = (j->poll_flags & OCW_POLL_MULTI) != 0, want_anon = (j->poll_flags & OCW_POLL_ANONYMOUS) != 0;
    int same = want_multi == multi && want_anon == anon;
    if (same && sqlite3_prepare_v2(db, "SELECT idx, label FROM poll_options WHERE message_id=?1 ORDER BY idx;",
                                   -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
        uint8_t n = 0;
        while (same && sqlite3_step(st) == SQLITE_ROW) {
            const char *l = (const char *)sqlite3_column_text(st, 1);
            if (n >= j->n_poll_opts || strcmp(l ? l : "", j->poll_opts[n]) != 0) same = 0;
            n++;
        }
        if (n != j->n_poll_opts) same = 0;
        sqlite3_finalize(st);
    }
    if (!same && votes) { r->err_code = OCW_ERR_POLL_HAS_VOTES; return r; }

    sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
    if (sqlite3_prepare_v2(db, "UPDATE polls SET multi=?2, anonymous=?3, close_at_ms=NULLIF(?4, 0) WHERE message_id=?1;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
        sqlite3_bind_int(st, 2, want_multi);
        sqlite3_bind_int(st, 3, want_anon);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)j->poll_close_at_ms);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    if (!same) {
        if (sqlite3_prepare_v2(db, "DELETE FROM poll_options WHERE message_id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
            sqlite3_step(st);
            sqlite3_finalize(st);
        }
        store_poll_options(db, j->message_id, j);
    }
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);

    r->type = OCD_RES_POLL_EDITED;
    ocd_dbw_append_poll(db, r, j->message_id, j->channel_id, 0);
    ocd_dbw_load_members(db, j->channel_id, r);
    drop_withheld(db, j->message_id, r);           /* not to whoever it was withheld from */
    return r;
}

/* Count a thread's replies and the time of the latest one. */
static void thread_stats(sqlite3 *db, uint64_t root, uint32_t *count, uint64_t *last) {
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT COUNT(*), COALESCE(MAX(created_at_ms),0) FROM messages WHERE parent_id=?;",
        -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)root);
    if (sqlite3_step(st) == SQLITE_ROW) {
        if (count) *count = (uint32_t)sqlite3_column_int64(st, 0);
        if (last)  *last  = (uint64_t)sqlite3_column_int64(st, 1);
    }
    sqlite3_finalize(st);
}

/* The most recent distinct authors of `root`'s replies that are not deleted,
 * newest first, at most OCW_THREAD_REPLIERS_MAX (REQ-060). A deleted reply is
 * still counted in the thread's reply count, but names nobody here. */
uint8_t ocd_dbw_thread_repliers(sqlite3 *db, uint64_t root, uint64_t *out) {
    sqlite3_stmt *st = NULL;
    uint8_t n = 0;
    if (sqlite3_prepare_v2(db,
            "SELECT author_id FROM messages WHERE parent_id=?1 AND deleted_at_ms IS NULL "
            " GROUP BY author_id ORDER BY MAX(created_at_ms) DESC, MAX(id) DESC LIMIT ?2;",
            -1, &st, NULL) != SQLITE_OK) return 0;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)root);
    sqlite3_bind_int(st, 2, OCW_THREAD_REPLIERS_MAX);
    while (n < OCW_THREAD_REPLIERS_MAX && sqlite3_step(st) == SQLITE_ROW)
        out[n++] = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return n;
}

/* Post a threaded reply (REQ-060). The reply threads under a top-level root
 * (replying to a reply flattens to that reply's root) and is NOT delivered to
 * the channel's main scroll — the net thread fans it out as a THREAD_REPLY.
 * Idempotent on (channel, token) exactly like SEND. */
/* Nothing to post: no body, or one of spaces and line breaks only. An encrypted
 * DM's body is ciphertext, so there only an empty one counts. A send that
 * carries files, a forward or a poll has something to post without words. */
static int body_blank(sqlite3 *db, const ocd_job *j) {
    if (!j->body_len) return 1;
    if (ocd_dbw_channel_is_e2e(db, j->channel_id)) return 0;
    for (size_t i = 0; i < j->body_len; i++) {
        char ch = j->body[i];
        if (ch != ' ' && ch != '\t' && ch != '\n' && ch != '\r') return 0;
    }
    return 1;
}

/* The name and icon an app asked to post under (chat:write.customize), on the
 * message just stored, before anything reads it back. */
static void store_face(sqlite3 *db, uint64_t mid, const ocd_job *j) {
    if (!j->author_name && !j->author_icon) return;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "UPDATE messages SET author_name=?2, author_icon=?3 WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
        if (j->author_name) sqlite3_bind_text(st, 2, j->author_name, -1, SQLITE_STATIC);
        if (j->author_icon) sqlite3_bind_text(st, 3, j->author_icon, -1, SQLITE_STATIC);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
}

ocd_dbres *ocd_dbw_process_send_reply(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;
    r->author_id = j->user_id;
    memcpy(r->idem, j->idem, OCD_IDEM_LEN);

    /* Idempotent replay: a known (channel, token) re-acks the original id. */
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT s.message_id, m.created_at_ms, m.parent_id, m.also_channel FROM sent_messages s "
        "JOIN messages m ON m.id = s.message_id "
        "WHERE s.channel_id=? AND s.idempotency_token=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
    sqlite3_bind_blob(st, 2, j->idem, OCD_IDEM_LEN, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) {
        r->type = OCD_RES_REPLY_OK;
        r->message_id = (uint64_t)sqlite3_column_int64(st, 0);
        r->server_time = (uint64_t)sqlite3_column_int64(st, 1);
        r->parent_id = (uint64_t)sqlite3_column_int64(st, 2);
        r->also_channel = (uint8_t)sqlite3_column_int(st, 3);
        r->duplicate = 1;
        sqlite3_finalize(st);
        return r;
    }
    sqlite3_finalize(st);

    /* The parent must exist in this channel and not be tombstoned. */
    uint64_t pauthor = 0; int pdel = 0;
    if (!ocd_dbw_message_lookup(db, j->channel_id, j->parent_id, &pauthor, &pdel) || pdel) {
        r->type = OCD_RES_REPLY_ERR; r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r;
    }
    /* Flatten: if the parent is itself a reply, thread under its root. */
    uint64_t root = j->parent_id;
    sqlite3_prepare_v2(db, "SELECT parent_id FROM messages WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->parent_id);
    if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_type(st, 0) != SQLITE_NULL)
        root = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);

    if (ocd_dbw_search_channel(db, j->channel_id, NULL, 0, NULL, NULL) && ocd_dbw_is_member(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_REPLY_ERR; r->err_code = OCW_ERR_SEARCH_CHANNEL; return r;
    }
    /* A reply is a post: where only managers and admins post, so it is here.
     * Before the access check, which joins a public channel's poster. */
    if (!j->widget && !ocd_dbw_may_post(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_REPLY_ERR; r->err_code = OCW_ERR_POSTING_RESTRICTED; return r;
    }
    int acc = j->widget ? ocd_dbw_widget_access(db, j, root) : ocd_dbw_channel_post_access(db, j->channel_id, j->user_id);
    if (!j->n_attach && !j->src_message && !j->n_poll_opts && body_blank(db, j)) {
        r->type = OCD_RES_REPLY_ERR; r->err_code = OCW_ERR_INVALID_MESSAGE; return r;
    }
    if (acc == CH_UNKNOWN) { r->type = OCD_RES_REPLY_ERR; r->err_code = OCW_ERR_UNKNOWN_CHANNEL; return r; }
    if (acc == CH_DENIED)  { r->type = OCD_RES_REPLY_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER;   return r; }
    if (ocd_dbw_workspace_dm(db, j->channel_id)) { r->type = OCD_RES_REPLY_ERR; r->err_code = OCW_ERR_WORKSPACE_SENDER; return r; }
    if (acc == CH_ARCHIVED){ r->type = OCD_RES_REPLY_ERR; r->err_code = OCW_ERR_CHANNEL_ARCHIVED; return r; }
    r->ch_e2e = (uint8_t)ocd_dbw_channel_is_e2e(db, j->channel_id);
    if (r->ch_e2e && (j->n_attach || j->src_message || j->n_poll_opts)) { r->type = OCD_RES_REPLY_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r; }
    if (r->ch_e2e && j->via && j->via[0]) { r->type = OCD_RES_REPLY_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r; }

    uint64_t ts = dbw_now_ms();
    if (j->n_poll_opts && !poll_valid(j, ts)) { r->type = OCD_RES_REPLY_ERR; r->err_code = OCW_ERR_INVALID_POLL; return r; }
    oct_todo_parsed tp;   /* a reply can be a to-do list, as a channel message can */
    int is_todo = 0;
    if (!r->ch_e2e && !j->n_poll_opts) {
        uint16_t te = todo_check(j->body, j->body_len, &tp, &is_todo);
        if (te) { r->type = OCD_RES_REPLY_ERR; r->err_code = te; return r; }
    }
    sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
    /* Also to the channel (REQ-062): one row, flagged, never a copy -- the main
     * scroll's queries take a flagged reply as they take a top-level message. */
    sqlite3_prepare_v2(db,
        "INSERT INTO messages(channel_id, author_id, body, created_at_ms, parent_id, also_channel, via) "
        "VALUES(?, ?, ?, ?, ?, ?, ?);", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
    sqlite3_bind_blob(st, 3, j->body, (int)j->body_len, SQLITE_STATIC);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)ts);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)root);
    sqlite3_bind_int(st, 6, j->also_channel ? 1 : 0);
    sqlite3_bind_text(st, 7, j->via ? j->via : "", -1, SQLITE_STATIC);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        r->type = OCD_RES_REPLY_ERR; r->err_code = OCW_ERR_INTERNAL; return r;
    }
    uint64_t mid = (uint64_t)sqlite3_last_insert_rowid(db);
    store_face(db, mid, j);
    /* A reply's mentions are stored exactly as a channel message's are. They
     * were not, and nothing downstream could work without them: the push
     * MENTIONS branch, the activity feed's mention arm and the reader's
     * highlight all read this table, so naming somebody in a thread reached
     * them nowhere at all. */
    r->unres.channel_id = j->channel_id;
    r->unres.message_id = mid;
    ocd_dbw_store_mentions(db, mid, j->channel_id, j->body, j->body_len, ts, &r->unres, &r->unres_total);
    /* Keywords fire in THREADS (REQ-135), which is a deliberate divergence:
     * Slack's help says keywords in thread messages never notify, and a thread
     * is where the substantive discussion usually is — the worst place to go
     * deaf. */
    store_keyword_hits(db, mid, j->channel_id, j->user_id, j->body, j->body_len, ts);
    fill_unresolved_context(db, j->channel_id, &r->unres);
    sqlite3_prepare_v2(db,
        "INSERT INTO sent_messages(channel_id, idempotency_token, message_id, created_at_ms) "
        "VALUES(?, ?, ?, ?);", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
    sqlite3_bind_blob(st, 2, j->idem, OCD_IDEM_LEN, SQLITE_STATIC);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)mid);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)ts);
    sqlite3_step(st);
    sqlite3_finalize(st);

    /* Link any referenced attachments to this reply, like SEND (REQ-140). */
    if (j->n_attach) {
        link_attachments(db, mid, j->channel_id, j->user_id, j->attach_ids, j->n_attach);
        ocd_dbw_load_message_attachments(db, mid, r->attach, &r->n_attach);
    }

    /* This THREAD's draft, keyed by its root — not the channel's. No client
     * writes one yet (ARCH-101 keeps the column ahead of the client), so today
     * this deletes nothing; it is here so the day one does, the clear already
     * works and is not a second thing to remember. */
    drop_draft(db, j->user_id, j->channel_id, j->parent_id);
    ocd_dbw_store_action(db, mid);   /* a reply can be an action too (REQ-058) */
    if (j->n_poll_opts) store_poll(db, mid, j->channel_id, j, ts);   /* and a poll (REQ-225) */
    if (is_todo) store_todo(db, mid, j->channel_id, j->user_id, j->body, &tp, ts);
    if (j->blocks) ocd_dbw_set_message_blocks(db, mid, j->blocks);
    owh_message(db, mid, OWH_MSG_NEW);
    r->email_owed = (uint32_t)ocd_dbw_external_send(db, j->channel_id, j->user_id, j->body, j->body_len);   /* REQ-414 */

    ocd_dbw_sum_purge_msg(db, mid);
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);

    uint32_t count = 0;
    thread_stats(db, root, &count, &r->thread_last_reply_at);
    r->n_repliers = ocd_dbw_thread_repliers(db, root, r->repliers);
    ocd_dbw_reopen_closed(db, j->channel_id);   /* a message: open again for whoever closed it */
    ocd_dbw_search_hits(db, r, mid, j->channel_id);   /* a reply matches as a message does */
    r->type = OCD_RES_REPLY_OK;
    r->message_id = mid;
    r->server_time = ts;
    r->parent_id = root;
    r->reply_count = count;
    r->also_channel = j->also_channel ? 1 : 0;
    if (j->author_name) r->author_name = strdup(j->author_name);   /* an app's own name and icon */
    if (j->author_icon) r->author_icon = strdup(j->author_icon);
    if (j->via && j->via[0]) r->via = strdup(j->via);
    if (j->blocks) r->blocks = strdup(j->blocks);
    ocd_dbw_append_action(db, r, mid, j->channel_id, 1);   /* always: the client pairs them (ARCH-115) */
    if (j->n_poll_opts) ocd_dbw_append_poll(db, r, mid, j->channel_id, 0);
    if (is_todo) ocd_dbw_append_todo(db, r, mid);
    if (j->body_len) { r->body = malloc(j->body_len); if (r->body) { memcpy(r->body, j->body, j->body_len); r->body_len = j->body_len; } }
    r->broadcast_stored = ocd_dbw_broadcast_stored(db, mid);
    ocd_dbw_load_members(db, j->channel_id, r);
    withhold_from_blockers(db, j->channel_id, j->user_id, mid, r);   /* in a DM, not to whoever blocks the author */
    /* Asked AFTER the reply is committed, so the author of the reply being
     * fanned out counts as a participant on the strength of it. */
    load_thread_participation(db, root, r);
    return r;
}

void ocd_dbw_sb_add(owh_sb *b, const char *s, size_t n) {
    if (b->bad) return;
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap < b->n + n + 1) cap *= 2;
        char *g = realloc(b->p, cap);
        if (!g) { b->bad = 1; return; }
        b->p = g; b->cap = cap;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
}

void ocd_dbw_sb_str(owh_sb *b, const char *s) { ocd_dbw_sb_add(b, s, strlen(s)); }

/* A channel's type as the convention gives it in a message event. */
const char *ocd_dbw_owh_channel_type(sqlite3 *db, uint64_t channel_id) {
    sqlite3_stmt *st = NULL;
    int pub = 1, dm = 0, n = 0;
    if (sqlite3_prepare_v2(db, "SELECT is_public, kind='dm', (SELECT COUNT(*) FROM channel_members WHERE channel_id=?1)"
                               " FROM channels WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            pub = sqlite3_column_int(st, 0);
            dm = sqlite3_column_int(st, 1);
            n = sqlite3_column_int(st, 2);
        }
    }
    sqlite3_finalize(st);
    if (dm) return n > 2 ? "mpim" : "im";   /* an app's alone hear these */
    return pub ? "channel" : "group";
}

/* A body's text as an app reads it: every mention of a person as `<@U42>`,
 * whichever form its author typed, and @here, @channel and @everyone as the
 * convention writes them. A name that names no member is left as written. */
void ocd_dbw_owh_text(sqlite3 *db, owh_sb *b, uint64_t channel_id, const char *body, size_t len) {
    oct_mention m[OCT_MENTION_MAX];
    size_t found = oct_mention_scan(body, len, m, OCT_MENTION_MAX);
    if (found > OCT_MENTION_MAX) found = OCT_MENTION_MAX;
    owh_sb t = { 0 };
    size_t at = 0;
    for (size_t i = 0; i < found; i++) {
        if (m[i].start < at || m[i].start + m[i].len > len) continue;
        char rep[48] = "";
        if (m[i].kind == OCT_MENTION_HERE) snprintf(rep, sizeof rep, "<!here>");
        else if (m[i].kind == OCT_MENTION_CHANNEL) snprintf(rep, sizeof rep, "<!channel>");
        else if (m[i].kind == OCT_MENTION_EVERYONE) snprintf(rep, sizeof rep, "<!everyone>");
        else if (m[i].kind == OCT_MENTION_USER) {
            uint64_t uid = m[i].user_id;
            if (!uid) {
                sqlite3_stmt *q = NULL;
                if (sqlite3_prepare_v2(db,
                        "SELECT u.id FROM users u JOIN channel_members cm ON cm.user_id = u.id "
                        "WHERE cm.channel_id = ?1 AND u.is_system = 0 AND lower(u.display_name) = lower(?2) "
                        "ORDER BY u.id LIMIT 1;", -1, &q, NULL) == SQLITE_OK) {
                    sqlite3_bind_int64(q, 1, (sqlite3_int64)channel_id);
                    sqlite3_bind_text(q, 2, m[i].name, -1, SQLITE_STATIC);
                    if (sqlite3_step(q) == SQLITE_ROW) uid = (uint64_t)sqlite3_column_int64(q, 0);
                }
                sqlite3_finalize(q);
            }
            if (uid) snprintf(rep, sizeof rep, "<@U%llu>", (unsigned long long)uid);
        }
        if (!rep[0]) continue;
        ocd_dbw_sb_add(&t, body + at, m[i].start - at);
        ocd_dbw_sb_str(&t, rep);
        at = m[i].start + m[i].len;
    }
    ocd_dbw_sb_add(&t, body + at, len - at);
    if (t.bad) { ocd_dbw_sb_json(b, body, len); free(t.p); return; }
    ocd_dbw_sb_json(b, t.p ? t.p : "", t.n);
    free(t.p);
}

/* Message `mid` posted, changed or deleted: a `message` event, with the
 * subtype the convention gives it. */
/* An app's bot named in message `mid` (APPS.md §5.1): app_mention, to that
 * app alone, if it subscribed and may read mentions -- whoever else hears. */
static void owh_app_mention(sqlite3 *db, uint64_t mid, uint64_t cid, uint64_t author, const char *body, size_t blen,
                            const char *ts, const char *thread_ts) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT DISTINCT i.id FROM mentions m JOIN app_installs i ON i.bot_user_id=m.user_id"
                               " WHERE m.message_id=?1 AND m.kind=0 AND i.uninstalled_at_ms=0 AND i.bot_user_id<>?2;",
                           -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        return;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)author);
    uint64_t named[OCT_MENTION_MAX];
    size_t nn = 0;
    while (nn < OCT_MENTION_MAX && sqlite3_step(st) == SQLITE_ROW) named[nn++] = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    if (!nn) return;
    size_t n = 0;
    uint64_t *ids = ocd_dbw_owh_wanted(db, cid, "app_mention", &n), *mine = calloc(n ? n : 1, sizeof *mine);
    size_t k = 0;
    for (size_t i = 0; mine && i < n; i++)
        for (size_t q = 0; q < nn; q++)
            if (ids[i] == (named[q] | OCD_OWH_APP)) mine[k++] = ids[i];
    if (k) {
        owh_sb b = { 0 };
        ocd_dbw_sb_fmt(&b, "{\"type\":\"app_mention\",\"user\":\"U%llu\",\"text\":", (unsigned long long)author);
        ocd_dbw_owh_text(db, &b, cid, body, blen);
        ocd_dbw_sb_fmt(&b, ",\"ts\":\"%s\",\"channel\":\"%c%llu\"", ts, ocd_dbw_owh_prefix(db, cid), (unsigned long long)cid);
        if (thread_ts) ocd_dbw_sb_fmt(&b, ",\"thread_ts\":\"%s\"", thread_ts);
        ocd_dbw_sb_fmt(&b, ",\"event_ts\":\"%s\"}", ts);
        if (!b.bad) ocd_dbw_owh_queue(db, mine, k, b.p);
        free(b.p);
    }
    free(mine);
    free(ids);
}

/* The files message `mid` carries, as Slack's `files` array, appended to `b`:
 * how many. */
static int owh_files(sqlite3 *db, owh_sb *b, uint64_t mid) {
    sqlite3_stmt *st = NULL;
    int n = 0;
    if (sqlite3_prepare_v2(db, "SELECT id, filename, mime, size, created_at_ms, uploader_id FROM attachments"
                               " WHERE message_id=?1 AND reclaimed_at_ms=0 ORDER BY id;", -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        return 0;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
    while (sqlite3_step(st) == SQLITE_ROW) {
        ocd_dbw_sb_fmt(b, "%s{\"id\":\"F%llu\",\"name\":", n++ ? "," : ",\"files\":[",
                       (unsigned long long)sqlite3_column_int64(st, 0));
        ocd_dbw_sb_jstr(b, (const char *)sqlite3_column_text(st, 1));
        ocd_dbw_sb_str(b, ",\"title\":");
        ocd_dbw_sb_jstr(b, (const char *)sqlite3_column_text(st, 1));
        ocd_dbw_sb_str(b, ",\"mimetype\":");
        ocd_dbw_sb_jstr(b, (const char *)sqlite3_column_text(st, 2));
        ocd_dbw_sb_fmt(b, ",\"size\":%lld,\"created\":%lld,\"user\":\"U%lld\"}", (long long)sqlite3_column_int64(st, 3),
                       (long long)(sqlite3_column_int64(st, 4) / 1000), (long long)sqlite3_column_int64(st, 5));
    }
    sqlite3_finalize(st);
    if (n) ocd_dbw_sb_str(b, "]");
    return n;
}

/* Each file message `mid` shares in `cid`: file_shared, to whoever takes it
 * from there (APPS.md §5.1). A file is shared only by the message that
 * carries it, so this is where every file_shared comes from. */
static void owh_file_shared(sqlite3 *db, uint64_t mid, uint64_t cid, uint64_t author, const char *ts) {
    size_t n = 0;
    uint64_t *ids = ocd_dbw_owh_wanted(db, cid, "file_shared", &n);
    if (!n) { free(ids); return; }
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT id FROM attachments WHERE message_id=?1 AND reclaimed_at_ms=0 ORDER BY id;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
        char cp = ocd_dbw_owh_prefix(db, cid);
        while (sqlite3_step(st) == SQLITE_ROW) {
            unsigned long long f = (unsigned long long)sqlite3_column_int64(st, 0);
            owh_sb b = { 0 };
            ocd_dbw_sb_fmt(&b, "{\"type\":\"file_shared\",\"channel_id\":\"%c%llu\",\"file_id\":\"F%llu\","
                               "\"user_id\":\"U%llu\",\"file\":{\"id\":\"F%llu\"},\"event_ts\":\"%s\"}",
                           cp, (unsigned long long)cid, f, (unsigned long long)author, f, ts);
            if (!b.bad) ocd_dbw_owh_queue(db, ids, n, b.p);
            free(b.p);
        }
    }
    sqlite3_finalize(st);
    free(ids);
}

static void owh_message(sqlite3 *db, uint64_t mid, int what) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT m.channel_id, m.author_id, COALESCE(m.body,''), COALESCE(m.parent_id,0), m.kind,"
            "       u.kind <> 'human', EXISTS(SELECT 1 FROM actions a WHERE a.message_id=m.id),"
            "       COALESCE(m.deleted_by, 0), m.created_at_ms,"
            "       COALESCE((SELECT p.created_at_ms FROM messages p WHERE p.id = m.parent_id), 0), m.also_channel,"
            "       COALESCE(m.author_name,''), COALESCE(m.author_icon,'')"
            "  FROM messages m JOIN users u ON u.id = m.author_id WHERE m.id=?1;", -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        return;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
    if (sqlite3_step(st) != SQLITE_ROW || sqlite3_column_int(st, 4) != (int)OCW_MSG_KIND_MESSAGE) {
        sqlite3_finalize(st);
        return;
    }
    uint64_t cid = (uint64_t)sqlite3_column_int64(st, 0), author = (uint64_t)sqlite3_column_int64(st, 1);
    char *body = strdup((const char *)sqlite3_column_text(st, 2));
    size_t blen = body ? strlen(body) : 0;
    uint64_t parent = (uint64_t)sqlite3_column_int64(st, 3);
    int bot = sqlite3_column_int(st, 5), action = sqlite3_column_int(st, 6);
    int broadcast = parent && sqlite3_column_int(st, 10);
    uint64_t by = (uint64_t)sqlite3_column_int64(st, 7);
    /* Each id as its `ts`, the second it was posted and the id (ARCH-131). */
    char ts[OCD_WEBAPI_TS_MAX], pts[OCD_WEBAPI_TS_MAX];
    ocd_webapi_ts(ts, (uint64_t)sqlite3_column_int64(st, 8), mid);
    ocd_webapi_ts(pts, (uint64_t)sqlite3_column_int64(st, 9), parent);
    /* The name and icon a bot posted under (chat:write.customize). */
    char *face = bot ? strdup((const char *)sqlite3_column_text(st, 11)) : NULL;
    char *icon = bot ? strdup((const char *)sqlite3_column_text(st, 12)) : NULL;
    sqlite3_finalize(st);
    if (what == OWH_MSG_NEW && body) owh_app_mention(db, mid, cid, author, body, blen, ts, parent ? pts : NULL);
    if (what == OWH_MSG_NEW) owh_file_shared(db, mid, cid, author, ts);
    size_t n = 0;
    uint64_t *ids = body ? ocd_dbw_owh_wanted(db, cid, "message", &n) : NULL;
    if (!n) { free(ids); free(body); free(face); free(icon); return; }
    const char *text = body;
    size_t tlen = blen;
    if (action && tlen >= 3 && strncmp(text, "/me", 3) == 0) {    /* the action's words, "/me" gone */
        text += 3; tlen -= 3;
        while (tlen && *text == ' ') { text++; tlen--; }
    }
    const char *ctype = ocd_dbw_owh_channel_type(db, cid);
    char cp = ocd_dbw_owh_prefix(db, cid);
    unsigned long long c = (unsigned long long)cid, u = (unsigned long long)author;
    owh_sb b = { 0 };
    if (what == OWH_MSG_DELETED) {
        ocd_dbw_sb_fmt(&b, "{\"type\":\"message\",\"subtype\":\"message_deleted\",\"hidden\":true,"
                   "\"channel\":\"%c%llu\",\"channel_type\":\"%s\",\"deleted_ts\":\"%s\","
                   "\"ts\":\"%s\",\"event_ts\":\"%s\"", cp, c, ctype, ts, ts, ts);
        if (by) ocd_dbw_sb_fmt(&b, ",\"user\":\"U%llu\"", (unsigned long long)by);
        ocd_dbw_sb_str(&b, "}");
    } else {
        owh_sb m = { 0 }, f = { 0 };
        int files = owh_files(db, &f, mid);
        ocd_dbw_sb_str(&m, "{\"type\":\"message\"");
        if (what == OWH_MSG_NEW && broadcast) ocd_dbw_sb_str(&m, ",\"subtype\":\"thread_broadcast\"");
        else if (what == OWH_MSG_NEW && files) ocd_dbw_sb_str(&m, ",\"subtype\":\"file_share\"");
        else if (what == OWH_MSG_NEW && bot) ocd_dbw_sb_str(&m, ",\"subtype\":\"bot_message\"");
        else if (what == OWH_MSG_NEW && action) ocd_dbw_sb_str(&m, ",\"subtype\":\"me_message\"");
        if (what == OWH_MSG_NEW) ocd_dbw_sb_fmt(&m, ",\"channel\":\"%c%llu\",\"channel_type\":\"%s\"", cp, c, ctype);
        ocd_dbw_sb_fmt(&m, ",\"user\":\"U%llu\"", u);
        if (face && face[0]) { ocd_dbw_sb_str(&m, ",\"username\":"); ocd_dbw_sb_jstr(&m, face); }
        if (icon && icon[0] == ':') { ocd_dbw_sb_str(&m, ",\"icons\":{\"emoji\":"); ocd_dbw_sb_jstr(&m, icon); ocd_dbw_sb_str(&m, "}"); }
        else if (icon && icon[0]) {
            static const char *const SIZES[] = { "image_36", "image_48", "image_72" };
            for (int k = 0; k < 3; k++) {
                ocd_dbw_sb_fmt(&m, "%s\"%s\":", k ? "," : ",\"icons\":{", SIZES[k]);
                ocd_dbw_sb_jstr(&m, icon);
            }
            ocd_dbw_sb_str(&m, "}");
        }
        ocd_dbw_sb_str(&m, ",\"text\":");
        ocd_dbw_owh_text(db, &m, cid, text, tlen);
        if (files) {   /* the files it shares, as Slack's file_share carries them */
            ocd_dbw_sb_add(&m, f.p ? f.p : "", f.n);
            if (what == OWH_MSG_NEW) ocd_dbw_sb_str(&m, ",\"upload\":true");
        }
        if (f.bad) m.bad = 1;
        free(f.p);
        ocd_dbw_sb_fmt(&m, ",\"ts\":\"%s\"", ts);
        if (parent) ocd_dbw_sb_fmt(&m, ",\"thread_ts\":\"%s\"", pts);
        if (what == OWH_MSG_NEW) ocd_dbw_sb_fmt(&m, ",\"event_ts\":\"%s\"}", ts);
        else ocd_dbw_sb_fmt(&m, ",\"edited\":{\"user\":\"U%llu\",\"ts\":\"%s\"}}", u, ts);
        if (what == OWH_MSG_NEW) ocd_dbw_sb_add(&b, m.p ? m.p : "", m.n);
        else {
            ocd_dbw_sb_fmt(&b, "{\"type\":\"message\",\"subtype\":\"message_changed\",\"hidden\":true,"
                       "\"channel\":\"%c%llu\",\"channel_type\":\"%s\",\"message\":", cp, c, ctype);
            ocd_dbw_sb_add(&b, m.p ? m.p : "", m.n);
            ocd_dbw_sb_fmt(&b, ",\"ts\":\"%s\",\"event_ts\":\"%s\"}", ts, ts);
        }
        if (m.bad) b.bad = 1;
        free(m.p);
    }
    if (!b.bad) ocd_dbw_owh_queue(db, ids, n, b.p);
    free(b.p);
    free(ids);
    free(body);
    free(face);
    free(icon);
}

/* A reaction added to or taken from message `mid` by `uid`. */
static void owh_reaction(sqlite3 *db, uint64_t channel_id, uint64_t mid, uint64_t uid, const char *emoji, int added) {
    size_t n = 0;
    uint64_t *ids = ocd_dbw_owh_wanted(db, channel_id, added ? "reaction_added" : "reaction_removed", &n);
    if (!n) { free(ids); return; }
    uint64_t author = 0, at_ms = 0;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT author_id, created_at_ms FROM messages WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
        if (sqlite3_step(st) == SQLITE_ROW) {
            author = (uint64_t)sqlite3_column_int64(st, 0);
            at_ms = (uint64_t)sqlite3_column_int64(st, 1);
        }
    }
    sqlite3_finalize(st);
    char ts[OCD_WEBAPI_TS_MAX];
    ocd_webapi_ts(ts, at_ms, mid);
    owh_sb b = { 0 };
    ocd_dbw_sb_fmt(&b, "{\"type\":\"%s\",\"user\":\"U%llu\",\"reaction\":", added ? "reaction_added" : "reaction_removed",
           (unsigned long long)uid);
    ocd_dbw_sb_jstr(&b, emoji);
    ocd_dbw_sb_fmt(&b, ",\"item_user\":\"U%llu\",\"item\":{\"type\":\"message\",\"channel\":\"%c%llu\",\"ts\":\"%s\"},"
               "\"event_ts\":\"%s\"}", (unsigned long long)author, ocd_dbw_owh_prefix(db, channel_id),
               (unsigned long long)channel_id, ts, ts);
    if (!b.bad) ocd_dbw_owh_queue(db, ids, n, b.p);
    free(b.p);
    free(ids);
}

/* A group with this handle, or 0. */
uint64_t ocd_dbw_group_by_handle(sqlite3 *db, const char *handle) {
    sqlite3_stmt *st = NULL;
    uint64_t id = 0;
    sqlite3_prepare_v2(db, "SELECT id FROM user_groups WHERE lower(handle) = lower(?1);", -1, &st, NULL);
    sqlite3_bind_text(st, 1, handle, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) == SQLITE_ROW) id = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return id;
}

/* Is this channel archived (REQ-035)? archived_at_ms non-NULL is the flag. */
int ocd_dbw_channel_is_archived(sqlite3 *db, uint64_t channel_id) {
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT archived_at_ms FROM channels WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
    int archived = (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_type(st, 0) != SQLITE_NULL);
    sqlite3_finalize(st);
    return archived;
}

/* Whether `channel_id` is a DM with the workspace's own sender: what the
 * workspace says there takes no reply, since nobody reads it. */
int ocd_dbw_workspace_dm(sqlite3 *db, uint64_t channel_id) {
    sqlite3_stmt *st = NULL;
    int yes = 0;
    sqlite3_prepare_v2(db,
        "SELECT 1 FROM channels c JOIN channel_members cm ON cm.channel_id = c.id "
        "JOIN users u ON u.id = cm.user_id WHERE c.id = ?1 AND c.kind = 'dm' AND u.is_system = 1;",
        -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
    yes = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    return yes;
}

int ocd_dbw_channel_post_access(sqlite3 *db, uint64_t channel_id, uint64_t user_id) {
    uint8_t is_public = 0;
    if (!ocd_dbw_channel_exists(db, channel_id, &is_public)) return CH_UNKNOWN;
    /* Archived is read-only (REQ-035), enforced here so every write path that
     * has a user behind it — send, threaded reply, attachment upload — inherits
     * it rather than each remembering. Checked before membership so an archived
     * channel refuses uniformly, and so a public one does not silently auto-join
     * someone into a dead room.
     *
     * The incoming-webhook post is the one writer with NO user to check, so it
     * cannot come through here and tests ocd_dbw_channel_is_archived directly. This
     * comment used to claim it inherited the rule; it did not, and a token
     * holder could write into an archived channel. */
    if (ocd_dbw_channel_is_archived(db, channel_id)) return CH_ARCHIVED;
    if (ocd_dbw_is_member(db, channel_id, user_id)) return CH_OK;
    if (is_public) { ocd_dbw_add_membership(db, channel_id, user_id); return CH_OK; }
    return CH_DENIED;
}

/* Keyword hits (REQ-135, ARCH-103). Written into `mentions` with their own kind,
 * so the push query's MENTIONS branch, the activity feed and the reader's
 * highlight all keep working with no further change — the three places a
 * parallel table would have had to be taught about, where the first one that
 * forgot would be a keyword that notifies but never appears.
 *
 * Matched by the SHARED scanner, never by SQL: "deploy" must not match
 * "deployment", phrases are allowed, and the client has to highlight exactly
 * what the server notified on (ARCH-89's argument, second time).
 *
 * The author's own keywords are skipped — your own message is not news — and
 * a hit is skipped where the @ scanner already named that person, so one message
 * cannot notify them twice for the same reason.
 *
 * Thread messages included, deliberately diverging from Slack: a thread is where
 * the substantive discussion usually is, and the worst place to go deaf. */
static void store_keyword_hits(sqlite3 *db, uint64_t mid, uint64_t channel_id,
                               uint64_t author_id, const void *body, size_t body_len,
                               uint64_t ts) {
    if (!body || !body_len || ocd_dbw_channel_is_e2e(db, channel_id)) return;
    sqlite3_stmt *q = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT k.user_id, k.term FROM notify_keywords k "
            "  JOIN channel_members cm ON cm.user_id = k.user_id "
            " WHERE cm.channel_id = ?1 AND k.user_id <> ?2;", -1, &q, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_int64(q, 1, (sqlite3_int64)channel_id);
    sqlite3_bind_int64(q, 2, (sqlite3_int64)author_id);
    sqlite3_stmt *ins = NULL;
    if (sqlite3_prepare_v2(db,
            "INSERT INTO mentions(message_id, channel_id, user_id, kind, "
            "                     span_start, span_len, created_at_ms) "
            "SELECT ?1,?2,?3,?4,?5,?6,?7 WHERE NOT EXISTS("
            "   SELECT 1 FROM mentions WHERE message_id=?1 AND user_id=?3);",
            -1, &ins, NULL) != SQLITE_OK) { sqlite3_finalize(q); return; }
    while (sqlite3_step(q) == SQLITE_ROW) {
        uint64_t uid = (uint64_t)sqlite3_column_int64(q, 0);
        const unsigned char *term = sqlite3_column_text(q, 1);
        size_t st_off = 0, st_len = 0;
        /* A keyword inside a spoiler alerts nobody (MARKDOWN.md §1d). */
        if (!term || !oct_rt_keyword_match((const char *)body, body_len,
                                          (const char *)term, &st_off, &st_len)) continue;
        sqlite3_reset(ins);
        sqlite3_bind_int64(ins, 1, (sqlite3_int64)mid);
        sqlite3_bind_int64(ins, 2, (sqlite3_int64)channel_id);
        sqlite3_bind_int64(ins, 3, (sqlite3_int64)uid);
        sqlite3_bind_int  (ins, 4, OCT_MENTION_KEYWORD);
        sqlite3_bind_int  (ins, 5, (int)st_off);
        sqlite3_bind_int  (ins, 6, (int)st_len);
        sqlite3_bind_int64(ins, 7, (sqlite3_int64)ts);
        sqlite3_step(ins);
    }
    sqlite3_finalize(ins);
    sqlite3_finalize(q);
}

/* What the sender can DO about a name that resolved to nobody here (REQ-287),
 * answered where the channel is in hand rather than guessed at by the client.
 * Shared by SEND and SEND_REPLY: a mention in a thread is still a mention, and
 * the notice it produces has to say the same things. */
static void fill_unresolved_context(sqlite3 *db, uint64_t channel_id,
                                    ocw_mention_unresolved *unres) {
    if (!unres->count) return;
    sqlite3_stmt *ci = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT kind, is_public, archived_at_ms FROM channels WHERE id = ?1;",
            -1, &ci, NULL) != SQLITE_OK) return;
    sqlite3_bind_int64(ci, 1, (sqlite3_int64)channel_id);
    if (sqlite3_step(ci) == SQLITE_ROW) {
        const unsigned char *kind = sqlite3_column_text(ci, 0);
        int is_dm = kind && strcmp((const char *)kind, "dm") == 0;
        unres->is_private = sqlite3_column_int(ci, 1) ? 0 : 1;
        /* A DM has nobody to add, and an archived channel takes no writes
         * (REQ-035): offering the action would be offering a failure. */
        unres->can_add = (!is_dm && sqlite3_column_type(ci, 2) == SQLITE_NULL) ? 1 : 0;
    }
    sqlite3_finalize(ci);
}

static void unreached_add(unreached_set *u, uint64_t id) {
    for (size_t i = 0; i < u->n; i++) if (u->ids[i] == id) return;
    if (u->n == u->cap) {
        size_t cap = u->cap ? u->cap * 2 : 16;
        uint64_t *g = realloc(u->ids, cap * sizeof *g);
        if (!g) return;
        u->ids = g; u->cap = cap;
    }
    u->ids[u->n++] = id;
}

/* Resolve the @mentions in a message body and record them (REQ-221, ARCH-89).
 *
 * The scan itself is libs/octext/src/oct/mention.c, which the client links too — the rule
 * for "what is a mention" must be one implementation or the highlight a reader
 * sees and the notification the server sends can disagree, and nobody would be
 * able to tell from either side alone.
 *
 * Resolution happens HERE because only the daemon has the roster. An unmatched
 * name is simply not a mention: it stays as text in the body and notifies
 * nobody, which is the right outcome for a typo. */
void ocd_dbw_store_mentions(sqlite3 *db, uint64_t mid, uint64_t channel_id,
                           const void *body, size_t body_len, uint64_t ts,
                           ocw_mention_unresolved *unres, uint16_t *unres_total) {
    unreached_set unreached = { NULL, 0, 0 };
    /* An encrypted DM's body is ciphertext (PRIVATE-DM.md): no mention of any
     * kind is read from it, so a broadcast there stores no row and notifies
     * nobody, and its message carries broadcast_stored 0 (REQ-221). */
    if (!body || !body_len || ocd_dbw_channel_is_e2e(db, channel_id)) return;
    oct_mention m[OCT_MENTION_MAX];
    size_t n = oct_mention_scan((const char *)body, body_len, m, OCT_MENTION_MAX);
    if (n > OCT_MENTION_MAX) n = OCT_MENTION_MAX;   /* the rest are ignored, not an error */
    /* A mention inside a spoiler notifies nobody (MARKDOWN.md §1d): it gets no
     * row, of any kind, broadcasts and groups included. */
    {
        size_t k = 0;
        for (size_t i = 0; i < n; i++)
            if (!oct_rt_in_spoiler((const char *)body, body_len, m[i].start)) m[k++] = m[i];
        n = k;
    }

    sqlite3_stmt *ins = NULL;
    if (sqlite3_prepare_v2(db,
            "INSERT INTO mentions(message_id, channel_id, user_id, kind, "
            "                     span_start, span_len, created_at_ms) "
            "VALUES(?1,?2,?3,?4,?5,?6,?7);", -1, &ins, NULL) != SQLITE_OK)
        return;

    /* Public channels resolve a mention against the whole roster; private ones
     * only against their members (REQ-288). The split is not a nicety: in a
     * public channel the person can already open the message, so the notification
     * is the only thing missing, and withholding it just means they find out late
     * or never. In a private one they cannot read it at all, and a notification
     * pointing at something unreadable is worse than silence. */
    /* Who may notify a whole large channel (OPENCHIME_BROADCAST_MENTIONS and
     * _LARGE, REQ-221): from anyone else @channel, @everyone and @here stay in
     * the message as text and get no row, so they notify nobody. */
    int broadcast_ok = 1;
    {
        const ocd_config *cf = ocd_config_get();
        if (cf->broadcast_mentions != 0) {
            uint64_t author = 0;
            int64_t members = 0;
            sqlite3_stmt *bq = NULL;
            if (sqlite3_prepare_v2(db,
                    "SELECT author_id, (SELECT COUNT(*) FROM channel_members WHERE channel_id=?2) "
                    "FROM messages WHERE id=?1;", -1, &bq, NULL) == SQLITE_OK) {
                sqlite3_bind_int64(bq, 1, (sqlite3_int64)mid);
                sqlite3_bind_int64(bq, 2, (sqlite3_int64)channel_id);
                if (sqlite3_step(bq) == SQLITE_ROW) {
                    author = (uint64_t)sqlite3_column_int64(bq, 0);
                    members = sqlite3_column_int64(bq, 1);
                }
                sqlite3_finalize(bq);
            }
            if (members >= cf->broadcast_large)
                broadcast_ok = cf->broadcast_mentions == 1 && ocd_dbw_get_role(db, author) >= OCW_ROLE_ADMIN;
        }
    }
    int chan_public = 0;
    {
        sqlite3_stmt *cq = NULL;
        if (sqlite3_prepare_v2(db, "SELECT is_public, kind FROM channels WHERE id = ?1;",
                               -1, &cq, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(cq, 1, (sqlite3_int64)channel_id);
            if (sqlite3_step(cq) == SQLITE_ROW) {
                const unsigned char *k = sqlite3_column_text(cq, 1);
                /* A DM is never "public" here whatever the column says — there is
                 * no joining one, so there is nobody outside it to notify. */
                chan_public = sqlite3_column_int(cq, 0) && !(k && strcmp((const char *)k, "dm") == 0);
            }
            sqlite3_finalize(cq);
        }
    }

    uint64_t named[OCT_MENTION_MAX];
    size_t n_named = 0;
    for (size_t i = 0; i < n; i++) {
        int64_t uid = 0;
        /* A group's handle first (REQ-308): it wins a clash with a person's
         * name, which only an identity provider's name at first sign-in can
         * make. Each member it reaches gets a row of their own, as a personal
         * mention would, resolved now: who is in the group later changes later
         * mentions, not this one. Who it cannot reach is told to the sender as
         * a person not in the channel is (REQ-287), and in a public channel
         * still gets the mention (REQ-288). */
        uint64_t gid = m[i].kind == OCT_MENTION_USER && !m[i].user_id ? ocd_dbw_group_by_handle(db, m[i].name) : 0;
        if (gid && ocd_dbw_group_disabled(db, gid)) continue;    /* a group disabled mentions nobody */
        if (gid) {
            ocd_group_row g;
            if (!ocd_dbw_load_group(db, gid, &g)) continue;
            sqlite3_stmt *gi = NULL;
            sqlite3_prepare_v2(db,
                "INSERT INTO mentions(message_id, channel_id, user_id, kind, span_start, span_len, "
                "                     created_at_ms, group_id) VALUES(?1,?2,?3,?4,?5,?6,?7,?8);",
                -1, &gi, NULL);
            for (uint16_t k = 0; gi && k < g.n_members; k++) {
                uint64_t who = g.members[k];
                int in = ocd_dbw_is_member(db, channel_id, who);
                if (!in) {
                    unreached_add(&unreached, who);
                    if (unres && unres->count < OCW_UNRESOLVED_MAX) {
                        int dup = 0;
                        for (uint16_t q = 0; q < unres->count; q++)
                            if (unres->who[q].user_id == who) { dup = 1; break; }
                        if (!dup) {
                            sqlite3_stmt *nq = NULL;
                            sqlite3_prepare_v2(db, "SELECT display_name FROM users WHERE id=?;", -1, &nq, NULL);
                            sqlite3_bind_int64(nq, 1, (sqlite3_int64)who);
                            const unsigned char *dn = sqlite3_step(nq) == SQLITE_ROW ? sqlite3_column_text(nq, 0) : NULL;
                            unres->who[unres->count].user_id = who;
                            snprintf(unres->who[unres->count].name, sizeof unres->who[unres->count].name,
                                     "%.*s", (int)(sizeof unres->who[unres->count].name - 1),
                                     dn ? (const char *)dn : "");
                            unres->count++;
                            sqlite3_finalize(nq);
                        }
                    }
                    if (!chan_public) continue;
                }
                sqlite3_reset(gi);
                sqlite3_bind_int64(gi, 1, (sqlite3_int64)mid);
                sqlite3_bind_int64(gi, 2, (sqlite3_int64)channel_id);
                sqlite3_bind_int64(gi, 3, (sqlite3_int64)who);
                sqlite3_bind_int(gi, 4, (int)OCT_MENTION_GROUP);
                sqlite3_bind_int64(gi, 5, (sqlite3_int64)m[i].start);
                sqlite3_bind_int64(gi, 6, (sqlite3_int64)m[i].len);
                sqlite3_bind_int64(gi, 7, (sqlite3_int64)ts);
                sqlite3_bind_int64(gi, 8, (sqlite3_int64)gid);
                sqlite3_step(gi);
            }
            sqlite3_finalize(gi);
            ocd_dbw_group_row_free(&g);
            continue;
        }
        if ((m[i].kind == OCT_MENTION_HERE || m[i].kind == OCT_MENTION_CHANNEL ||
             m[i].kind == OCT_MENTION_EVERYONE) && !broadcast_ok)
            continue;
        if (m[i].kind == OCT_MENTION_USER) {
            /* Match the display name case-insensitively among this channel's
             * members -- or, for the id form (<@U42>), the id itself, under
             * the same rules. Membership is asked first regardless of channel
             * kind, because "are they in it" is also what REQ-287 reports. */
            sqlite3_stmt *q = NULL;
            if (sqlite3_prepare_v2(db,
                    "SELECT u.id FROM users u JOIN channel_members cm ON cm.user_id = u.id "
                    "WHERE cm.channel_id = ?1 AND u.disabled = 0 AND u.is_system = 0 "
                    "  AND (CASE WHEN ?3 <> 0 THEN u.id = ?3 "
                    "            ELSE lower(u.display_name) = lower(?2) END) LIMIT 1;", -1, &q, NULL) != SQLITE_OK)
                continue;
            sqlite3_bind_int64(q, 1, (sqlite3_int64)channel_id);
            sqlite3_bind_text(q, 2, m[i].name, -1, SQLITE_STATIC);
            sqlite3_bind_int64(q, 3, (sqlite3_int64)m[i].user_id);
            if (sqlite3_step(q) == SQLITE_ROW) uid = sqlite3_column_int64(q, 0);
            sqlite3_finalize(q);
            if (!uid) {
                /* Not a member — but is it a PERSON? A typo and a colleague who
                 * is simply not in this channel look identical from here, and
                 * they are completely different situations for the sender
                 * (REQ-287). Ask the tenant roster before deciding it was noise.
                 * A visitor is not on it (SCHEMA.md §3bj): naming one is noise,
                 * and says nothing about who writes in through the widget. */
                uint64_t outsider = 0;
                sqlite3_stmt *w = NULL;
                if (sqlite3_prepare_v2(db,
                        "SELECT id, display_name FROM users "
                        "WHERE disabled = 0 AND is_system = 0 AND kind <> 'visitor' "
                        "  AND (CASE WHEN ?2 <> 0 THEN id = ?2 "
                        "            ELSE lower(display_name) = lower(?1) END) LIMIT 1;",
                        -1, &w, NULL) == SQLITE_OK) {
                    sqlite3_bind_text(w, 1, m[i].name, -1, SQLITE_STATIC);
                    sqlite3_bind_int64(w, 2, (sqlite3_int64)m[i].user_id);
                    if (sqlite3_step(w) == SQLITE_ROW) {
                        outsider = (uint64_t)sqlite3_column_int64(w, 0);
                        unreached_add(&unreached, outsider);
                        if (unres && unres->count < OCW_UNRESOLVED_MAX) {
                            int dup = 0;
                            for (uint16_t k = 0; k < unres->count; k++)
                                if (unres->who[k].user_id == outsider) { dup = 1; break; }
                            /* Mentioning the same absent person twice in one
                             * message is one problem, not two. */
                            if (!dup) {
                                const unsigned char *dn = sqlite3_column_text(w, 1);
                                unres->who[unres->count].user_id = outsider;
                                /* The fallback is the mention token AS TYPED,
                                 * which the scanner allows to be longer than
                                 * any legal display name -- so this copy is
                                 * bounded on purpose, and the precision says
                                 * so rather than leaving the compiler to
                                 * notice the buffer is the smaller of the
                                 * two. An @-token that does not fit cannot
                                 * name a real user anyway, which is why it is
                                 * in the unresolved list. */
                                snprintf(unres->who[unres->count].name,
                                         sizeof unres->who[unres->count].name,
                                         "%.*s",
                                         (int)(sizeof unres->who[unres->count].name - 1),
                                         dn ? (const char *)dn : m[i].name);
                                unres->count++;
                            }
                        }
                    }
                    sqlite3_finalize(w);
                }
                /* REQ-288: in a public channel they still get the mention, so it
                 * is stored and reaches their activity feed. The sender is told
                 * either way (REQ-287) — being notified is not the same as being
                 * IN the channel, and only membership gets them what comes next. */
                if (outsider && chan_public) uid = (int64_t)outsider;
                else continue;                     /* private, or not a person: just text */
            }
            /* One row per person per message, however often and in whichever
             * form they are named (`@ada` and `<@U42>`): one row is one
             * notification. */
            int again = 0;
            for (size_t q2 = 0; q2 < n_named && !again; q2++) again = named[q2] == (uint64_t)uid;
            if (again) continue;
            if (n_named < OCT_MENTION_MAX) named[n_named++] = (uint64_t)uid;
        }
        sqlite3_reset(ins);
        sqlite3_bind_int64(ins, 1, (sqlite3_int64)mid);
        sqlite3_bind_int64(ins, 2, (sqlite3_int64)channel_id);
        if (uid) sqlite3_bind_int64(ins, 3, uid); else sqlite3_bind_null(ins, 3);
        sqlite3_bind_int(ins, 4, (int)m[i].kind);
        sqlite3_bind_int64(ins, 5, (sqlite3_int64)m[i].start);
        sqlite3_bind_int64(ins, 6, (sqlite3_int64)m[i].len);
        sqlite3_bind_int64(ins, 7, (sqlite3_int64)ts);
        sqlite3_step(ins);
    }
    sqlite3_finalize(ins);
    if (unres_total) *unres_total = (uint16_t)(unreached.n > 65535 ? 65535 : unreached.n);
    free(unreached.ids);
}

/* Link the caller's pending attachments to message `mid` (REQ-140). An id links
 * only if it is a finalized, still-unlinked attachment the same user uploaded to
 * this same channel; any other id is silently ignored (it simply isn't shared). */
static __thread int g_link_any_uploader;   /* set only around RESTORE_FILE's send */
void ocd_dbw_link_any_uploader(int on) { g_link_any_uploader = on; }
static void link_attachments(sqlite3 *db, uint64_t mid, uint64_t channel_id,
                             uint64_t uploader_id, const uint64_t *ids, uint16_t n) {
    sqlite3_stmt *st = NULL;
    /* A recovered file (RESTORE_FILE) is posted by whoever restores it, not
     * only its uploader; its stamp goes as it is attached again. */
    sqlite3_prepare_v2(db, g_link_any_uploader
        ? "UPDATE attachments SET message_id=?1, detached_at_ms=0, detached_by=0 "
          "WHERE id=?2 AND message_id IS NULL AND sha256 IS NOT NULL AND reclaimed_at_ms = 0 "
          "  AND (?3 = ?3) AND channel_id=?4;"
        : "UPDATE attachments SET message_id=? "
          "WHERE id=? AND message_id IS NULL AND sha256 IS NOT NULL "
          "  AND uploader_id=? AND channel_id=?;", -1, &st, NULL);
    for (uint16_t i = 0; i < n && i < OCW_MAX_ATTACH; i++) {
        sqlite3_reset(st);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)ids[i]);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)uploader_id);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)channel_id);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
}

/* The author's display name (users.display_name), or NULL if unset. Caller frees.
 * Used to stamp a live BROADCAST with the sender's name (ARCH-74 client). */
static char *lookup_display_name(sqlite3 *db, uint64_t user_id) {
    sqlite3_stmt *st = NULL;
    char *name = NULL;
    if (sqlite3_prepare_v2(db, "SELECT display_name FROM users WHERE id=?;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)user_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char *dn = sqlite3_column_text(st, 0);
            if (dn && dn[0]) name = strdup((const char *)dn);
        }
        sqlite3_finalize(st);
    }
    return name;
}

/* Forget one draft. Used by the send paths and the user cascade; a no-op when
 * there is nothing stored, which is the common case. */
static void drop_draft(sqlite3 *db, uint64_t user_id, uint64_t channel_id, uint64_t thread_root) {
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "DELETE FROM drafts WHERE user_id=? AND channel_id=? AND thread_root=? AND name='';", -1, &st, NULL);   /* the composer's: named ones stay */
    sqlite3_bind_int64(st, 1, (sqlite3_int64)user_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)channel_id);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)thread_root);
    sqlite3_step(st);
    sqlite3_finalize(st);
}

static void store_forward(sqlite3 *db, uint64_t mid, const ocd_job *j) {
    if (!j->src_channel || !j->src_message) return;
    /* Nothing goes into or out of an encrypted DM this way: its text is
     * ciphertext, and an excerpt of it here would be one in plain view. */
    if (ocd_dbw_channel_is_e2e(db, j->src_channel) || ocd_dbw_channel_is_e2e(db, j->channel_id)) return;
    if (!ocd_dbw_channel_read_access(db, j->src_channel, j->user_id)) return;

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT m.author_id, COALESCE(m.body, ''), "
            "       (SELECT COUNT(*) FROM attachments a WHERE a.message_id = m.id), "
            /* The FIRST file's name, which is what a card can show; the count
             * beside it covers the rest ("report.txt and 2 more"). */
            "       COALESCE((SELECT a.filename FROM attachments a "
            "                 WHERE a.message_id = m.id ORDER BY a.id LIMIT 1), ''), "
            /* An action's excerpt is its action text, and the forward says so
             * (REQ-058): the card reads "<author> <text>". */
            "       (SELECT ac.text_start FROM actions ac WHERE ac.message_id = m.id) "
            "FROM messages m WHERE m.id=?1 AND m.channel_id=?2 "
            "  AND m.deleted_at_ms IS NULL;", -1, &st, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->src_message);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->src_channel);
    uint64_t author = 0, n_attach = 0;
    char excerpt[FORWARD_EXCERPT_MAX + 1];
    char aname[256] = "";
    size_t ex_len = 0;
    int found = 0, src_action = 0;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *b = sqlite3_column_text(st, 1);
        size_t bl = (size_t)sqlite3_column_bytes(st, 1);
        if (sqlite3_column_type(st, 4) != SQLITE_NULL) {
            size_t ts = (size_t)sqlite3_column_int64(st, 4);
            if (b && ts < bl) { b += ts; bl -= ts; src_action = 1; }
        }
        author   = (uint64_t)sqlite3_column_int64(st, 0);
        n_attach = (uint64_t)sqlite3_column_int64(st, 2);
        const char *an = (const char *)sqlite3_column_text(st, 3);
        if (an) snprintf(aname, sizeof aname, "%s", an);
        /* Cut at a character, a spoiler hidden (MARKDOWN.md §1d). */
        ex_len = b ? oct_rt_plain_excerpt((const char *)b, bl, excerpt, sizeof excerpt) : 0;
        found = 1;
    }
    sqlite3_finalize(st);
    if (!found) return;
    excerpt[ex_len] = 0;

    sqlite3_prepare_v2(db,
        "INSERT INTO forwards(message_id, src_channel, src_message, src_author, "
        "                     excerpt, n_attach, attach_name, src_action) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?);", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->src_channel);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)j->src_message);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)author);
    sqlite3_bind_text (st, 5, excerpt, (int)ex_len, SQLITE_STATIC);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)n_attach);
    sqlite3_bind_text (st, 7, aname, -1, SQLITE_STATIC);
    sqlite3_bind_int  (st, 8, src_action);
    sqlite3_step(st);
    sqlite3_finalize(st);
}

void ocd_dbwriter_index_message(sqlite3 *db, uint64_t mid, uint64_t channel_id, const char *body, size_t len, uint64_t ts) {
    ocw_mention_unresolved un;
    uint16_t total = 0;
    memset(&un, 0, sizeof un);
    if (len >= 4 && !memcmp(body, "/me ", 4)) ocd_dbw_store_action(db, mid);
    if (memchr(body, '@', len)) ocd_dbw_store_mentions(db, mid, channel_id, body, len, ts, &un, &total);
}

ocd_dbres *ocd_dbw_process_send(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;
    r->author_id = j->user_id;
    memcpy(r->idem, j->idem, OCD_IDEM_LEN);

    /* Idempotent replay: a known (channel, token) re-acks the original id. */
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db,
        "SELECT s.message_id, m.created_at_ms FROM sent_messages s "
        "JOIN messages m ON m.id = s.message_id "
        "WHERE s.channel_id=? AND s.idempotency_token=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
    sqlite3_bind_blob(st, 2, j->idem, OCD_IDEM_LEN, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) {
        r->type = OCD_RES_SEND_OK;
        r->message_id = (uint64_t)sqlite3_column_int64(st, 0);
        r->server_time = (uint64_t)sqlite3_column_int64(st, 1);
        r->duplicate = 1;
        sqlite3_finalize(st);
        return r;
    }
    sqlite3_finalize(st);

    if (!j->n_attach && !j->src_message && !j->n_poll_opts && body_blank(db, j)) {
        r->type = OCD_RES_SEND_ERR; r->err_code = OCW_ERR_INVALID_MESSAGE; return r;
    }
    /* A search channel takes no message: it is a lens (SEARCH-CHANNELS.md). */
    if (ocd_dbw_search_channel(db, j->channel_id, NULL, 0, NULL, NULL) && ocd_dbw_is_member(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_SEND_ERR; r->err_code = OCW_ERR_SEARCH_CHANNEL; return r;
    }
    /* Where only managers and admins post (its post_policy), nobody else does.
     * Before the access check, which joins a public channel's poster. */
    if (!j->widget && !ocd_dbw_may_post(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_SEND_ERR; r->err_code = OCW_ERR_POSTING_RESTRICTED; return r;
    }
    int acc = j->widget ? ocd_dbw_widget_access(db, j, 0) : ocd_dbw_channel_post_access(db, j->channel_id, j->user_id);
    if (acc == CH_UNKNOWN) { r->type = OCD_RES_SEND_ERR; r->err_code = OCW_ERR_UNKNOWN_CHANNEL; return r; }
    if (acc == CH_DENIED)  { r->type = OCD_RES_SEND_ERR; r->err_code = OCW_ERR_NOT_A_MEMBER;   return r; }
    if (acc == CH_ARCHIVED){ r->type = OCD_RES_SEND_ERR; r->err_code = OCW_ERR_CHANNEL_ARCHIVED; return r; }
    if (ocd_dbw_workspace_dm(db, j->channel_id)) { r->type = OCD_RES_SEND_ERR; r->err_code = OCW_ERR_WORKSPACE_SENDER; return r; }
    if (!ocd_dbw_external_may(db, j->channel_id, j->user_id)) { r->type = OCD_RES_SEND_ERR; r->err_code = OCW_ERR_SEND_RATE_LIMITED; return r; }
    /* An encrypted DM carries text only: no files, no forwards (PRIVATE-DM.md). */
    r->ch_e2e = (uint8_t)ocd_dbw_channel_is_e2e(db, j->channel_id);
    if (r->ch_e2e && (j->n_attach || j->src_message || j->n_poll_opts)) { r->type = OCD_RES_SEND_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r; }
    /* An AI client never posts into an encrypted DM: it would be plain text there. */
    if (r->ch_e2e && j->via && j->via[0]) { r->type = OCD_RES_SEND_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r; }

    uint64_t ts = dbw_now_ms();
    /* A poll (REQ-225): its options are checked here, where it is stored. */
    if (j->n_poll_opts && !poll_valid(j, ts)) { r->type = OCD_RES_SEND_ERR; r->err_code = OCW_ERR_INVALID_POLL; return r; }
    /* A "/todo" body makes a to-do list, checked here against its limits. An
     * encrypted DM's body is not the daemon's to read, and a poll is a poll. */
    oct_todo_parsed tp;
    int is_todo = 0;
    if (!r->ch_e2e && !j->n_poll_opts) {
        uint16_t te = todo_check(j->body, j->body_len, &tp, &is_todo);
        if (te) { r->type = OCD_RES_SEND_ERR; r->err_code = te; return r; }
    }
    sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);

    sqlite3_prepare_v2(db,
        "INSERT INTO messages(channel_id, author_id, body, created_at_ms, via) "
        "VALUES(?, ?, ?, ?, ?);", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
    sqlite3_bind_blob(st, 3, j->body, (int)j->body_len, SQLITE_STATIC);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)ts);
    sqlite3_bind_text(st, 5, j->via ? j->via : "", -1, SQLITE_STATIC);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        r->type = OCD_RES_SEND_ERR; r->err_code = OCW_ERR_INTERNAL;
        return r;
    }
    uint64_t mid = (uint64_t)sqlite3_last_insert_rowid(db);
    store_face(db, mid, j);
    /* Collected during resolution and carried back so the sender can be told
     * (REQ-287); the message itself is stored either way. */
    r->unres.channel_id = j->channel_id;
    r->unres.message_id = mid;
    ocd_dbw_store_mentions(db, mid, j->channel_id, j->body, j->body_len, ts, &r->unres, &r->unres_total);
    store_keyword_hits(db, mid, j->channel_id, j->user_id, j->body, j->body_len, ts);
    fill_unresolved_context(db, j->channel_id, &r->unres);

    sqlite3_prepare_v2(db,
        "INSERT INTO sent_messages(channel_id, idempotency_token, message_id, created_at_ms) "
        "VALUES(?, ?, ?, ?);", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->channel_id);
    sqlite3_bind_blob(st, 2, j->idem, OCD_IDEM_LEN, SQLITE_STATIC);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)mid);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)ts);
    sqlite3_step(st);
    sqlite3_finalize(st);

    /* Link any referenced attachments atomically with the message (REQ-140), then
     * load their metadata for the broadcast so every member sees them inline. */
    if (j->n_attach) {
        link_attachments(db, mid, j->channel_id, j->user_id, j->attach_ids, j->n_attach);
        ocd_dbw_load_message_attachments(db, mid, r->attach, &r->n_attach);
    }

    /* What this message forwards, if anything (REQ-057). */
    store_forward(db, mid, j);
    ocd_dbw_store_action(db, mid);   /* REQ-058 */
    if (j->n_poll_opts) store_poll(db, mid, j->channel_id, j, ts);   /* REQ-225 */
    if (is_todo) store_todo(db, mid, j->channel_id, j->user_id, j->body, &tp, ts);

    /* The draft this message came from is gone (REQ-223, ARCH-101), in the same
     * transaction as the send. Server-side rather than a client courtesy: a
     * client that dies between the send and its own cleanup would otherwise
     * leave the sent text sitting in the composer of every other device. */
    drop_draft(db, j->user_id, j->channel_id, 0);
    if (j->blocks) ocd_dbw_set_message_blocks(db, mid, j->blocks);   /* an app's Block Kit (APPS.md §7) */
    owh_message(db, mid, OWH_MSG_NEW);   /* queued with the message it carries */
    r->email_owed = (uint32_t)ocd_dbw_external_send(db, j->channel_id, j->user_id, j->body, j->body_len);   /* REQ-414 */
    if (j->widget) ocd_dbw_widget_rooted(db, j->widget, j->channel_id, mid, ts);   /* a visitor's chat begins */

    ocd_dbw_sum_purge_msg(db, mid);
    ocd_dbw_reopen_closed(db, j->channel_id);   /* a message: open again for whoever closed it */
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    ocd_dbw_search_hits(db, r, mid, j->channel_id);   /* the search channels it lands in, live */

    r->type = OCD_RES_SEND_OK;
    r->message_id = mid;
    r->server_time = ts;
    /* The name for the live BROADCAST: the one an app posted under, else the author's. */
    r->author_name = j->author_name ? strdup(j->author_name) : lookup_display_name(db, j->user_id);
    if (j->author_icon) r->author_icon = strdup(j->author_icon);
    if (j->via && j->via[0]) r->via = strdup(j->via);
    if (j->blocks) r->blocks = strdup(j->blocks);
    /* Read the reference back rather than echoing what was asked for: what the
     * channel is told is what actually landed in the table, or nothing. */
    ocd_dbw_append_forward(db, r, mid, j->channel_id);
    /* Always, action or not: the client pairs a live message with the ACTION
     * that follows it, so a toast or a preview never sees one without the
     * other (REQ-058, ARCH-115). */
    ocd_dbw_append_action(db, r, mid, j->channel_id, 1);
    /* The poll, read back as the forward is, for the frame after the ACTION. */
    if (j->n_poll_opts) ocd_dbw_append_poll(db, r, mid, j->channel_id, 0);
    if (is_todo) ocd_dbw_append_todo(db, r, mid);   /* and the list, after it */
    if (j->body_len) { r->body = malloc(j->body_len); if (r->body) { memcpy(r->body, j->body, j->body_len); r->body_len = j->body_len; } }
    r->broadcast_stored = ocd_dbw_broadcast_stored(db, mid);
    ocd_dbw_load_members(db, j->channel_id, r);
    withhold_from_blockers(db, j->channel_id, j->user_id, mid, r);   /* in a DM, not to whoever blocks the author */
    return r;
}

/* Look up a message's author and tombstone state within a channel. Returns 1 if
 * the (channel_id, message_id) row exists, filling *author and *deleted (1 if
 * already tombstoned); 0 if there is no such message. */
int ocd_dbw_message_lookup(sqlite3 *db, uint64_t channel_id, uint64_t message_id,
                          uint64_t *author, int *deleted) {
    sqlite3_stmt *st = NULL;
    int found = 0;
    sqlite3_prepare_v2(db,
        "SELECT author_id, deleted_at_ms FROM messages WHERE id=? AND channel_id=?;",
        -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)message_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)channel_id);
    if (sqlite3_step(st) == SQLITE_ROW) {
        *author  = (uint64_t)sqlite3_column_int64(st, 0);
        *deleted = sqlite3_column_type(st, 1) != SQLITE_NULL;
        found = 1;
    }
    sqlite3_finalize(st);
    return found;
}

/* Whether an author's own edit (`edit` set) or delete of message `mid` is still
 * open under the workspace's window (OPENCHIME_EDIT_WINDOW / _DELETE_WINDOW):
 * always unless set, never under `never`, else for that long after it was
 * sent, by the daemon's clock. A change to the setting applies to every
 * message from then on. */
static int author_window_open(sqlite3 *db, uint64_t mid, int edit) {
    const ocd_config *cfg = ocd_config_get();
    int64_t win = ocd_config_window_ms(edit ? cfg->edit_window : cfg->delete_window);
    if (win < 0) return 1;
    if (win == 0) return 0;
    sqlite3_stmt *st = NULL;
    int64_t sent = 0;
    sqlite3_prepare_v2(db, "SELECT created_at_ms FROM messages WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)mid);
    if (sqlite3_step(st) == SQLITE_ROW) sent = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return (int64_t)dbw_now_ms() - sent <= win;
}

/* Edit one's own message (REQ-051): only the author may edit, the body is
 * replaced and edited_at_ms is stamped while the original id/created_at/position
 * are kept. A tombstoned message is no longer editable. */
ocd_dbres *ocd_dbw_process_edit(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;
    r->message_id = j->message_id;

    uint64_t author = 0; int deleted = 0;
    if (!ocd_dbw_message_lookup(db, j->channel_id, j->message_id, &author, &deleted) || deleted) {
        r->type = OCD_RES_EDIT_ERR; r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r;
    }
    {   /* A to-do list's message is not edited: its title is renamed and its
         * tasks added, and the body that made them stays as it was written. */
        sqlite3_stmt *tq = NULL;
        int is_todo = 0;
        if (sqlite3_prepare_v2(db, "SELECT 1 FROM todo_lists WHERE message_id=?1;", -1, &tq, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(tq, 1, (sqlite3_int64)j->message_id);
            is_todo = sqlite3_step(tq) == SQLITE_ROW;
            sqlite3_finalize(tq);
        }
        if (is_todo) { r->type = OCD_RES_EDIT_ERR; r->err_code = OCW_ERR_TODO_NO_EDIT; return r; }
    }
    if (body_blank(db, j)) {   /* an edit to nothing would blank the message: delete is for that */
        r->type = OCD_RES_EDIT_ERR; r->err_code = OCW_ERR_INVALID_MESSAGE; return r;
    }
    if (author != j->user_id) {   /* no moderator edit — author only (REQ-032) */
        r->type = OCD_RES_EDIT_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    if (!author_window_open(db, j->message_id, 1)) {
        r->type = OCD_RES_EDIT_ERR; r->err_code = OCW_ERR_EDIT_WINDOW_CLOSED; return r;
    }
    if (ocd_dbw_channel_is_archived(db, j->channel_id) || e2e_closed(db, j->channel_id)) {
        r->type = OCD_RES_EDIT_ERR; r->err_code = OCW_ERR_CHANNEL_ARCHIVED; return r;
    }

    uint64_t ts = dbw_now_ms();
    sqlite3_stmt *st = NULL;
    /* One transaction: the body and the action it may make (REQ-058) change
     * together or not at all, and the body replaced is kept (REQ-051). */
    sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);
    ocd_dbw_hold_original(db, j->message_id, "edit", j->user_id, ts);     /* a legal hold's copy (REQ-252) */
    sqlite3_prepare_v2(db,
        "INSERT INTO message_versions(message_id, body, replaced_at_ms) "
        "SELECT id, body, ?2 FROM messages WHERE id=?1;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)ts);
    int vrc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (vrc != SQLITE_DONE) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        r->type = OCD_RES_EDIT_ERR; r->err_code = OCW_ERR_INTERNAL; return r;
    }
    sqlite3_prepare_v2(db,
        "UPDATE messages SET body=?, edited_at_ms=? WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_blob(st, 1, j->body, (int)j->body_len, SQLITE_STATIC);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)ts);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)j->message_id);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        r->type = OCD_RES_EDIT_ERR; r->err_code = OCW_ERR_INTERNAL; return r;
    }

    /* Any stored unfurls describe the OLD body. Drop them all; the net thread
     * re-extracts from the new body and re-fetches, and the store step
     * re-validates presence — so a URL that survived the edit gets its preview
     * back within seconds, and one that left cannot be replayed (ARCH-105). */
    sqlite3_prepare_v2(db, "DELETE FROM unfurls WHERE message_id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
    sqlite3_step(st);
    sqlite3_finalize(st);
    /* An edit can make an action or unmake one (REQ-058). */
    ocd_dbw_store_action(db, j->message_id);
    if (j->blocks_set) ocd_dbw_set_message_blocks(db, j->message_id, j->blocks);
    owh_message(db, j->message_id, OWH_MSG_CHANGED);
    ocd_dbw_sum_purge_msg(db, j->message_id);
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);

    r->ch_e2e = (uint8_t)ocd_dbw_channel_is_e2e(db, j->channel_id);
    r->type = OCD_RES_EDIT_OK;
    r->author_id = author;
    r->server_time = ts;   /* edited_at_ms */
    if (j->blocks_set) { r->blocks_set = 1; r->blocks = j->blocks ? strdup(j->blocks) : NULL; }
    ocd_dbw_append_action(db, r, j->message_id, j->channel_id, 1);
    if (j->body_len) { r->body = malloc(j->body_len); if (r->body) { memcpy(r->body, j->body, j->body_len); r->body_len = j->body_len; } }
    ocd_dbw_load_members(db, j->channel_id, r);
    drop_withheld(db, j->message_id, r);           /* not to whoever it was withheld from */
    return r;
}

/* Store a completed link unfurl (REQ-222, ARCH-105) and hand the net thread
 * its fan-out. Submitted by the unfurl worker (conn_id 0), never by a client
 * frame. The message is re-validated here: it may have been tombstoned — or
 * edited so the URL is gone — while the fetch was in flight, and a preview for
 * text that no longer exists must be neither stored nor announced. The silent
 * outcome is OCD_RES_OK, which the net thread ignores. Write. */
ocd_dbres *ocd_dbw_process_unfurl_store(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = 0;
    r->type = OCD_RES_OK;
    if (!j->unf_url || !j->unf_title) return r;

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT channel_id, deleted_at_ms IS NOT NULL, body "
            "FROM messages WHERE id=?1;", -1, &st, NULL) != SQLITE_OK)
        return r;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
    int present = 0;
    if (sqlite3_step(st) == SQLITE_ROW &&
        (uint64_t)sqlite3_column_int64(st, 0) == j->channel_id &&
        sqlite3_column_int(st, 1) == 0) {
        const char *body = (const char *)sqlite3_column_blob(st, 2);
        size_t body_len  = (size_t)sqlite3_column_bytes(st, 2);
        oct_url_span sp[OCD_UNFURL_MAX_URLS];
        /* Nor one an edit has since put in a spoiler, with its fetch in flight
         * (MARKDOWN.md §1d). */
        size_t nn = body ? oct_rt_visible_urls(body, body_len, sp, OCD_UNFURL_MAX_URLS) : 0;
        size_t ul = strlen(j->unf_url);
        for (size_t i = 0; i < nn; i++)
            if (sp[i].len == ul && memcmp(body + sp[i].start, j->unf_url, ul) == 0)
                { present = 1; break; }
    }
    sqlite3_finalize(st);
    if (!present) return r;

    uint64_t ts = dbw_now_ms();
    sqlite3_prepare_v2(db,
        "INSERT OR REPLACE INTO unfurls(message_id, channel_id, url, title, descr, created_at_ms) "
        "VALUES(?, ?, ?, ?, ?, ?);", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
    sqlite3_bind_text(st, 3, j->unf_url, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 4, j->unf_title, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 5, j->unf_descr ? j->unf_descr : "", -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)ts);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) return r;

    r->type = OCD_RES_UNFURL_STORED;
    r->message_id = j->message_id;
    r->channel_id = j->channel_id;
    r->unf_url   = strdup(j->unf_url);
    r->unf_title = strdup(j->unf_title);
    r->unf_descr = strdup(j->unf_descr ? j->unf_descr : "");
    ocd_dbw_load_members(db, j->channel_id, r);
    drop_withheld(db, j->message_id, r);           /* not to whoever it was withheld from */
    return r;
}

/* A deleted message's earlier versions (REQ-051) go once nothing can bring it
 * back: its hold purged, or none kept. `message_id` 0: every such message. */
static void versions_drop(sqlite3 *db, uint64_t message_id) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "DELETE FROM message_versions WHERE (?1 = 0 OR message_id = ?1) "
            "AND NOT EXISTS(SELECT 1 FROM deleted_holds h WHERE h.message_id = message_versions.message_id) "
            "AND EXISTS(SELECT 1 FROM messages m WHERE m.id = message_versions.message_id "
            "           AND m.deleted_at_ms IS NOT NULL);", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)message_id);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
}

/* Holds past the window go: what a delete gave up is kept no longer than it can
 * be asked back. */
static void holds_purge(sqlite3 *db, uint64_t now, uint64_t window) {
    uint64_t cut = now > window ? now - window : 0;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "DELETE FROM deleted_hold_reactions WHERE message_id IN "
                           "(SELECT message_id FROM deleted_holds WHERE deleted_at_ms < ?1);", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)cut); sqlite3_step(st); sqlite3_finalize(st);
    sqlite3_prepare_v2(db, "DELETE FROM deleted_holds WHERE deleted_at_ms < ?1;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)cut); sqlite3_step(st); sqlite3_finalize(st);
    versions_drop(db, 0);
}

/* Keep what a delete is about to give up, so it can be taken back: the body,
 * the files' ids, the reactions. */
static void hold_deleted(sqlite3 *db, uint64_t message_id, uint64_t by, uint64_t at) {
    sqlite3_stmt *st = NULL;
    {   /* An encrypted DM's message is not kept for an undo: its key is gone. */
        uint64_t cid = 0;
        if (sqlite3_prepare_v2(db, "SELECT channel_id FROM messages WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)message_id);
            if (sqlite3_step(st) == SQLITE_ROW) cid = (uint64_t)sqlite3_column_int64(st, 0);
        }
        sqlite3_finalize(st);
        st = NULL;
        if (cid && ocd_dbw_channel_is_e2e(db, cid)) return;
    }
    char ids[OCW_MAX_ATTACH * 21 + 1] = "";
    size_t n = 0;
    sqlite3_prepare_v2(db, "SELECT id FROM attachments WHERE message_id=? ORDER BY id;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)message_id);
    while (sqlite3_step(st) == SQLITE_ROW && n + 22 < sizeof ids)
        n += (size_t)snprintf(ids + n, sizeof ids - n, "%s%lld", n ? "," : "", (long long)sqlite3_column_int64(st, 0));
    sqlite3_finalize(st);
    sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO deleted_holds(message_id, body, deleted_by, deleted_at_ms, attach_ids) "
                           "SELECT id, body, ?2, ?3, ?4 FROM messages WHERE id=?1;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)message_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)by);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)at);
    sqlite3_bind_text(st, 4, ids, -1, SQLITE_STATIC);
    sqlite3_step(st); sqlite3_finalize(st);
    sqlite3_prepare_v2(db, "DELETE FROM deleted_hold_reactions WHERE message_id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)message_id); sqlite3_step(st); sqlite3_finalize(st);
    sqlite3_prepare_v2(db, "INSERT INTO deleted_hold_reactions(message_id, user_id, emoji, created_at_ms) "
                           "SELECT message_id, user_id, emoji, created_at_ms FROM reactions WHERE message_id=?;",
                       -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)message_id); sqlite3_step(st); sqlite3_finalize(st);
}

/* Take a delete back (REQ-052): only the person who made it, only while it is
 * held, and only into a channel they still belong to. The body, its files --
 * those the storage sweep has not reclaimed -- and its reactions come back; a
 * pin and link previews do not (a pin is a deliberate act of its own, previews
 * are drawn again). Audited when it undoes a moderator's delete, as that delete
 * was. Write. */
ocd_dbres *ocd_dbw_process_restore(ocd_dbwriter *w, const ocd_job *j) {
    sqlite3 *db = w->db;
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;
    r->message_id = j->message_id;
    uint64_t now = dbw_now_ms();
    holds_purge(db, now, w->restore_window_ms);
    uint64_t author = 0; int deleted = 0;
    sqlite3_stmt *st = NULL;
    char *body = NULL, ids[OCW_MAX_ATTACH * 21 + 1] = "";
    uint64_t by = 0;
    int held = 0;
    if (ocd_dbw_message_lookup(db, j->channel_id, j->message_id, &author, &deleted) && deleted) {
        sqlite3_prepare_v2(db, "SELECT body, deleted_by, attach_ids FROM deleted_holds WHERE message_id=?;",
                           -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const char *b = (const char *)sqlite3_column_text(st, 0), *a = (const char *)sqlite3_column_text(st, 2);
            body = strdup(b ? b : "");
            by = (uint64_t)sqlite3_column_int64(st, 1);
            snprintf(ids, sizeof ids, "%s", a ? a : "");
            held = 1;
        }
        sqlite3_finalize(st);
    }
    if (!held || !body) {
        free(body);
        r->type = OCD_RES_RESTORE_ERR; r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r;   /* gone for good */
    }
    if (by != j->user_id || !ocd_dbw_is_member(db, j->channel_id, j->user_id)) {
        free(body);
        r->type = OCD_RES_RESTORE_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    sqlite3_prepare_v2(db, "UPDATE messages SET body=?, deleted_at_ms=NULL, deleted_by=NULL WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_text(st, 1, body, -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->message_id);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) { free(body); r->type = OCD_RES_RESTORE_ERR; r->err_code = OCW_ERR_INTERNAL; return r; }
    ocd_dbw_sum_purge_msg(db, j->message_id);
    for (char *p = ids; *p; ) {
        long long aid = strtoll(p, &p, 10);
        if (aid > 0) {
            sqlite3_prepare_v2(db, "UPDATE attachments SET message_id=?1, detached_at_ms=0, detached_by=0 "
                                   "WHERE id=?2 AND message_id IS NULL AND reclaimed_at_ms = 0;", -1, &st, NULL);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)aid);
            sqlite3_step(st); sqlite3_finalize(st);
        }
        while (*p == ',') p++;
    }
    sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO reactions(message_id, user_id, emoji, created_at_ms) "
                           "SELECT message_id, user_id, emoji, created_at_ms FROM deleted_hold_reactions "
                           "WHERE message_id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id); sqlite3_step(st); sqlite3_finalize(st);
    sqlite3_prepare_v2(db, "DELETE FROM deleted_hold_reactions WHERE message_id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id); sqlite3_step(st); sqlite3_finalize(st);
    sqlite3_prepare_v2(db, "DELETE FROM deleted_holds WHERE message_id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id); sqlite3_step(st); sqlite3_finalize(st);
    /* The action comes back with the body that made it (REQ-058). */
    ocd_dbw_store_action(db, j->message_id);
    if (author != j->user_id)
        ocd_dbw_audit_actor_in(db, OCD_AUDIT_MODERATION, "message.restore", j->user_id, j->channel_id,
                       j->message_id, NULL, 1, "moderator delete undone");
    r->type = OCD_RES_RESTORE_OK;
    r->author_id = author;
    r->body = (uint8_t *)body;
    r->body_len = strlen(body);
    r->broadcast_stored = ocd_dbw_broadcast_stored(db, j->message_id);
    sqlite3_prepare_v2(db, "SELECT created_at_ms FROM messages WHERE id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
    if (sqlite3_step(st) == SQLITE_ROW) r->server_time = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    ocd_dbw_load_message_attachments(db, j->message_id, r->attach, &r->n_attach);
    ocd_dbw_append_action(db, r, j->message_id, j->channel_id, 1);
    ocd_dbw_append_todo(db, r, j->message_id);   /* its list, as it stood when deleted */
    ocd_dbw_load_members(db, j->channel_id, r);
    drop_withheld(db, j->message_id, r);           /* not to whoever it was withheld from */
    return r;
}

/* Delete a message as a tombstone (REQ-052): the author may delete their own,
 * and an admin/owner who belongs to the channel may delete any (moderation,
 * REQ-032). The body is nulled while id/author/timestamps survive; deleted_by
 * records who removed it, distinguishing a self- from a moderator-delete. */
ocd_dbres *ocd_dbw_process_delete(ocd_dbwriter *w, const ocd_job *j) {
    sqlite3 *db = w->db;
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;
    r->message_id = j->message_id;

    uint64_t author = 0; int deleted = 0;
    if (!ocd_dbw_message_lookup(db, j->channel_id, j->message_id, &author, &deleted) || deleted) {
        r->type = OCD_RES_DELETE_ERR; r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r;
    }
    /* The actor must belong to the channel in every case (REQ-031/032). */
    if (!ocd_dbw_is_member(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_DELETE_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    if (author != j->user_id && !ocd_role_can_moderate(ocd_dbw_get_role(db, j->user_id))) {
        r->type = OCD_RES_DELETE_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    /* The window is an author's, for their own message: a moderator removing
     * someone else's is never limited (REQ-032). */
    if (author == j->user_id && !author_window_open(db, j->message_id, 0)) {
        r->type = OCD_RES_DELETE_ERR; r->err_code = OCW_ERR_EDIT_WINDOW_CLOSED; return r;
    }
    if (e2e_closed(db, j->channel_id)) { r->type = OCD_RES_DELETE_ERR; r->err_code = OCW_ERR_CHANNEL_ARCHIVED; return r; }

    uint64_t ts = dbw_now_ms();
    holds_purge(db, ts, w->restore_window_ms);
    hold_deleted(db, j->message_id, j->user_id, ts);   /* before anything below gives it up */
    ocd_dbw_hold_original(db, j->message_id, "delete", j->user_id, ts);   /* a legal hold's copy (REQ-252) */
    sqlite3_stmt *st = NULL;
    int own = ocd_dbw_owh_txn_begin(db);   /* the tombstone and its webhooks' event together */
    sqlite3_prepare_v2(db,
        "UPDATE messages SET body=NULL, deleted_at_ms=?, deleted_by=? WHERE id=?;",
        -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)ts);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)j->message_id);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) {
        if (own) sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        r->type = OCD_RES_DELETE_ERR; r->err_code = OCW_ERR_INTERNAL; return r;
    }
    ocd_dbw_sum_purge_msg(db, j->message_id);
    versions_drop(db, j->message_id);   /* kept only while the hold is */
    /* Detach the attachments (REQ-052). The row is not deleted and the blob is
     * not deleted here: setting message_id NULL makes them *orphans*, which is
     * exactly the state the storage-maintenance orphan sweep already collects
     * (ARCH-78) — so the bytes are reclaimed by a path that is already written
     * and tested, on its own schedule, off the writer thread. What matters for
     * correctness is that they leave the message immediately: a tombstone that
     * still lists a file is offering something it no longer has. A snippet's
     * words leave the search index with it (REQ-226). */
    sqlite3_prepare_v2(db, "DELETE FROM snippets_fts WHERE rowid IN "
                           "(SELECT id FROM attachments WHERE message_id=?);", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id); sqlite3_step(st); sqlite3_finalize(st);
    /* Stamped, so they are kept to be restored (OPENCHIME_FILE_RECOVERY_DAYS). */
    sqlite3_prepare_v2(db, "UPDATE attachments SET message_id=NULL, detached_at_ms=?2, detached_by=?3 WHERE message_id=?1;",
                       -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)ts);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)j->user_id);
    sqlite3_step(st); sqlite3_finalize(st);

    /* A tombstone has nothing to pin to either (REQ-052/230). Dropped before the
     * reactions so the order matches the table dependencies. */
    sqlite3_prepare_v2(db, "DELETE FROM pins WHERE message_id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id); sqlite3_step(st); sqlite3_finalize(st);

    /* Nor anything to be reminded of (REQ-283): the reminders go now, so a
     * restore does not bring one back to fire late. The saved rows stay hidden
     * behind the tombstone, as they always have, for a restore to show again. */
    sqlite3_prepare_v2(db, "UPDATE saved_items SET remind_at_ms=NULL, reminded_at_ms=NULL WHERE message_id=?;",
                       -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id); sqlite3_step(st); sqlite3_finalize(st);

    /* A tombstone has no links to preview either (REQ-052/222). */
    sqlite3_prepare_v2(db, "DELETE FROM unfurls WHERE message_id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id); sqlite3_step(st); sqlite3_finalize(st);

    /* Nor a body to be an action (REQ-058); a restore re-derives it. */
    ocd_dbw_store_action(db, j->message_id);

    /* A tombstone has no body to react to; drop its reactions (REQ-052/070). */
    sqlite3_prepare_v2(db, "DELETE FROM reactions WHERE message_id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
    sqlite3_step(st);
    sqlite3_finalize(st);
    /* Nor a question to vote on: the poll goes with it (REQ-225). A restore
     * brings back the question as a message, not the poll -- as with pins. */
    drop_poll(db, j->message_id);
    owh_message(db, j->message_id, OWH_MSG_DELETED);
    ocd_dbw_owh_txn_end(db, own);

    /* Only a MODERATOR delete is auditable governance; a user removing their
     * own message is ordinary use and would drown the log (REQ-032 already
     * distinguishes the two via deleted_by). */
    if (author != j->user_id)
        ocd_dbw_audit_actor_in(db, OCD_AUDIT_MODERATION, "message.delete", j->user_id, j->channel_id,
                       j->message_id, NULL, 1, "moderator delete");

    r->type = OCD_RES_DELETE_OK;
    r->author_id = author;
    r->user_id = j->user_id;   /* deleted_by */
    r->server_time = ts;       /* deleted_at_ms */
    /* A reply's thread names its repliers afresh, without this one if it was
     * their only reply (REQ-060): the net thread sends the parent's THREAD_META. */
    {
        sqlite3_stmt *pq = NULL;
        if (sqlite3_prepare_v2(db, "SELECT COALESCE(parent_id,0) FROM messages WHERE id=?1;",
                               -1, &pq, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(pq, 1, (sqlite3_int64)j->message_id);
            if (sqlite3_step(pq) == SQLITE_ROW) r->parent_id = (uint64_t)sqlite3_column_int64(pq, 0);
            sqlite3_finalize(pq);
        }
        if (r->parent_id) {
            thread_stats(db, r->parent_id, &r->reply_count, &r->thread_last_reply_at);
            r->n_repliers = ocd_dbw_thread_repliers(db, r->parent_id, r->repliers);
        }
    }
    ocd_dbw_load_members(db, j->channel_id, r);
    drop_withheld(db, j->message_id, r);           /* not to whoever it was withheld from */
    return r;
}

/*
 * Anyone who can read the message adds a task or marks one; only its author
 * renames the list. Nothing changes in an archived channel. Each answers the
 * whole list to the conversation, so every reader converges on the daemon's
 * state, whatever order changes arrive in. */

/* The checks every change makes: the message stands in the channel named, has
 * a list, and the asker may read it there, which is not archived. 0 when it
 * may go ahead, filling *list_author; else the error. */
static uint16_t todo_target(sqlite3 *db, const ocd_job *j, uint64_t *list_author, uint16_t *count) {
    uint64_t author = 0; int deleted = 0;
    if (!ocd_dbw_message_lookup(db, j->channel_id, j->message_id, &author, &deleted) || deleted)
        return OCW_ERR_UNKNOWN_MESSAGE;
    if (!ocd_dbw_channel_read_access(db, j->channel_id, j->user_id)) return OCW_ERR_UNKNOWN_MESSAGE;
    sqlite3_stmt *st = NULL;
    int found = 0;
    if (sqlite3_prepare_v2(db,
            "SELECT author_id, (SELECT COUNT(*) FROM todo_tasks k WHERE k.message_id=t.message_id) "
            "  FROM todo_lists t WHERE message_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            *list_author = (uint64_t)sqlite3_column_int64(st, 0);
            *count = (uint16_t)sqlite3_column_int(st, 1);
            found = 1;
        }
        sqlite3_finalize(st);
    }
    if (!found) return OCW_ERR_UNKNOWN_MESSAGE;
    if (ocd_dbw_channel_is_archived(db, j->channel_id) || e2e_closed(db, j->channel_id)) return OCW_ERR_CHANNEL_ARCHIVED;
    return 0;
}

/* A string as a list keeps it: spaces and tabs off both ends. */
static size_t todo_trimmed(const char *s, size_t *start) {
    size_t a = 0, b = s ? strlen(s) : 0;
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) a++;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) b--;
    *start = a;
    return b - a;
}

ocd_dbres *ocd_dbw_process_todo(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;
    r->message_id = j->message_id;
    r->type = OCD_RES_TODO_ERR;
    uint64_t list_author = 0;
    uint16_t count = 0;
    uint16_t err = todo_target(db, j, &list_author, &count);
    if (err) { r->err_code = err; return r; }
    sqlite3_stmt *st = NULL;
    int ok = 0;
    if (j->type == OCD_JOB_TODO_ADD) {
        size_t na, da, nl = todo_trimmed(j->todo_name, &na), dl = todo_trimmed(j->todo_desc, &da);
        if (nl == 0 || nl > OCW_TODO_NAME_MAX || dl > OCW_TODO_DESC_MAX) { r->err_code = OCW_ERR_TODO_INVALID; return r; }
        if (count >= OCW_TODO_MAX_TASKS) { r->err_code = OCW_ERR_TODO_FULL; return r; }
        int dup = 0;
        if (sqlite3_prepare_v2(db, "SELECT 1 FROM todo_tasks WHERE message_id=?1 AND name=?2;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
            sqlite3_bind_text (st, 2, j->todo_name + na, (int)nl, SQLITE_STATIC);
            dup = sqlite3_step(st) == SQLITE_ROW;
            sqlite3_finalize(st);
        }
        if (dup) { r->err_code = OCW_ERR_TODO_DUPLICATE; return r; }
        if (sqlite3_prepare_v2(db,
                "INSERT INTO todo_tasks(message_id, idx, name, description) "
                "VALUES(?1, (SELECT COUNT(*) FROM todo_tasks WHERE message_id=?1), ?2, ?3);",
                -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
            sqlite3_bind_text (st, 2, j->todo_name + na, (int)nl, SQLITE_STATIC);
            sqlite3_bind_text (st, 3, j->todo_desc ? j->todo_desc + da : "", (int)dl, SQLITE_STATIC);
            ok = sqlite3_step(st) == SQLITE_DONE;
            sqlite3_finalize(st);
        }
    } else if (j->type == OCD_JOB_TODO_MARK) {
        if (j->todo_task >= count) { r->err_code = OCW_ERR_TODO_INVALID; return r; }
        /* The state wanted, not a toggle: already there, nothing changes --
         * not even who marked it -- so concurrent marks agree. */
        if (sqlite3_prepare_v2(db,
                "UPDATE todo_tasks SET done=?3, done_by=CASE WHEN ?3 THEN ?4 END, "
                "  done_at_ms=CASE WHEN ?3 THEN ?5 END "
                " WHERE message_id=?1 AND idx=?2 AND done<>?3;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
            sqlite3_bind_int  (st, 2, j->todo_task);
            sqlite3_bind_int  (st, 3, j->todo_done ? 1 : 0);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)j->user_id);
            sqlite3_bind_int64(st, 5, (sqlite3_int64)dbw_now_ms());
            ok = sqlite3_step(st) == SQLITE_DONE;
            sqlite3_finalize(st);
        }
    } else {   /* OCD_JOB_TODO_RENAME */
        if (list_author != j->user_id) { r->err_code = OCW_ERR_FORBIDDEN; return r; }
        size_t ta, tl = todo_trimmed(j->todo_name, &ta);
        if (tl == 0 || tl > OCW_TODO_TITLE_MAX) { r->err_code = OCW_ERR_TODO_INVALID; return r; }
        if (sqlite3_prepare_v2(db, "UPDATE todo_lists SET title=?2 WHERE message_id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
            sqlite3_bind_text (st, 2, j->todo_name + ta, (int)tl, SQLITE_STATIC);
            ok = sqlite3_step(st) == SQLITE_DONE;
            sqlite3_finalize(st);
        }
    }
    if (!ok) { r->err_code = OCW_ERR_INTERNAL; return r; }
    r->type = OCD_RES_TODO;
    r->user_id = j->user_id;
    ocd_dbw_append_todo(db, r, j->message_id);
    ocd_dbw_load_members(db, j->channel_id, r);
    drop_withheld(db, j->message_id, r);           /* not to whoever it was withheld from */
    return r;
}

/* One cursor's fan-out, exactly as ocd_dbw_process_client_ack builds it: who to tell,
 * and what everybody else's cursor is. Split out so the bulk sweep below and
 * the single ack cannot drift into describing the same event two ways. */
ocd_dbres *ocd_dbw_read_cursor_result(sqlite3 *db, uint64_t conn_id, uint64_t user_id,
                                    uint64_t channel_id, uint64_t message_id) {
    sqlite3_stmt *st = NULL;
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = OCD_RES_READ_CURSOR;
    r->conn_id = conn_id;
    r->channel_id = channel_id;
    r->user_id = user_id;
    r->message_id = message_id;
    ocd_dbw_load_members(db, channel_id, r);
    /* Read receipts (REQ-090): with the workspace's off, nobody's position
     * goes anywhere; with this reader's own off, theirs does not, and they
     * still see the others'. */
    int ws_on = ocd_config_get()->read_receipts == 0;
    r->rc_share = 0;
    if (ws_on) {
        sqlite3_prepare_v2(db, "SELECT share_receipts FROM users WHERE id=?1;", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)user_id);
        r->rc_share = sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) == 1;
        sqlite3_finalize(st);
    }
    if (!ws_on) return r;

    size_t cap = 8, n = 0;
    r->rcur = malloc(cap * sizeof *r->rcur);
    /* The others who share, and only a read made since they did: one from
     * before (receipts_since_ms) is never shown. */
    sqlite3_prepare_v2(db,
        "SELECT dc.user_id, dc.message_id FROM delivery_cursors dc JOIN users u ON u.id = dc.user_id "
        " WHERE dc.channel_id=? AND dc.user_id<>? AND u.share_receipts = 1 "
        "   AND u.receipts_since_ms >= 0 AND dc.updated_at_ms > u.receipts_since_ms;",
        -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)channel_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)user_id);
    while (r->rcur && sqlite3_step(st) == SQLITE_ROW) {
        if (n == cap) { cap *= 2; ocd_read_cursor_row *g = realloc(r->rcur, cap * sizeof *g); if (!g) break; r->rcur = g; }
        r->rcur[n].user_id    = (uint64_t)sqlite3_column_int64(st, 0);
        r->rcur[n].message_id = (uint64_t)sqlite3_column_int64(st, 1);
        n++;
    }
    sqlite3_finalize(st);
    r->n_rcur = n;
    return r;
}

/* Record a client's cumulative delivery cursor (REQ-090). CLIENT_ACK(N) means
 * everything <= N in the channel has been received; the stored cursor only ever
 * advances. When it does advance, answer with a READ_CURSOR result so the net
 * thread can drive seen-by: fan the acker's new cursor to the channel members and
 * backfill the acker with the other members' current cursors. A stale/duplicate
 * ack (no advance) has no reply. */
ocd_dbres *ocd_dbw_process_client_ack(sqlite3 *db, const ocd_job *j) {
    /* Was this a real advance? Only broadcast if so (avoids fan-out on replays). */
    sqlite3_stmt *st = NULL;
    uint64_t prev = 0;
    sqlite3_prepare_v2(db,
        "SELECT message_id FROM delivery_cursors WHERE user_id=? AND channel_id=?;", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
    if (sqlite3_step(st) == SQLITE_ROW) prev = (uint64_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);

    sqlite3_prepare_v2(db,
        "INSERT INTO delivery_cursors(user_id,channel_id,message_id,updated_at_ms) "
        "VALUES(?,?,?,?) ON CONFLICT(user_id,channel_id) DO UPDATE SET "
        "message_id=MAX(message_id,excluded.message_id), updated_at_ms=excluded.updated_at_ms;",
        -1, &st, NULL);
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)j->channel_id);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)j->message_id);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)dbw_now_ms());
    sqlite3_step(st);
    sqlite3_finalize(st);

    if (j->message_id <= prev) return NULL;   /* no advance: nothing to broadcast */

    return ocd_dbw_read_cursor_result(db, j->conn_id, j->user_id, j->channel_id, j->message_id);
}

/* GET_MESSAGE_VERSIONS (REQ-051): what an edited message said before, newest
 * first, to anyone who may read it -- the channel readable, the message not
 * withheld from them nor below their history floor -- and not while it is
 * deleted. Read. */
ocd_dbres *ocd_dbw_process_message_versions(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->channel_id = j->channel_id;
    r->message_id = j->message_id;
    uint64_t author = 0; int deleted = 0;
    if (!ocd_dbw_message_lookup(db, j->channel_id, j->message_id, &author, &deleted) || deleted) {
        r->type = OCD_RES_MESSAGE_VERSIONS_ERR; r->err_code = OCW_ERR_UNKNOWN_MESSAGE; return r;
    }
    int withheld = 0;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT 1 WHERE EXISTS(SELECT 1 FROM withheld_messages WHERE user_id=?1 AND message_id=?2) "
                               "OR NOT" OCD_SQL_ABOVE_FLOOR("?1", "?2") ";", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->message_id);
        withheld = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    if (withheld || !ocd_dbw_channel_read_access(db, j->channel_id, j->user_id)) {
        r->type = OCD_RES_MESSAGE_VERSIONS_ERR; r->err_code = OCW_ERR_FORBIDDEN; return r;
    }
    r->type = OCD_RES_MESSAGE_VERSIONS;
    st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT replaced_at_ms, body FROM message_versions WHERE message_id=?1 "
                               "ORDER BY id DESC LIMIT ?2;", -1, &st, NULL) != SQLITE_OK) return r;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)j->message_id);
    sqlite3_bind_int(st, 2, (int)OCW_MAX_MESSAGE_VERSIONS);
    r->mv_rows = calloc(OCW_MAX_MESSAGE_VERSIONS, sizeof *r->mv_rows);
    while (r->mv_rows && sqlite3_step(st) == SQLITE_ROW && r->n_mv_rows < OCW_MAX_MESSAGE_VERSIONS) {
        struct ocd_version_row *v = &r->mv_rows[r->n_mv_rows];
        v->replaced_at = (uint64_t)sqlite3_column_int64(st, 0);
        const void *b = sqlite3_column_blob(st, 1);
        v->len = (size_t)sqlite3_column_bytes(st, 1);
        v->body = malloc(v->len + 1);
        if (!v->body) break;
        if (v->len) memcpy(v->body, b, v->len);
        r->n_mv_rows++;
    }
    sqlite3_finalize(st);
    return r;
}

/* A message's Block Kit (APPS.md §7): replaced, or with NULL taken away. */
void ocd_dbw_set_message_blocks(sqlite3 *db, uint64_t message_id, const char *blocks) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, blocks ? "INSERT OR REPLACE INTO message_blocks(message_id, blocks) VALUES(?1, ?2);"
                                      : "DELETE FROM message_blocks WHERE message_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)message_id);
        if (blocks) sqlite3_bind_text(st, 2, blocks, -1, SQLITE_STATIC);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
}

char *ocd_dbw_message_blocks(sqlite3 *db, uint64_t message_id) {
    sqlite3_stmt *st = NULL;
    char *out = NULL;
    if (sqlite3_prepare_v2(db, "SELECT blocks FROM message_blocks WHERE message_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)message_id);
        if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_text(st, 0)) out = strdup((const char *)sqlite3_column_text(st, 0));
    }
    sqlite3_finalize(st);
    return out;
}
