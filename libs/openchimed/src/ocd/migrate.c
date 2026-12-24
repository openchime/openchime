/*
 * OpenChime schema migrations runner + embedded migration set (ARCH-27).
 * See migrate.h and docs/details/SCHEMA.md.
 */

#include "ocd/migrate.h"
#include "oct/richtext.h"   /* oct_rt_unspoiled: what the search index holds */

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* --- Embedded migrations ------------------------------------------------ */

/* 0001: foundational tables for the core messaging path (docs/details/SCHEMA.md).
 * Roles (REQ-030), reactions, threads, FTS5, presence, and attachments are
 * deferred to later migrations. */
static const char MIGRATION_0001[] =
    "CREATE TABLE users ("
    "  id            INTEGER PRIMARY KEY,"
    "  subject       TEXT NOT NULL UNIQUE,"          /* OIDC issuer|subject */
    "  email         TEXT,"
    "  display_name  TEXT,"
    "  created_at_ms INTEGER NOT NULL"
    ");"

    "CREATE TABLE channels ("
    "  id            INTEGER PRIMARY KEY,"
    "  kind          TEXT NOT NULL CHECK (kind IN ('channel','dm')),"
    "  name          TEXT,"
    "  is_public     INTEGER NOT NULL DEFAULT 0 CHECK (is_public IN (0,1)),"
    "  created_at_ms INTEGER NOT NULL"
    ");"

    "CREATE TABLE channel_members ("            /* membership storage (REQ-031) */
    "  channel_id   INTEGER NOT NULL REFERENCES channels(id),"
    "  user_id      INTEGER NOT NULL REFERENCES users(id),"
    "  joined_at_ms INTEGER NOT NULL,"
    "  PRIMARY KEY (channel_id, user_id)"
    ");"

    "CREATE TABLE messages ("
    "  id            INTEGER PRIMARY KEY AUTOINCREMENT,"  /* tenant-monotonic id (ARCH-43) */
    "  channel_id    INTEGER NOT NULL REFERENCES channels(id),"
    "  author_id     INTEGER NOT NULL REFERENCES users(id),"
    "  body          TEXT,"                              /* NULL once tombstoned (REQ-052) */
    "  created_at_ms INTEGER NOT NULL,"                  /* server send time (REQ-050) */
    "  edited_at_ms  INTEGER,"                           /* set on edit; original kept (REQ-051) */
    "  deleted_at_ms INTEGER,"                           /* tombstone time (REQ-052) */
    "  deleted_by    INTEGER REFERENCES users(id)"       /* self vs moderator delete (REQ-032) */
    ");"
    "CREATE INDEX idx_messages_channel ON messages(channel_id, id);"

    "CREATE TABLE sent_messages ("             /* idempotency map (ARCH-44) */
    "  channel_id        INTEGER NOT NULL,"
    "  idempotency_token BLOB NOT NULL,"                 /* 16-byte client token */
    "  message_id        INTEGER NOT NULL REFERENCES messages(id),"
    "  created_at_ms     INTEGER NOT NULL,"
    "  PRIMARY KEY (channel_id, idempotency_token)"
    ");";

/* 0002: authentication data model (docs/details/AUTH.md, SCHEMA.md §3, ARCH-58/59/60).
 * Adds sessions, local passwords, invites, and a role/avatar on users. */
static const char MIGRATION_0002[] =
    "ALTER TABLE users ADD COLUMN role TEXT NOT NULL DEFAULT 'member' "
    "  CHECK (role IN ('owner','admin','member'));"        /* tenant role (ARCH-60) */
    "ALTER TABLE users ADD COLUMN avatar_key TEXT;"        /* object-storage key (ARCH-17) */

    "CREATE TABLE sessions ("                              /* daemon-issued sessions (ARCH-58) */
    "  id            INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  token_hash    BLOB NOT NULL UNIQUE,"                /* SHA-256 of the 32-byte token */
    "  user_id       INTEGER NOT NULL REFERENCES users(id),"
    "  created_at_ms INTEGER NOT NULL,"
    "  expires_at_ms INTEGER NOT NULL,"                    /* daemon-set lifetime (REQ-181) */
    "  last_seen_ms  INTEGER,"
    "  device_label  TEXT"
    ");"
    "CREATE INDEX idx_sessions_user ON sessions(user_id);"

    "CREATE TABLE local_credentials ("                     /* local-mode passwords (ARCH-59) */
    "  user_id       INTEGER PRIMARY KEY REFERENCES users(id),"
    "  salt          BLOB NOT NULL,"
    "  iterations    INTEGER NOT NULL,"                    /* PBKDF2 count (raisable) */
    "  hash          BLOB NOT NULL,"                       /* derived key; never a plaintext pw */
    "  updated_at_ms INTEGER NOT NULL"
    ");"

    "CREATE TABLE invites ("                               /* local account creation (REQ-033) */
    "  token_hash     BLOB PRIMARY KEY,"                   /* SHA-256 of the invite token */
    "  created_by     INTEGER REFERENCES users(id),"
    "  role           TEXT NOT NULL DEFAULT 'member' CHECK (role IN ('owner','admin','member')),"
    "  expires_at_ms  INTEGER NOT NULL,"
    "  consumed_at_ms INTEGER"                             /* null until used; single-use */
    ");";

/* 0003: tenant member removal (REQ-033). A removed member is locked out rather
 * than deleted, so their authored messages and tombstones keep a valid author.
 * The flag is checked in every auth path (local/session/oidc). */
static const char MIGRATION_0003[] =
    "ALTER TABLE users ADD COLUMN disabled INTEGER NOT NULL DEFAULT 0 "
    "  CHECK (disabled IN (0,1));";

/* 0004: emoji reactions (REQ-070/071). The composite primary key enforces
 * "one reaction of a given emoji per user per message" — a repeat add is a
 * silent no-op (toggle off is a delete), never a stacked duplicate. */
static const char MIGRATION_0004[] =
    "CREATE TABLE reactions ("
    "  message_id    INTEGER NOT NULL REFERENCES messages(id),"
    "  user_id       INTEGER NOT NULL REFERENCES users(id),"
    "  emoji         TEXT NOT NULL,"
    "  created_at_ms INTEGER NOT NULL,"
    "  PRIMARY KEY (message_id, user_id, emoji)"
    ");"
    "CREATE INDEX idx_reactions_message ON reactions(message_id);";

/* 0005: message threads (REQ-060). `parent_id` links a reply to the top-level
 * message it threads under (NULL for a top-level message). Threads are flat: a
 * reply to a reply resolves to the same root, so parent_id always names a
 * top-level message. The default-NULL column keeps the ADD COLUMN a metadata-
 * only change (existing rows become top-level). */
static const char MIGRATION_0005[] =
    "ALTER TABLE messages ADD COLUMN parent_id INTEGER REFERENCES messages(id);"
    "CREATE INDEX idx_messages_parent ON messages(parent_id, id);";

/* 0006: full-text search over message bodies (REQ-080, ARCH-15). An external-
 * content FTS5 table indexes messages.body without duplicating it; the three
 * triggers keep it in sync (insert/tombstone/edit), and the seed indexes rows
 * that predate this migration. Requires an SQLite built with FTS5 (Alpine's
 * sqlite-libs and the vendored/system libs used here all enable it). */
static const char MIGRATION_0006[] =
    "CREATE VIRTUAL TABLE messages_fts USING fts5("
    "  body, content='messages', content_rowid='id');"

    "INSERT INTO messages_fts(rowid, body) SELECT id, body FROM messages;"

    "CREATE TRIGGER messages_fts_ai AFTER INSERT ON messages BEGIN"
    "  INSERT INTO messages_fts(rowid, body) VALUES (new.id, new.body);"
    "END;"
    "CREATE TRIGGER messages_fts_ad AFTER DELETE ON messages BEGIN"
    "  INSERT INTO messages_fts(messages_fts, rowid, body) VALUES('delete', old.id, old.body);"
    "END;"
    "CREATE TRIGGER messages_fts_au AFTER UPDATE ON messages BEGIN"
    "  INSERT INTO messages_fts(messages_fts, rowid, body) VALUES('delete', old.id, old.body);"
    "  INSERT INTO messages_fts(rowid, body) VALUES (new.id, new.body);"
    "END;";

/* 0007: server-side delivery accounting (REQ-090). A per-(user, channel) cursor
 * of the highest contiguously-acked message id (CLIENT_ACK). Lets the daemon
 * catch a returning client up from where it left off when it backfills without
 * supplying its own cursors, and records at-least-once delivery state. */
static const char MIGRATION_0007[] =
    "CREATE TABLE delivery_cursors ("
    "  user_id       INTEGER NOT NULL REFERENCES users(id),"
    "  channel_id    INTEGER NOT NULL REFERENCES channels(id),"
    "  message_id    INTEGER NOT NULL,"           /* highest cumulatively acked */
    "  updated_at_ms INTEGER NOT NULL,"
    "  PRIMARY KEY (user_id, channel_id)"
    ");";

/* 0008: persist the daemon's self-signed TLS identity (ARCH-66b) so the
 * fingerprint people trusted (ARCH-10) survives the database being restored onto a new box. The cert+key live in
 * the replicated database; on a cold restore the daemon reloads the same
 * identity instead of generating a new one (which would trip every client's
 * pin). Single row (id=1). */
static const char MIGRATION_0008[] =
    "CREATE TABLE server_identity ("
    "  id            INTEGER PRIMARY KEY CHECK (id = 1),"
    "  cert_pem      TEXT NOT NULL,"
    "  key_pem       TEXT NOT NULL,"
    "  created_at_ms INTEGER NOT NULL"
    ");";

/* 0009: file attachments (REQ-140/141, ARCH-69/70). Blob bytes live in object
 * storage, never here — this table holds only the pointer (`storage_key`) and
 * metadata. `message_id` is NULL while an attachment is pending (uploaded but not
 * yet referenced by a message); it is set when a SEND links it, at which point
 * access control follows the message's channel (REQ-141). The two indexes serve
 * delivery (fetch a message's attachments) and the orphan sweep of pending rows
 * whose upload was abandoned (time-gated, like sent_messages pruning). */
static const char MIGRATION_0009[] =
    "CREATE TABLE attachments ("
    "  id            INTEGER PRIMARY KEY,"
    "  channel_id    INTEGER NOT NULL REFERENCES channels(id),"
    "  message_id    INTEGER REFERENCES messages(id),"   /* NULL while pending */
    "  uploader_id   INTEGER NOT NULL REFERENCES users(id),"
    "  storage_key   TEXT NOT NULL,"
    "  filename      TEXT NOT NULL,"
    "  mime          TEXT NOT NULL,"
    "  size          INTEGER NOT NULL,"
    "  sha256        BLOB,"
    "  created_at_ms INTEGER NOT NULL"
    ");"
    "CREATE INDEX idx_attachments_message ON attachments(message_id);"
    "CREATE INDEX idx_attachments_pending ON attachments(uploader_id, created_at_ms);";

/* 0010: incoming webhooks (REQ-170, ARCH-32). A webhook is a per-channel secret
 * that lets an uncontrolled third party post a message without a user session.
 * The token is stored hashed (SHA-256), like sessions — the raw value is shown
 * once at creation. Posts are attributed to the creating user (`creator_id`).
 * The unique token_hash index makes the HTTP-side lookup a single indexed probe. */
static const char MIGRATION_0010[] =
    "CREATE TABLE webhooks ("
    "  id            INTEGER PRIMARY KEY,"
    "  channel_id    INTEGER NOT NULL REFERENCES channels(id),"
    "  creator_id    INTEGER NOT NULL REFERENCES users(id),"
    "  token_hash    BLOB NOT NULL,"
    "  label         TEXT NOT NULL DEFAULT '',"
    "  disabled      INTEGER NOT NULL DEFAULT 0 CHECK (disabled IN (0,1)),"
    "  created_at_ms INTEGER NOT NULL"
    ");"
    "CREATE UNIQUE INDEX idx_webhooks_token ON webhooks(token_hash);";

/* 0011: an optional per-message display-name override (REQ-170). NULL for an
 * ordinary message (the client renders the author's own name); set to the
 * webhook's label for a webhook post, so it shows as e.g. "GitHub CI" rather
 * than the human who created the webhook. A metadata-only default-NULL add. */
static const char MIGRATION_0011[] =
    "ALTER TABLE messages ADD COLUMN author_name TEXT;";

/* 0012: notification preferences (REQ-130/131). Per-channel notification level
 * (0=all, 1=mentions, 2=none) — an absent row means the default (all; 0028
 * made that users.notify_default). Plus a per-user do-not-disturb window as
 * columns on `users`: a daily [start,end) range in minutes-of-day (UTC here;
 * 0034 made it local, read against users.tz_offset_min), wrapping past
 * midnight when start > end. These are the server-authoritative settings that
 * clients honor and the future push gateway (REQ-132/133) will consult; DND
 * suppresses push, not in-app unread (REQ-131). */
static const char MIGRATION_0012[] =
    "CREATE TABLE notification_prefs ("
    "  user_id    INTEGER NOT NULL REFERENCES users(id),"
    "  channel_id INTEGER NOT NULL REFERENCES channels(id),"
    "  level      INTEGER NOT NULL DEFAULT 0 CHECK (level IN (0,1,2)),"
    "  PRIMARY KEY (user_id, channel_id)"
    ");"
    "ALTER TABLE users ADD COLUMN dnd_enabled INTEGER NOT NULL DEFAULT 0 CHECK (dnd_enabled IN (0,1));"
    "ALTER TABLE users ADD COLUMN dnd_start_min INTEGER NOT NULL DEFAULT 0;"
    "ALTER TABLE users ADD COLUMN dnd_end_min INTEGER NOT NULL DEFAULT 0;";

/* Portable, device-synced client settings (the daemon half of the layered client
 * config). A row is one (user, client_type, key) -> value: the client_type
 * partitions the store into per-frontend buckets ("tui", a future "gui", …) so a
 * TUI's synced prefs don't collide with a GUI's. The daemon is opaque about the
 * keys/values — it stores and fans them back; the frontend decides their meaning.
 * Machine-local prefs stay in the client's home config file (never synced here). */
static const char MIGRATION_0013[] =
    "CREATE TABLE client_settings ("
    "  user_id     INTEGER NOT NULL REFERENCES users(id),"
    "  client_type TEXT NOT NULL,"
    "  key         TEXT NOT NULL,"
    "  value       TEXT NOT NULL,"
    "  updated_ms  INTEGER NOT NULL DEFAULT 0,"
    "  PRIMARY KEY (user_id, client_type, key)"
    ");";

/* 0014: attachment tombstones (REQ-215/217, ARCH-77/78). When storage pressure
 * evicts a blob or it ages past the configured maximum, the BYTES go but the row
 * stays, marked with the time it was reclaimed. A client then renders "no longer
 * available" instead of failing an opaque download, so the conversation stays
 * intelligible and message history (REQ-053) is untouched. Zero means the blob is
 * present; the index serves the maintenance pass's oldest-first scan. */
static const char MIGRATION_0014[] =
    "ALTER TABLE attachments ADD COLUMN reclaimed_at_ms INTEGER NOT NULL DEFAULT 0;"
    "CREATE INDEX idx_attachments_reclaim ON attachments(reclaimed_at_ms, created_at_ms);";

/* 0015: why a blob was reclaimed (REQ-215 auditability). The attachments table
 * already records WHEN via reclaimed_at_ms; this records WHICH TIER did it —
 * 1 orphan, 2 aged out, 3 evicted under pressure. That makes the audit trail a
 * query against a table we already keep rather than a second, ever-growing log:
 * an operator can ask exactly what eviction took and when, which matters
 * because eviction is default-on and destroys data nobody approved
 * individually. */
static const char MIGRATION_0015[] =
    "ALTER TABLE attachments ADD COLUMN reclaim_reason INTEGER NOT NULL DEFAULT 0;";

/* 0016: the audit log (REQ-251, ARCH-79). Its own table, sharing no schema or
 * query surface with messages. Append-only as a write policy — the daemon emits
 * only INSERT, and the single age-based prune of ARCH-78.
 *
 * `family` is what makes the cap safe: the catalog deliberately includes failed
 * authentication, whose volume an attacker controls, so each family ages out
 * against its own budget and a flood of security noise cannot evict
 * administrative history (REQ-251b). The index serves both the newest-first read
 * and that per-family prune.
 *
 * `detail` is a short human string. It must never carry the secret involved:
 * that a password changed, never the password. */
static const char MIGRATION_0016[] =
    "CREATE TABLE audit_log ("
    "  id         INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  at_ms      INTEGER NOT NULL,"
    "  family     INTEGER NOT NULL,"   /* 1 admin, 2 account, 3 security, 4 moderation */
    "  action     TEXT    NOT NULL,"
    "  actor_id   INTEGER,"            /* NULL when unauthenticated (a failed login) */
    "  actor_name TEXT,"               /* denormalized: the actor may later be removed */
    "  target_id  INTEGER,"
    "  target     TEXT,"
    "  outcome    INTEGER NOT NULL DEFAULT 1,"  /* 1 ok, 0 denied/failed */
    "  detail     TEXT"
    ");"
    "CREATE INDEX idx_audit_family_time ON audit_log(family, at_ms);"
    "CREATE INDEX idx_audit_time ON audit_log(at_ms);";

/* 0017: the daemon's enrollment identity (ARCH-84). Generated once on
 * first boot and persisted so the keypair + audience survive restarts (like
 * server_identity, migration 0008): a new key would need a fresh operator courier
 * + re-activation. Single row (id=1). `privkey_pem` is the ECDSA P-256 private
 * key; `audience` is the opaque id central ratifies; `state` is 'pending' until
 * central acks activation, then 'active'. */
static const char MIGRATION_0017[] =
    "CREATE TABLE enrollment ("
    "  id              INTEGER PRIMARY KEY CHECK (id = 1),"
    "  privkey_pem     TEXT NOT NULL,"
    "  audience        TEXT NOT NULL,"
    "  state           TEXT NOT NULL,"
    "  activated_at_ms INTEGER,"
    "  created_at_ms   INTEGER NOT NULL"
    ");";

/* Push device tokens (ARCH-85, REQ-132/133). The daemon owns the device registry
 * — central's push gateway is a stateless relay that stores nothing
 * (ARCH-85). One row per (user, provider device token); a removed member's rows go
 * with the user. `platform` is 'apns' | 'fcm'. */
static const char MIGRATION_0018[] =
    "CREATE TABLE device_tokens ("
    "  id            INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  user_id       INTEGER NOT NULL REFERENCES users(id),"
    "  platform      TEXT NOT NULL,"
    "  token         TEXT NOT NULL,"
    "  created_at_ms INTEGER NOT NULL,"
    "  last_seen_ms  INTEGER NOT NULL,"
    "  UNIQUE(user_id, token)"
    ");"
    "CREATE INDEX idx_device_tokens_user ON device_tokens(user_id);";

/* 0019: make a DM's participant set its IDENTITY (REQ-050/055). Matching a DM by
 * membership was correct but fragile — anything that deleted a membership row
 * (remove_user did, for DMs as well as channels) left a half-membered channel
 * that the lookup could no longer match, so the next OPEN_DM created a DUPLICATE
 * conversation. A `dm_key` of the sorted participant ids under a UNIQUE index
 * makes that impossible to represent, and turns the lookup into one indexed
 * probe instead of a count-join.
 *
 * The backfill uses MIN/MAX rather than group_concat because SQLite does not
 * guarantee group_concat's ordering, and this key must be byte-identical to the
 * one the daemon computes. At the time DMs had one or two participants, so
 * MIN/MAX covered every case; group DMs (REQ-056, up to OCW_MAX_GROUP_DM others)
 * came later and the daemon writes their longer sorted key itself.
 *
 * Pre-existing violations are DELETED, not merged: this ships before any release
 * (the operator decision on record), and merging conversations is a judgement no
 * migration should make silently. Member-less DM channels go, and where a
 * participant set has duplicates only the oldest channel survives. */
static const char MIGRATION_0019[] =
    "ALTER TABLE channels ADD COLUMN dm_key TEXT;"
    /* Key every DM that has a sane participant set. */
    "UPDATE channels SET dm_key = ("
    "  SELECT CASE WHEN COUNT(*)=1 THEN CAST(MIN(user_id) AS TEXT)"
    "              ELSE CAST(MIN(user_id) AS TEXT)||','||CAST(MAX(user_id) AS TEXT) END"
    "  FROM channel_members WHERE channel_id=channels.id)"
    " WHERE kind='dm'"
    "   AND (SELECT COUNT(*) FROM channel_members WHERE channel_id=channels.id) BETWEEN 1 AND 2;"
    /* Drop DMs with no usable participant set (nothing can reach them). */
    "DELETE FROM messages WHERE channel_id IN"
    "  (SELECT id FROM channels WHERE kind='dm' AND dm_key IS NULL);"
    "DELETE FROM channel_members WHERE channel_id IN"
    "  (SELECT id FROM channels WHERE kind='dm' AND dm_key IS NULL);"
    "DELETE FROM channels WHERE kind='dm' AND dm_key IS NULL;"
    /* Of each duplicated participant set, keep only the oldest channel. */
    "DELETE FROM messages WHERE channel_id IN"
    "  (SELECT id FROM channels WHERE kind='dm' AND id NOT IN"
    "     (SELECT MIN(id) FROM channels WHERE kind='dm' GROUP BY dm_key));"
    "DELETE FROM channel_members WHERE channel_id IN"
    "  (SELECT id FROM channels WHERE kind='dm' AND id NOT IN"
    "     (SELECT MIN(id) FROM channels WHERE kind='dm' GROUP BY dm_key));"
    "DELETE FROM channels WHERE kind='dm' AND id NOT IN"
    "  (SELECT MIN(id) FROM channels WHERE kind='dm' GROUP BY dm_key);"
    /* Partial index: only DMs carry a key, so named channels stay unconstrained. */
    "CREATE UNIQUE INDEX idx_channels_dm_key ON channels(dm_key) WHERE dm_key IS NOT NULL;";

/* 0020: a named channel's NAME is unique within the tenant, case-insensitively
 * (REQ-031/036). CREATE_CHANNEL previously inserted unconditionally, so two
 * channels could share a name — indistinguishable in every client's sidebar, and
 * a coin-flip which one a member joined. Same shape as the DM fix (0019): make
 * the duplicate unrepresentable rather than trusting each write path to check.
 *
 * The index is over lower(name) so "Test" cannot shadow "test", and partial on
 * kind='channel' because DMs legitimately have a NULL name.
 *
 * As with 0019, pre-existing violations are deleted rather than merged (nothing
 * is released yet): of each duplicated name only the oldest channel survives. */
static const char MIGRATION_0020[] =
    /* Deleting a channel means deleting everything that REFERENCES it, in
     * dependency order — channels are pointed at by channel_members, messages,
     * delivery_cursors, attachments, webhooks and notification_prefs, and
     * messages in turn by sent_messages, reactions and attachments. Miss one and
     * the whole migration aborts on a FOREIGN KEY constraint, which takes the
     * daemon down at boot rather than degrading. */
    "CREATE TEMP TABLE dup_ch AS SELECT id FROM channels WHERE kind='channel' AND id NOT IN"
    "  (SELECT MIN(id) FROM channels WHERE kind='channel' GROUP BY lower(name));"
    "CREATE TEMP TABLE dup_msg AS SELECT id FROM messages WHERE channel_id IN (SELECT id FROM dup_ch);"
    /* message dependents first */
    "DELETE FROM sent_messages WHERE message_id IN (SELECT id FROM dup_msg);"
    "DELETE FROM reactions     WHERE message_id IN (SELECT id FROM dup_msg);"
    "DELETE FROM attachments   WHERE message_id IN (SELECT id FROM dup_msg);"
    /* then channel dependents */
    "DELETE FROM attachments        WHERE channel_id IN (SELECT id FROM dup_ch);"
    "DELETE FROM webhooks           WHERE channel_id IN (SELECT id FROM dup_ch);"
    "DELETE FROM notification_prefs WHERE channel_id IN (SELECT id FROM dup_ch);"
    "DELETE FROM delivery_cursors   WHERE channel_id IN (SELECT id FROM dup_ch);"
    "DELETE FROM messages           WHERE channel_id IN (SELECT id FROM dup_ch);"
    "DELETE FROM channel_members    WHERE channel_id IN (SELECT id FROM dup_ch);"
    "DELETE FROM channels           WHERE id IN (SELECT id FROM dup_ch);"
    "DROP TABLE dup_msg;"
    "DROP TABLE dup_ch;"
    /* Over lower(name) so "Test" cannot shadow "test"; partial on kind='channel'
     * because a DM legitimately has a NULL name. */
    "CREATE UNIQUE INDEX idx_channels_name ON channels(lower(name)) WHERE kind='channel';";

static const char MIGRATION_0021[] =
    /* Resolved @mentions, one row per (message, target). The BODY still holds
     * the literal "@alice" — plain UTF-8 (REQ-054), so FTS5 still matches a
     * search for the name and a webhook or log line stays readable. This table
     * is the STABLE reference REQ-221 asks for: an id that survives a display
     * name change, alongside the byte span so a client can re-render the
     * current name over the original text.
     *
     * channel_id is denormalised from the message on purpose: the mentions
     * feed (REQ-139) filters by what the reader can see, and doing that without
     * joining messages keeps the hot query to one index. */
    "CREATE TABLE mentions ("
    "  message_id    INTEGER NOT NULL REFERENCES messages(id),"
    "  channel_id    INTEGER NOT NULL REFERENCES channels(id),"
    "  user_id       INTEGER REFERENCES users(id),"   /* NULL for a broadcast */
    "  kind          INTEGER NOT NULL,"               /* 0 user, 1 here, 2 channel, 3 everyone */
    "  span_start    INTEGER NOT NULL,"
    "  span_len      INTEGER NOT NULL,"
    "  created_at_ms INTEGER NOT NULL"
    ");"
    "CREATE INDEX idx_mentions_user ON mentions(user_id, message_id);"
    "CREATE INDEX idx_mentions_msg  ON mentions(message_id);"
    "CREATE INDEX idx_mentions_chan ON mentions(channel_id, message_id);";

static const char MIGRATION_0022[] =
    /* Pinned messages (REQ-230, ARCH-90). A pin belongs to the CHANNEL, not to
     * the person who pinned it: every member sees the same set, so message_id
     * is the primary key and pinning twice is a no-op rather than a second row.
     * That is precisely what separates a pin from a saved item (REQ-231), which
     * will be per-user and private when it is built.
     *
     * pinned_by is kept for attribution ("pinned by alice") and is nullable so
     * that removing a user (REQ-033) does not have to delete the channel's
     * pins — the pin outlives whoever placed it, because it belongs to the
     * channel.
     *
     * channel_id is denormalised from the message for the same reason as
     * mentions (§3q): listing a channel's pins is the hot path and should not
     * need a join to know what it can see. */
    "CREATE TABLE pins ("
    "  message_id    INTEGER PRIMARY KEY REFERENCES messages(id),"
    "  channel_id    INTEGER NOT NULL REFERENCES channels(id),"
    "  pinned_by     INTEGER REFERENCES users(id),"
    "  created_at_ms INTEGER NOT NULL"
    ");"
    "CREATE INDEX idx_pins_channel ON pins(channel_id, created_at_ms DESC);";

static const char MIGRATION_0023[] =
    /* Listing a channel's shared files (REQ-143, ARCH-91). No new columns: 0009
     * already puts channel_id on the attachment. What was missing is the index
     * for reading them that way — 0009's indexes are by message and by
     * uploader, so "this channel's files, newest first" was a full scan of
     * every attachment in the workspace.
     *
     * Partial on message_id: a pending upload has no message yet and is not a
     * shared file, so keeping those out of the index keeps it to what the query
     * actually reads. */
    "CREATE INDEX idx_attachments_channel ON attachments(channel_id, created_at_ms DESC) "
    "  WHERE message_id IS NOT NULL;";

static const char MIGRATION_0024[] =
    /* Channel mutability (REQ-034/035/036, ARCH-93). Two columns, because the
     * three verbs are one row's state:
     *
     *   topic           — REQ-034. Metadata, distinct from the name; any member
     *                     may set it. NULL and '' both mean "no topic".
     *   archived_at_ms  — REQ-035. Non-NULL IS the archived flag, which makes
     *                     "when was it archived" free and unarchive a single
     *                     NULL write. A boolean column plus a date column would
     *                     have let the two disagree.
     *
     * Rename (REQ-036) needs no column at all: the name is already mutable and
     * everything durable keys on channels.id, so a rename is an UPDATE. There is
     * deliberately no name-history table — see ARCH-93. */
    "ALTER TABLE channels ADD COLUMN topic TEXT;"
    "ALTER TABLE channels ADD COLUMN archived_at_ms INTEGER;"
    /* The sidebar's default query is "channels I can see that are not archived",
     * so that is the shape worth indexing. */
    "CREATE INDEX idx_channels_archived ON channels(archived_at_ms);";

static const char MIGRATION_0025[] =
    /* Saved items (REQ-231, ARCH-95) — the deliberate MIRROR of pins (§3r).
     * A pin is keyed on the message alone because it belongs to the channel;
     * a saved item is keyed on (user, message) because it belongs to a person.
     * Same gesture, opposite ownership, and the reason ARCH-90 wrote the
     * distinction down before this table existed. */
    "CREATE TABLE saved_items ("
    "  user_id       INTEGER NOT NULL REFERENCES users(id),"
    "  message_id    INTEGER NOT NULL REFERENCES messages(id),"
    "  created_at_ms INTEGER NOT NULL,"
    "  PRIMARY KEY (user_id, message_id)"
    ");"
    "CREATE INDEX idx_saved_user ON saved_items(user_id, created_at_ms DESC);"

    /* The activity feed (REQ-139) is a QUERY, not a table (ARCH-95) — the rows
     * it reads are already stored and already indexed. What a query cannot give
     * cheaply is read state, so this one column is the whole of it: a watermark
     * stamped when the feed is opened, enough to badge "something new" and
     * nothing more. */
    "ALTER TABLE users ADD COLUMN activity_seen_ms INTEGER NOT NULL DEFAULT 0;";

static const char MIGRATION_0026[] =
    /* Mute (REQ-137) is NOT the same as notification level "none", which is
     * why it needs a column of its own rather than a fourth level. `level` decides
     * whether the daemon NOTIFIES you; mute additionally de-emphasises the row and
     * suppresses its unread badge. Slack keeps them separate for the same reason: you
     * can want a channel quiet but still countable, or countable but silent. */
    "ALTER TABLE notification_prefs ADD COLUMN muted INTEGER NOT NULL DEFAULT 0 "
    "  CHECK (muted IN (0,1));"

    /* Mark-unread (REQ-235). The read cursor is monotonic BY CONSTRUCTION —
     * process_client_ack upserts MAX(message_id, excluded.message_id) — because a
     * replayed ack must never be able to move it backwards. That is a correctness
     * property worth keeping, so marking unread cannot reuse the ack path; it gets
     * its own op which sets the cursor deliberately. No schema change is needed for
     * the cursor itself; this index is what makes "unread from here" cheap to
     * recompute afterwards. */
    "CREATE INDEX IF NOT EXISTS idx_cursors_user ON delivery_cursors(user_id, channel_id);";

static const char MIGRATION_0027[] =
    /* Custom status (REQ-241/122) and the richer profile fields
     * (REQ-240). All on `users`, because they are facts about a person and
     * there is exactly one row per person — a side table would buy nothing but a
     * join.
     *
     * `status_expires_ms` is why status is not just two text columns: "in a meeting
     * until 3pm" has to stop being true on its own, and a client cannot be trusted
     * to clear it (it may not be running). 0 = no expiry.
     *
     * The avatar is an ATTACHMENT id, not a blob column: the attachment store
     * already handles upload, size limits, dedup by hash and reclamation (REQ-215,
     * ARCH-78), and a second image path would have to reimplement all of it. */
    "ALTER TABLE users ADD COLUMN status_emoji TEXT;"
    "ALTER TABLE users ADD COLUMN status_text TEXT;"
    "ALTER TABLE users ADD COLUMN status_expires_ms INTEGER NOT NULL DEFAULT 0;"
    "ALTER TABLE users ADD COLUMN title TEXT;"
    "ALTER TABLE users ADD COLUMN timezone TEXT;"
    "ALTER TABLE users ADD COLUMN avatar_attachment_id INTEGER;";

static const char MIGRATION_0028[] =
    /* Global notification default (REQ-134). `notification_prefs` is a
     * PER-CHANNEL override, so there was no answer for "a channel I have never
     * touched" other than a compiled-in constant — which meant the user could not
     * change it. One column on `users`, and the per-channel rows keep overriding it. */
    "ALTER TABLE users ADD COLUMN notify_default INTEGER NOT NULL DEFAULT 0 "
    "  CHECK (notify_default IN (0,1,2));";

/* 0029: custom emoji (REQ-072). The image is an ATTACHMENT id, not a blob column —
 * the attachment store already does upload, size caps, dedup and reclamation, and a
 * second binary store in SQLite would be a second thing to back up and a second
 * thing to get wrong. The name is the primary key because a shortcode IS the
 * identity: `:shipit:` must mean one image workspace-wide or every message
 * containing it becomes ambiguous. */
static const char MIGRATION_0029[] =
    "CREATE TABLE custom_emoji ("
    "  name          TEXT PRIMARY KEY,"           /* lowercase, no colons */
    "  attachment_id INTEGER NOT NULL REFERENCES attachments(id),"
    "  created_by    INTEGER NOT NULL REFERENCES users(id),"
    "  created_at_ms INTEGER NOT NULL"
    ");";

/* 0030: drafts (REQ-223, ARCH-101). Its own table with its own ops, NOT the
 * client_settings bucket: that bucket is keyed (user, client_type, key) and
 * partitioned per frontend by design, so a draft written in the GUI would be
 * invisible in the TUI — the opposite of "synced across that user's devices".
 * Its own schema notes also call its contents low-contention *prefs*, and a
 * draft is the one thing there that the user typed as a message.
 *
 * `thread_root` is in the key from the start, 0 meaning the channel itself. No
 * client can write anything else yet — the thread pane shares the one composer
 * — but the costs are asymmetric: one column now, against a migration on a
 * table of user content plus a change to two wire ops that shipped clients
 * already speak. Thread drafts then cost a client change and no server work. */
static const char MIGRATION_0030[] =
    "CREATE TABLE drafts ("
    "  user_id     INTEGER NOT NULL REFERENCES users(id),"
    "  channel_id  INTEGER NOT NULL REFERENCES channels(id),"
    "  thread_root INTEGER NOT NULL DEFAULT 0,"
    "  body        TEXT    NOT NULL,"
    "  updated_ms  INTEGER NOT NULL,"
    "  PRIMARY KEY (user_id, channel_id, thread_root)"
    ");";

/* 0031: a draft may be UNADDRESSED (REQ-229, ARCH-101 as amended). Slack's New
 * Message pane autosaves before a recipient is chosen, and the original key
 * cannot express that.
 *
 * SQLite cannot drop a NOT NULL or change a primary key in place, so the table
 * is rebuilt — which is also the only way to keep the ADDRESSED case exactly as
 * it was: a surrogate id, plus a UNIQUE INDEX on (user_id, channel_id,
 * thread_root) that only applies WHERE channel_id IS NOT NULL. Addressed drafts
 * keep their one-per-conversation guarantee; unaddressed ones are free rows,
 * because "one unaddressed draft per user" is a rule nobody asked for. */
static const char MIGRATION_0031[] =
    "CREATE TABLE drafts_new ("
    "  id          INTEGER PRIMARY KEY,"
    "  user_id     INTEGER NOT NULL REFERENCES users(id),"
    "  channel_id  INTEGER REFERENCES channels(id),"   /* NULL = not addressed yet */
    "  thread_root INTEGER NOT NULL DEFAULT 0,"
    "  recipients  TEXT    NOT NULL DEFAULT '',"       /* comma-separated user ids */
    "  body        TEXT    NOT NULL,"
    "  updated_ms  INTEGER NOT NULL"
    ");"
    "INSERT INTO drafts_new (user_id, channel_id, thread_root, body, updated_ms) "
    "  SELECT user_id, channel_id, thread_root, body, updated_ms FROM drafts;"
    "DROP TABLE drafts;"
    "ALTER TABLE drafts_new RENAME TO drafts;"
    "CREATE UNIQUE INDEX idx_drafts_conv ON drafts(user_id, channel_id, thread_root) "
    "  WHERE channel_id IS NOT NULL;"
    "CREATE INDEX idx_drafts_user ON drafts(user_id, updated_ms DESC);";

/* 0032: scheduled messages (REQ-224, ARCH-102). Its own table and NOT a flag on
 * `messages`: a scheduled message is not a message yet — no id anyone can link
 * to, invisible to every member but its author, and it may never exist at all —
 * so a pending flag would make history, search, backfill, unread and mentions
 * each responsible for excluding it, and the first query that forgot would leak
 * an unsent message into somebody else's transcript.
 *
 * `state` carries the outcome rather than the row being deleted on failure: a
 * message that was promised and could not be sent is exactly what its author
 * needs to see (ARCH-102). */
static const char MIGRATION_0032[] =
    "CREATE TABLE scheduled_messages ("
    "  id          INTEGER PRIMARY KEY,"
    "  user_id     INTEGER NOT NULL REFERENCES users(id),"
    "  channel_id  INTEGER REFERENCES channels(id),"   /* NULL until recipients resolve */
    "  thread_root INTEGER NOT NULL DEFAULT 0,"
    "  recipients  TEXT    NOT NULL DEFAULT '',"
    "  body        TEXT    NOT NULL,"
    "  send_at_ms  INTEGER NOT NULL,"
    "  created_ms  INTEGER NOT NULL,"
    "  state       TEXT    NOT NULL DEFAULT 'pending'"
    "    CHECK (state IN ('pending','sent','failed')),"
    "  fail_reason TEXT,"
    "  message_id  INTEGER"                            /* what it became, once sent */
    ");"
    /* The sweep's query, and the only one that runs on a timer. */
    "CREATE INDEX idx_sched_due ON scheduled_messages(send_at_ms) WHERE state='pending';"
    "CREATE INDEX idx_sched_user ON scheduled_messages(user_id, send_at_ms);";

static const char MIGRATION_0033[] =
    /* Pausing notifications (REQ-278). An ABSOLUTE instant, not a
     * duration: the wire takes minutes-from-now because that is what the presets
     * are, and the daemon resolves them once, here, so a pause cannot drift with
     * the reader's clock.
     *
     * Enforced ON READ, the pattern migration 0027 proved for status expiry: a
     * client that is not running cannot clear its own state, and a stamp that
     * reads as absent once it has passed needs no sweep and no timer. 0 means
     * "not paused", which is also what ending one early writes — there is no
     * second op (REQ-278).
     *
     * Beside the ARCH-72 window rather than replacing it: they are different
     * types. The window is a pair of minutes-of-day and is periodic by
     * construction; this is one instant. Neither can express the other, which is
     * why Slack ships both and why the window alone left "until 5pm" unbuildable. */
    "ALTER TABLE users ADD COLUMN dnd_until_ms INTEGER NOT NULL DEFAULT 0;";

static const char MIGRATION_0034[] =
    /* The notification SCHEDULE (REQ-136, ARCH-103). It REPLACES the
     * single daily window rather than joining it: Slack has exactly one
     * recurring mechanism, and two things able to disagree about "am I quiet
     * now" would need a precedence rule nobody could remember.
     *
     * The sense flips with it. REQ-131's window was the QUIET hours ("do not
     * disturb from 22:00 to 08:00"); Slack's schedule — and REQ-136 — states the
     * ALLOWED hours and suppresses everything outside them. Same two integers,
     * opposite meaning, so the columns are renamed rather than reused silently,
     * and the existing values are swapped as they are carried forward. A column
     * whose meaning changed under its old name is the kind of thing that reads
     * correctly for a year and is wrong the whole time.
     *
     * `dnd_mode`: 0 off, 1 every day, 2 weekdays, 3 custom. The first three need
     * no rows anywhere — only *custom* uses the table below, so the common cases
     * stay two integers.
     *
     * `tz_offset_min` is what makes a per-weekday window answerable: the day has
     * to be the user's LOCAL one, and the daemon cannot resolve an IANA zone per
     * push without carrying tzdata into the push thread. The client refreshes the
     * offset on connect — the same division of labour the pause uses. */
    "ALTER TABLE users RENAME COLUMN dnd_start_min TO allow_start_min;"
    "ALTER TABLE users RENAME COLUMN dnd_end_min TO allow_end_min;"
    "ALTER TABLE users ADD COLUMN dnd_mode INTEGER NOT NULL DEFAULT 0 "
    "  CHECK (dnd_mode IN (0,1,2,3));"
    "ALTER TABLE users ADD COLUMN tz_offset_min INTEGER NOT NULL DEFAULT 0;"
    /* Quiet [start,end) becomes allowed [end,start): the complement of the same
     * pair. An enabled window carries forward as "every day", which is what it
     * meant, and SQLite evaluates both right-hand sides against the original row,
     * so this is a real swap rather than an assignment through itself. */
    "UPDATE users SET dnd_mode = 1, allow_start_min = allow_end_min, "
    "                 allow_end_min = allow_start_min WHERE dnd_enabled = 1;"
    "ALTER TABLE users DROP COLUMN dnd_enabled;"
    "CREATE TABLE notify_schedule ("
    "  user_id   INTEGER NOT NULL REFERENCES users(id),"
    "  weekday   INTEGER NOT NULL,"          /* 0 = Sunday, as strftime('%w') */
    "  enabled   INTEGER NOT NULL DEFAULT 1,"
    "  start_min INTEGER NOT NULL DEFAULT 0,"
    "  end_min   INTEGER NOT NULL DEFAULT 0,"
    "  PRIMARY KEY (user_id, weekday)"
    ") WITHOUT ROWID;";

static const char MIGRATION_0035[] =
    /* Keywords and priority people (REQ-135, ARCH-103). One term per row: a
     * comma-joined string would make a term containing a comma unrepresentable
     * and every read a parser.
     *
     * Terms are stored lowercased; matching is case-insensitive and exact, so
     * "deploy" does not match "deployment" — done by libs/octext/src/oct/mention.c and never
     * by SQL, because the CLIENT has to highlight precisely what the server
     * notified on and a predicate cannot be linked into a client. */
    "CREATE TABLE notify_keywords ("
    "  user_id INTEGER NOT NULL REFERENCES users(id),"
    "  term    TEXT    NOT NULL,"
    "  PRIMARY KEY (user_id, term)"
    ") WITHOUT ROWID;"
    /* A relation, not a level: every other notification setting says WHERE, this
     * one says WHO, and it is evaluated against the author. */
    "CREATE TABLE priority_people ("
    "  user_id   INTEGER NOT NULL REFERENCES users(id),"
    "  person_id INTEGER NOT NULL REFERENCES users(id),"
    "  PRIMARY KEY (user_id, person_id)"
    ") WITHOUT ROWID;";

static const char MIGRATION_0036[] =
    /* The aggregated Threads view (REQ-062, ARCH-104).
     *
     * Participation is DERIVED, never stored: you are in a thread if you wrote
     * its root or any reply, which the messages table already knows. So this
     * table holds only OVERRIDES — an explicit follow of a thread you never
     * replied to, and an explicit unfollow of one you did. `state` 1 follow,
     * 0 unfollow. Storing participation instead would mean a write on every
     * reply and a second source of truth for a question the first one answers.
     *
     * `thread_reads` is a per-thread cursor, and it has to be its own: the
     * channel cursor (delivery_cursors, REQ-090) advances when you read the
     * CHANNEL, which says nothing about whether you read a thread inside it —
     * and unread-reply counts are the whole point of the view. */
    "CREATE TABLE thread_follows ("
    "  user_id    INTEGER NOT NULL REFERENCES users(id),"
    "  root_id    INTEGER NOT NULL REFERENCES messages(id),"
    "  channel_id INTEGER NOT NULL REFERENCES channels(id),"
    "  state      INTEGER NOT NULL DEFAULT 1 CHECK (state IN (0,1)),"
    "  updated_ms INTEGER NOT NULL DEFAULT 0,"
    "  PRIMARY KEY (user_id, root_id)"
    ") WITHOUT ROWID;"
    "CREATE TABLE thread_reads ("
    "  user_id             INTEGER NOT NULL REFERENCES users(id),"
    "  root_id             INTEGER NOT NULL REFERENCES messages(id),"
    "  last_read_reply_id  INTEGER NOT NULL DEFAULT 0,"
    "  updated_ms          INTEGER NOT NULL DEFAULT 0,"
    "  PRIMARY KEY (user_id, root_id)"
    ") WITHOUT ROWID;";

static const char MIGRATION_0037[] =
    /* Make UPLOAD_BEGIN idempotent.
     *
     * The frame has always carried a 16-byte idempotency token and the daemon
     * has always copied it into the job — and then never read it, so a retry
     * after a dropped connection minted a second pending row for the same
     * upload. SEND solves this with a `sent_messages` map; attachments do not
     * need a second table, because unlike a message an attachment row is
     * RECLAIMABLE (REQ-215/217): a map keyed to a row the storage sweep later
     * deletes would hand a client back an id for something that no longer
     * exists. Holding the token on the row itself means it dies with the row.
     *
     * NULL for every existing row, and NULLs do not collide in a UNIQUE index —
     * so the constraint applies only to rows minted from here on.
     *
     * Keyed on the UPLOADER as well as the channel, which `sent_messages` does
     * not need to be: replaying a SEND token returns a message id, and replaying
     * this one returns a WRITABLE handle — the net loop opens the row's storage
     * key and lets the caller stream over it. Without the uploader in the key,
     * one member replaying another's token in a channel they share is handed
     * back that person's attachment. Guessing 128 random bits is not a threat,
     * but the row already records who owns it and is the only one allowed to
     * link it (§3g), so scoping the lookup the same way costs one column and
     * removes the question. The index matches the lookup exactly, so the two
     * cannot disagree about what "already declared" means. */
    "ALTER TABLE attachments ADD COLUMN idem_token BLOB;"
    "CREATE UNIQUE INDEX idx_attachments_idem"
    "  ON attachments(channel_id, uploader_id, idem_token)"
    "  WHERE idem_token IS NOT NULL;";

static const char MIGRATION_0038[] =
    /* Link unfurls (REQ-222, ARCH-105): the fetched title + description of a
     * URL in a message, keyed per (message, url) so pinning twice cannot
     * happen and an EDIT that keeps a URL keeps its preview.
     *
     * Rows exist only for COMPLETED fetches — there is no pending state,
     * because a fetch that never finishes should leave nothing to clean up
     * and nothing to replay. `channel_id` is denormalised from the message
     * exactly as `mentions` and `pins` do it: the backfill replay reads by
     * message and must not join per row.
     *
     * No thumbnail column: og:image is deferred (ARCH-105), and adding the
     * column now would be pretending otherwise. */
    "CREATE TABLE unfurls ("
    "  message_id    INTEGER NOT NULL REFERENCES messages(id),"
    "  channel_id    INTEGER NOT NULL REFERENCES channels(id),"
    "  url           TEXT    NOT NULL,"
    "  title         TEXT,"
    "  descr         TEXT,"
    "  created_at_ms INTEGER NOT NULL,"
    "  PRIMARY KEY (message_id, url)"
    ");";

static const char MIGRATION_0039[] =
    /* The rest of the profile (REQ-240). On `users` for the same reason 0027's
     * fields are: they are facts about a person, there is exactly one row per
     * person, and a side table would buy nothing but a join.
     *
     * `full_name` beside `display_name` is the split the reference product
     * makes, and the two answer different questions — what you are called on
     * paper, and what a transcript calls you. Neither substitutes for the
     * other, which is why one column could not serve both.
     *
     * `pronouns` completes REQ-240. It is read beside a name, so it rides
     * USER_LIST as well as PROFILE_INFO.
     *
     * `phone` does NOT ride USER_LIST. It is contact detail rather than a name
     * decoration, and every member's number in every roster fan-out is a size
     * and privacy cost with nothing asking for it — PROFILE_INFO carries it to
     * the one person who opened the card.
     *
     * All nullable, no defaults: an absent value means the person has not said,
     * which is a different thing from an empty string they typed. */
    "ALTER TABLE users ADD COLUMN full_name TEXT;"
    "ALTER TABLE users ADD COLUMN phone TEXT;"
    "ALTER TABLE users ADD COLUMN pronouns TEXT;";

static const char MIGRATION_0040[] =
    /* What a forward points at (REQ-057). A side table keyed on the message,
     * following `unfurls` rather than columns on `messages`: almost no message
     * is a forward, and five sparse columns on the hot table would be paid for
     * on every row to serve a rare one.
     *
     * `src_channel` and `src_message` are deliberately NOT foreign keys. The
     * source may be tombstoned (REQ-052) or its channel archived, and a forward
     * has to outlive both — it records what was forwarded, it is not a live
     * pointer. A FK would make deleting the original either fail or silently
     * erase the record of the forward.
     *
     * `src_author`, `excerpt` and `n_attach` are a snapshot taken at forward
     * time. Editing the original later does not rewrite what was forwarded.
     *
     * `n_attach` counts the source's files and `attach_name` holds the FIRST
     * one's name, which is what a card can actually show — a list of five
     * filenames is a wall, "report.txt and 4 more" is a sentence. The files
     * themselves stay on the source message (attachments.message_id is one row,
     * one message): the card names them and the permalink reaches them. Copying
     * would mean either a second row sharing a storage_key — which breaks the
     * orphan model reclamation counts on (ARCH-77/78) — or duplicating the
     * bytes. */
    "CREATE TABLE forwards ("
    "  message_id  INTEGER PRIMARY KEY REFERENCES messages(id),"
    "  src_channel INTEGER NOT NULL,"
    "  src_message INTEGER NOT NULL,"
    "  src_author  INTEGER NOT NULL,"
    "  excerpt     TEXT    NOT NULL,"
    "  n_attach    INTEGER NOT NULL,"
    "  attach_name TEXT    NOT NULL DEFAULT ''"
    ");";

static const char MIGRATION_0041[] =
    /* A video message's media facts (REQ-162/164, ARCH-110). A side table keyed
     * on the attachment, as `forwards` is on the message: almost no attachment
     * is a video message, and columns on `attachments` would be paid for on
     * every row to serve a rare one.
     *
     * `duration_ms`, `width` and `height` are what the client measured. The
     * daemon links no codec, so it cannot check them; they are display facts,
     * and the byte cap on the attachment is the bound it enforces.
     *
     * `poster_id` is the still shown before the video plays — an attachment of
     * its own, uploaded to the same channel by the same person. Nothing in
     * `messages` references it, so the storage sweep would take it for an
     * orphan; the sweep consults this column to keep a poster exactly as long as
     * its video is live. Indexed for that lookup. */
    "CREATE TABLE attachment_media ("
    "  attachment_id INTEGER PRIMARY KEY REFERENCES attachments(id),"
    "  kind          INTEGER NOT NULL,"
    "  duration_ms   INTEGER NOT NULL,"
    "  width         INTEGER NOT NULL,"
    "  height        INTEGER NOT NULL,"
    "  poster_id     INTEGER REFERENCES attachments(id),"
    "  created_at_ms INTEGER NOT NULL"
    ");"
    "CREATE INDEX attachment_media_poster ON attachment_media(poster_id);";

static const char MIGRATION_0042[] =
    /* Read-aloud (REQ-292/293, ARCH-111): the voice a person is read in, and the
     * renderings the daemon has already made.
     *
     * `users.voice_id` is the author's voice, not a listener's preference — one
     * rendering serves every listener, so the voice belongs to the person being
     * read. Nullable: an absent value means the daemon picks one and writes it
     * back on first use, which is what makes it visible and correctable rather
     * than recomputed differently by a later version.
     *
     * `rendered_audio` is a CACHE keyed on what was said and how. `handle` is
     * SHA-256 over the speakable text and the voice, so identical text in the
     * same voice is rendered once and an edit simply mints another handle;
     * `model_version` names the model, the pronunciation data and the speaking
     * rate together, so a changed version renders again rather than serving
     * speech in a voice the daemon no longer has. The pair is the primary key.
     *
     * A row points at a blob (`blob_key`), as `attachments` does, and holds only
     * the facts the AUDIO_INFO frame needs. Nothing references it: it is
     * reclaimable storage, evicted before any attachment tier and with no
     * tombstone (ARCH-77 applies to what a user uploaded, not to what the daemon
     * can make again), so the sweep takes the least recently used first --
     * hence the index on `last_used_ms`. Losing a row costs a re-render. */
    "ALTER TABLE users ADD COLUMN voice_id TEXT;"
    "CREATE TABLE rendered_audio ("
    "  handle        BLOB NOT NULL,"
    "  model_version TEXT NOT NULL,"
    "  blob_key      TEXT NOT NULL,"
    "  bytes         INTEGER NOT NULL,"
    "  duration_ms   INTEGER NOT NULL,"
    "  created_at_ms INTEGER NOT NULL,"
    "  last_used_ms  INTEGER NOT NULL,"
    "  PRIMARY KEY (handle, model_version)"
    ") WITHOUT ROWID;"
    "CREATE INDEX rendered_audio_lru ON rendered_audio(last_used_ms);";

static const char MIGRATION_0043[] =
    /* Calls (REQ-304, ARCH-90): what a message is. 0 is something someone said,
     * every row until now; 1 is a call event the daemon wrote -- a missed call --
     * which a client draws as a line of history, search does not find, and
     * read-aloud does not say. The body still reads sensibly ("Missed call"), so
     * anything that ignores the column shows sense rather than nothing. */
    "ALTER TABLE messages ADD COLUMN kind INTEGER NOT NULL DEFAULT 0;";

static const char MIGRATION_0044[] =
    /* Identities (AUTH.md §8.4): a person who signs in by OIDC is (upstream
     * issuer, subject), whichever source delivered them, so the same person
     * arriving through the relay and through a direct connection is one account.
     * What the provider said at the last sign-in lives here; `users` keeps what
     * the person chose. Backfilled from the string existing accounts were filed
     * under, "oidc:<central issuer>|<issuer>|<subject>"; a row whose string has no
     * second bar gets its identity at its next sign-in instead. */
    "CREATE TABLE user_identities ("
    "  id             INTEGER PRIMARY KEY,"
    "  user_id        INTEGER NOT NULL REFERENCES users(id),"
    "  issuer         TEXT NOT NULL,"
    "  subject        TEXT NOT NULL,"
    "  idp            TEXT,"
    "  tenant         TEXT,"
    "  email          TEXT,"
    "  email_verified INTEGER NOT NULL DEFAULT 0 CHECK (email_verified IN (0,1)),"
    "  first_seen_ms  INTEGER NOT NULL,"
    "  last_login_ms  INTEGER NOT NULL,"
    "  UNIQUE (issuer, subject)"
    ");"
    "CREATE INDEX user_identities_user ON user_identities(user_id);"
    "INSERT OR IGNORE INTO user_identities"
    "  (user_id, issuer, subject, email, first_seen_ms, last_login_ms) "
    "SELECT id,"
    "       substr(rest, 1, instr(rest, '|') - 1),"
    "       substr(rest, instr(rest, '|') + 1),"
    "       email, created_at_ms, created_at_ms "
    "FROM (SELECT id, email, created_at_ms,"
    "             substr(subject, instr(subject, '|') + 1) AS rest"
    "      FROM users WHERE subject LIKE 'oidc:%' AND instr(subject, '|') > 0) "
    "WHERE instr(rest, '|') > 1 AND length(rest) > instr(rest, '|');";

static const char MIGRATION_0045[] =
    /* Invites bound to an address (AUTH.md §8.4): where a provider signs people
     * in, an invite names who may join rather than minting a bearer token, and is
     * spent by that address's first verified sign-in. NULL is a bearer invite for
     * a local account, which every row until now is. Stored lowercased. */
    "ALTER TABLE invites ADD COLUMN email TEXT;"
    "CREATE INDEX invites_email ON invites(email) WHERE email IS NOT NULL;";

static const char MIGRATION_0046[] =
    /* A channel's long-form DESCRIPTION (REQ-034): its purpose, its norms, the
     * links it keeps coming back to. Beside the topic, not instead of it -- the
     * topic is the one line in the header, and a description written into that
     * column would either overflow the header or be cut to fit it.
     *
     * NULL and '' both mean "none", as they do for the topic. It is fetched on
     * its own frame rather than carried on the channel list (ARCH-93): the list
     * is one frame for every channel, and text this long on each entry is what
     * would make a large workspace's list stop fitting. */
    "ALTER TABLE channels ADD COLUMN description TEXT;";

static const char MIGRATION_0047[] =
    /* A credential's VERSION (AUTH.md §2): a sign-in checks a password on the
     * auth pool, away from the writer, and the session is minted only if the
     * credential it checked is still the stored one. A version answers that, and
     * it is drawn from one counter that only rises, so no credential written
     * later -- a changed password, or an account deleted and another given its
     * id -- can ever carry a version seen before. Rows until now are 0, which no
     * later write is given. */
    "ALTER TABLE local_credentials ADD COLUMN version INTEGER NOT NULL DEFAULT 0;"
    "CREATE TABLE credential_version_seq ("
    "  id   INTEGER PRIMARY KEY CHECK (id = 1),"
    "  next INTEGER NOT NULL"
    ");"
    "INSERT INTO credential_version_seq(id, next) VALUES (1, 1);";

static const char MIGRATION_0048[] =
    /* User groups (REQ-307-309, ARCH-114): a named set of people with an
     * @handle, which a message can mention and a channel can take as a member.
     *
     * A group in a channel is a REFERENCE: the channel records the group, and
     * its members are in the channel through it for as long as both hold. What
     * every query already reads -- channel_members -- stays the effective
     * membership, kept equal to "added directly, or in a group the channel
     * has" by one function (membership_sync), so no access check, fan-out or
     * push query needs to know groups exist. `direct` is the first half of that
     * rule; every row until now was added directly.
     *
     * A handle is compared without case, like a channel name. The rule that it
     * is nobody's display name either is the writer's to keep (it spans two
     * tables). A mention that came from a group is one row per member it
     * reached, with the group beside it, so the push, badge and feed queries
     * count it exactly as a personal mention. */
    "ALTER TABLE channel_members ADD COLUMN direct INTEGER NOT NULL DEFAULT 1 CHECK (direct IN (0,1));"
    "CREATE TABLE user_groups ("
    "  id            INTEGER PRIMARY KEY,"
    "  handle        TEXT NOT NULL,"
    "  name          TEXT NOT NULL,"
    "  description   TEXT,"
    "  created_by    INTEGER REFERENCES users(id),"
    "  created_at_ms INTEGER NOT NULL"
    ");"
    "CREATE UNIQUE INDEX idx_user_groups_handle ON user_groups(lower(handle));"
    "CREATE TABLE user_group_members ("
    "  group_id    INTEGER NOT NULL REFERENCES user_groups(id),"
    "  user_id     INTEGER NOT NULL REFERENCES users(id),"
    "  added_at_ms INTEGER NOT NULL,"
    "  PRIMARY KEY (group_id, user_id)"
    ");"
    "CREATE INDEX idx_user_group_members_user ON user_group_members(user_id);"
    "CREATE TABLE channel_groups ("
    "  channel_id  INTEGER NOT NULL REFERENCES channels(id),"
    "  group_id    INTEGER NOT NULL REFERENCES user_groups(id),"
    "  added_by    INTEGER REFERENCES users(id),"
    "  added_at_ms INTEGER NOT NULL,"
    "  PRIMARY KEY (channel_id, group_id)"
    ");"
    "CREATE INDEX idx_channel_groups_group ON channel_groups(group_id);"
    "ALTER TABLE mentions ADD COLUMN group_id INTEGER REFERENCES user_groups(id);";

static const char MIGRATION_0049[] =
    /* A CA-issued TLS certificate (ARCH-10, TLS.md "Certificates"). The ACME
     * account is kept with the directory it belongs to, so switching CAs makes a
     * new one rather than presenting one CA's key to another. The certificate
     * is kept with where it came from and when it runs out: a restart presents
     * it at once instead of the self-signed identity, and renews it when due.
     * Both hold a private key, like server_identity. */
    "CREATE TABLE acme_account ("
    "  id              INTEGER PRIMARY KEY CHECK (id = 1),"
    "  directory_url   TEXT NOT NULL,"
    "  account_key_pem TEXT NOT NULL,"
    "  account_url     TEXT NOT NULL,"
    "  created_at_ms   INTEGER NOT NULL"
    ");"
    "CREATE TABLE tls_certificate ("
    "  id            INTEGER PRIMARY KEY CHECK (id = 1),"
    "  source        TEXT NOT NULL,"             /* 'acme' | 'central' */
    "  names         TEXT NOT NULL,"             /* comma-separated */
    "  chain_pem     TEXT NOT NULL,"
    "  key_pem       TEXT NOT NULL,"
    "  issued_at_ms  INTEGER NOT NULL,"
    "  not_after_ms  INTEGER NOT NULL"
    ");";

static const char MIGRATION_0050[] =
    /* The daemon's issuer for its own local accounts (AUTH.md §8.10): the key
     * that signs the ID token a browser sign-in on its pages ends with, and the
     * issuer name that token carries. Made once, at first start, and kept here
     * so a restored database still verifies what it signed. A private key, like
     * server_identity. */
    "CREATE TABLE local_issuer ("
    "  id            INTEGER PRIMARY KEY CHECK (id = 1),"
    "  key_pem       TEXT NOT NULL,"
    "  issuer        TEXT NOT NULL,"
    "  created_at_ms INTEGER NOT NULL"
    ");";

static const char MIGRATION_0051[] =
    /* The daemon's critical failures, kept where it can show them to an owner or
     * admin (REQ-263): one row per failure, by what failed (`key`), raised again
     * on the same row while it holds -- `count` times, the latest words in
     * `message` -- and no longer `current` once it stops. Acknowledging records
     * who and when. At most one current row per key; bounded, oldest first,
     * as the audit log is (ARCH-79). */
    "CREATE TABLE alerts ("
    "  id         INTEGER PRIMARY KEY,"
    "  key        TEXT NOT NULL,"
    "  message    TEXT NOT NULL,"
    "  first_ms   INTEGER NOT NULL,"
    "  last_ms    INTEGER NOT NULL,"
    "  count      INTEGER NOT NULL DEFAULT 1,"
    "  current    INTEGER NOT NULL DEFAULT 1 CHECK (current IN (0,1)),"
    "  cleared_ms INTEGER,"
    "  acked_ms   INTEGER,"
    "  acked_by   INTEGER REFERENCES users(id)"
    ");"
    "CREATE UNIQUE INDEX alerts_current_key ON alerts(key) WHERE current = 1;";

static const char MIGRATION_0052[] =
    /* A delete that can be taken back (REQ-052): what a tombstone gave up -- the
     * body, the files it carried, its reactions -- held for the short while the
     * person who deleted it may restore it, then purged. Nothing is read from
     * here but a restore. */
    "CREATE TABLE deleted_holds ("
    "  message_id    INTEGER PRIMARY KEY REFERENCES messages(id),"
    "  body          TEXT,"
    "  deleted_by    INTEGER NOT NULL REFERENCES users(id),"
    "  deleted_at_ms INTEGER NOT NULL,"
    "  attach_ids    TEXT NOT NULL DEFAULT ''"
    ");"
    "CREATE TABLE deleted_hold_reactions ("
    "  message_id    INTEGER NOT NULL REFERENCES deleted_holds(message_id),"
    "  user_id       INTEGER NOT NULL,"
    "  emoji         TEXT NOT NULL,"
    "  created_at_ms INTEGER NOT NULL"
    ");"
    "CREATE INDEX deleted_hold_reactions_msg ON deleted_hold_reactions(message_id);";

static const char MIGRATION_0053[] =
    /* A local account's second step (AUTH.md §8.6, REQ-184). The TOTP secret is
     * sealed under the factor key, which is kept outside the database, with the
     * account as associated data: the database alone gives away no second
     * factor. `last_step` is the last step a code was accepted for, so a code is
     * never good twice. A recovery code is kept as a salt and the SHA-256 of
     * salt and code, and is spent once. */
    "CREATE TABLE local_totp ("
    "  user_id         INTEGER PRIMARY KEY REFERENCES users(id),"
    "  secret          BLOB NOT NULL,"
    "  confirmed_at_ms INTEGER,"
    "  last_step       INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE TABLE local_recovery ("
    "  id         INTEGER PRIMARY KEY,"
    "  user_id    INTEGER NOT NULL REFERENCES users(id),"
    "  code_hash  BLOB NOT NULL,"
    "  used_at_ms INTEGER"
    ");"
    "CREATE INDEX local_recovery_user ON local_recovery(user_id);";

static const char MIGRATION_0054[] =
    /* An administrator's reset of a local account (AUTH.md §2): a one-time link,
     * kept as the SHA-256 of its token, good for a day, spent once; whether it
     * also turns the account's second step off. */
    "CREATE TABLE credential_resets ("
    "  token_hash     BLOB PRIMARY KEY,"
    "  user_id        INTEGER NOT NULL REFERENCES users(id),"
    "  created_by     INTEGER NOT NULL REFERENCES users(id),"
    "  created_at_ms  INTEGER NOT NULL,"
    "  expires_at_ms  INTEGER NOT NULL,"
    "  consumed_at_ms INTEGER,"
    "  clear_factors  INTEGER NOT NULL DEFAULT 0 CHECK (clear_factors IN (0,1))"
    ");";

static const char MIGRATION_0055[] =
    /* Passkeys, as a second step (AUTH.md §8.6): the credential's id, its COSE
     * public key and its signature counter, named by its person. A passkey is
     * bound to the workspace's address -- its relying party -- so one made
     * before a rename does not answer after it. */
    "CREATE TABLE webauthn_credentials ("
    "  id              INTEGER PRIMARY KEY,"
    "  user_id         INTEGER NOT NULL REFERENCES users(id),"
    "  cred_id         BLOB NOT NULL UNIQUE,"
    "  cose_key        BLOB NOT NULL,"
    "  sign_count      INTEGER NOT NULL DEFAULT 0,"
    "  rp_id           TEXT NOT NULL,"
    "  name            TEXT NOT NULL DEFAULT '',"
    "  created_at_ms   INTEGER NOT NULL,"
    "  last_used_at_ms INTEGER"
    ");"
    "CREATE INDEX webauthn_credentials_user ON webauthn_credentials(user_id);";

static const char MIGRATION_0065[] =
    /* Polls (REQ-225, ARCH-119): a poll is a message whose body is its question,
     * so it goes wherever a message goes and an edit corrects the question but
     * cannot reach the options. One row per poll, keyed on the message as an
     * action is; its options and the votes cast fixed beside it. Every table
     * carries message_id and references messages(id) directly, not polls, so
     * the purge of a closed encrypted DM, which clears each table holding a
     * message_id in creation order, never meets a row it must delete first.
     *
     * close_at_ms NULL: the poll never closes. A vote is a row per option
     * picked; single choice is the writer replacing a voter's rows, since the
     * key has to admit the multiple-choice case. An anonymous poll still keeps
     * who voted -- one vote each needs it -- and simply never sends it. */
    "CREATE TABLE polls ("
    "  message_id    INTEGER PRIMARY KEY REFERENCES messages(id),"
    "  channel_id    INTEGER NOT NULL REFERENCES channels(id),"
    "  multi         INTEGER NOT NULL DEFAULT 0,"
    "  anonymous     INTEGER NOT NULL DEFAULT 0,"
    "  close_at_ms   INTEGER,"
    "  created_at_ms INTEGER NOT NULL"
    ");"
    "CREATE TABLE poll_options ("
    "  message_id INTEGER NOT NULL REFERENCES messages(id),"
    "  idx        INTEGER NOT NULL,"
    "  label      TEXT NOT NULL,"
    "  PRIMARY KEY (message_id, idx)"
    ");"
    "CREATE TABLE poll_votes ("
    "  message_id  INTEGER NOT NULL REFERENCES messages(id),"
    "  user_id     INTEGER NOT NULL REFERENCES users(id),"
    "  idx         INTEGER NOT NULL,"
    "  voted_at_ms INTEGER NOT NULL,"
    "  PRIMARY KEY (message_id, user_id, idx)"
    ");"
    "CREATE INDEX poll_votes_option ON poll_votes(message_id, idx);";

static const char MIGRATION_0066[] =
    /* The workspace's own sender (OPENCHIME_WELCOME_MESSAGE): a user row that
     * posts what the workspace says, so author joins, permalinks and exports
     * work unchanged. Made the first time it is needed, not here: a row made
     * now would take id 1 in a new workspace from its first person. It has no
     * credential and no identity, so nothing signs in as it, and every list
     * of people leaves it out. */
    "ALTER TABLE users ADD COLUMN is_system INTEGER NOT NULL DEFAULT 0 CHECK (is_system IN (0,1));";

static const char MIGRATION_0067[] =
    /* Whether a member set their own quiet hours (REQ-136), stored rather than
     * inferred: one who never did follows the workspace's default
     * (OPENCHIME_DEFAULT_QUIET_HOURS), and "off" chosen on purpose is not the
     * same as never having chosen. A schedule set before this is their own. */
    "ALTER TABLE users ADD COLUMN dnd_own INTEGER NOT NULL DEFAULT 0 CHECK (dnd_own IN (0,1));"
    "UPDATE users SET dnd_own = 1 WHERE dnd_mode <> 0;";

static const char MIGRATION_0068[] =
    /* Read receipts as a choice (REQ-090): whether this person shares their
     * read position, and since when, so that a read from before they shared
     * -- or from while the workspace had receipts off (-1, until it is on
     * again) -- is never shown to anyone. */
    "ALTER TABLE users ADD COLUMN share_receipts INTEGER NOT NULL DEFAULT 1 CHECK (share_receipts IN (0,1));"
    "ALTER TABLE users ADD COLUMN receipts_since_ms INTEGER NOT NULL DEFAULT 0;";

static const char MIGRATION_0070[] =
    /* Collapsed messages: the messages a person has folded away, kept for them
     * on every device, as saved items are (saved_items, 0005) -- a set per
     * person, keyed on (user, message), which a client setting would grow
     * without bound. A message's rows go with it when it is deleted. */
    "CREATE TABLE collapsed_messages ("
    "  user_id       INTEGER NOT NULL REFERENCES users(id),"
    "  message_id    INTEGER NOT NULL REFERENCES messages(id),"
    "  created_at_ms INTEGER NOT NULL,"
    "  PRIMARY KEY (user_id, message_id)"
    ");";

static const char MIGRATION_0073[] =
    /* A thread reply also posted to the channel's main scroll (REQ-062): one
     * row, flagged, never copied. The main scroll's queries take
     * `parent_id IS NULL OR also_channel=1`. Every row before this reads 0. */
    "ALTER TABLE messages ADD COLUMN also_channel INTEGER NOT NULL DEFAULT 0;";

static const char MIGRATION_0074[] =
    /* Follow every thread in a conversation (REQ-282): a per-person,
     * per-conversation preference beside the level and mute. Every row before
     * this reads 0. */
    "ALTER TABLE notification_prefs ADD COLUMN follow_threads INTEGER NOT NULL DEFAULT 0;";

static const char MIGRATION_0071[] =
    /* What kind of principal a user row is. Every row so far is a person
     * ('human'). A web visitor ('visitor') is a row with subject
     * visitor:<opaque>: outside the user cap, absent from the roster, and
     * reaching nothing but its own conversation. 'agent' and 'bot' are allowed
     * now, though nothing creates them yet, because SQLite cannot widen a CHECK
     * without rebuilding users. */
    "ALTER TABLE users ADD COLUMN kind TEXT NOT NULL DEFAULT 'human' "
    "  CHECK (kind IN ('human','agent','bot','visitor'));";

static const char MIGRATION_0072[] =
    /* Search leaves out what a spoiler hides, for everyone, its author too
     * (MARKDOWN.md §1d): the index holds oc_unspoiled(body), the body with each
     * spoiler's hidden text removed, so a word that appears only inside one finds
     * nothing and a guess cannot be confirmed. The triggers index that instead of
     * the body; an FTS5 'delete' must be given what was indexed, so it is given
     * the same. Then each existing message that may hold a spoiler is indexed
     * again: its entry was the whole body, which is what its 'delete' is given.
     * A body without one is unchanged by oc_unspoiled, so the cheap test that
     * picks them may pick too many but never too few. */
    "DROP TRIGGER messages_fts_ai;"
    "DROP TRIGGER messages_fts_ad;"
    "DROP TRIGGER messages_fts_au;"
    "CREATE TRIGGER messages_fts_ai AFTER INSERT ON messages"
    "  WHEN (SELECT e2e FROM channels WHERE id=new.channel_id) IS NOT 1 BEGIN"
    "  INSERT INTO messages_fts(rowid, body) VALUES (new.id, oc_unspoiled(new.body));"
    "END;"
    "CREATE TRIGGER messages_fts_ad AFTER DELETE ON messages"
    "  WHEN (SELECT e2e FROM channels WHERE id=old.channel_id) IS NOT 1 BEGIN"
    "  INSERT INTO messages_fts(messages_fts, rowid, body) VALUES('delete', old.id, oc_unspoiled(old.body));"
    "END;"
    "CREATE TRIGGER messages_fts_au AFTER UPDATE ON messages"
    "  WHEN (SELECT e2e FROM channels WHERE id=new.channel_id) IS NOT 1 BEGIN"
    "  INSERT INTO messages_fts(messages_fts, rowid, body) VALUES('delete', old.id, oc_unspoiled(old.body));"
    "  INSERT INTO messages_fts(rowid, body) VALUES (new.id, oc_unspoiled(new.body));"
    "END;"
    "CREATE TEMP TABLE spoiler_reindex AS"
    "  SELECT m.id, m.body FROM messages m"
    "   WHERE m.body IS NOT NULL"
    "     AND (instr(m.body, '>!') > 0 OR instr(m.body, '```spoiler') > 0)"
    "     AND (SELECT e2e FROM channels WHERE id=m.channel_id) IS NOT 1;"
    "INSERT INTO messages_fts(messages_fts, rowid, body)"
    "  SELECT 'delete', id, body FROM spoiler_reindex;"
    "INSERT INTO messages_fts(rowid, body)"
    "  SELECT id, oc_unspoiled(body) FROM spoiler_reindex;"
    "DROP TABLE spoiler_reindex;";

static const char MIGRATION_0075[] =
    /* Reminders on saved items (REQ-283): when to remind, and when it fired, so
     * it fires once. Setting a new time clears reminded_at_ms; clearing the
     * reminder clears both. The index holds only reminders still to fire, which
     * is what the scheduled tick reads. */
    "ALTER TABLE saved_items ADD COLUMN remind_at_ms INTEGER;"
    "ALTER TABLE saved_items ADD COLUMN reminded_at_ms INTEGER;"
    "CREATE INDEX idx_saved_remind ON saved_items(remind_at_ms) "
    "  WHERE remind_at_ms IS NOT NULL AND reminded_at_ms IS NULL;";

static const char MIGRATION_0076[] =
    /* Usage (REQ-043): the days a member was active, one row a member a day,
     * `day` being days since the epoch in UTC. A row is added the first time in
     * a day the member signs in or uses a session; it holds nothing they wrote,
     * and is all the daily and weekly active-member figures need. */
    "CREATE TABLE user_active_days ("
    "  user_id INTEGER NOT NULL REFERENCES users(id),"
    "  day     INTEGER NOT NULL,"
    "  PRIMARY KEY (user_id, day)"
    ") WITHOUT ROWID;"
    "CREATE INDEX user_active_days_day ON user_active_days(day);";

static const char MIGRATION_0077[] =
    /* Muted people: whom each person has chosen to stop hearing from. Their
     * messages, replies, reactions and mentions notify that person nowhere and
     * count as unread for them nowhere; the muted person is told nothing. A set
     * per person, as priority_people (0035) is, the other list about WHO. */
    "CREATE TABLE muted_users ("
    "  user_id       INTEGER NOT NULL REFERENCES users(id),"
    "  muted_id      INTEGER NOT NULL REFERENCES users(id),"
    "  created_at_ms INTEGER NOT NULL,"
    "  PRIMARY KEY (user_id, muted_id)"
    ") WITHOUT ROWID;";

static const char MIGRATION_0078[] =
    /* Snippets (REQ-226): an attachment of media kind 2, with a title and an
     * optional language beside a video's facts, and an index of its title and
     * first 64 KiB, keyed on the attachment, for search. The index row goes
     * when the message is deleted or the bytes are reclaimed. */
    "ALTER TABLE attachment_media ADD COLUMN title TEXT;"
    "ALTER TABLE attachment_media ADD COLUMN language TEXT;"
    "CREATE VIRTUAL TABLE snippets_fts USING fts5(title, body);";

static const char MIGRATION_0079[] =
    /* Blocks and DM privacy. A block is the blocker's alone: the blocked person
     * cannot start a direct conversation with them, and what the blocked person
     * still sends into one they share is kept for its other members but
     * withheld from the blocker -- recorded per message, so lifting the block
     * brings back nothing that was withheld. `dm_privacy` 'nobody' refuses every
     * new direct conversation naming that person. */
    "CREATE TABLE blocks ("
    "  user_id       INTEGER NOT NULL REFERENCES users(id),"
    "  blocked_id    INTEGER NOT NULL REFERENCES users(id),"
    "  created_at_ms INTEGER NOT NULL,"
    "  PRIMARY KEY (user_id, blocked_id)"
    ") WITHOUT ROWID;"
    "CREATE TABLE withheld_messages ("
    "  user_id    INTEGER NOT NULL REFERENCES users(id),"
    "  message_id INTEGER NOT NULL REFERENCES messages(id),"
    "  PRIMARY KEY (user_id, message_id)"
    ") WITHOUT ROWID;"
    "ALTER TABLE users ADD COLUMN dm_privacy TEXT NOT NULL DEFAULT 'anyone' "
    "  CHECK (dm_privacy IN ('anyone','nobody'));";

static const char MIGRATION_0080[] =
    /* A workspace's own profile fields -- department, location, manager --
     * defined by its owners and admins, at most 20, each plain text or a link;
     * and each person's value for each, at most 200 bytes. A field's values go
     * with it when it is deleted. */
    "CREATE TABLE profile_fields ("
    "  id            INTEGER PRIMARY KEY,"
    "  label         TEXT NOT NULL,"
    "  kind          TEXT NOT NULL CHECK (kind IN ('text','link')),"
    "  position      INTEGER NOT NULL,"
    "  created_at_ms INTEGER NOT NULL"
    ");"
    "CREATE TABLE profile_field_values ("
    "  user_id  INTEGER NOT NULL REFERENCES users(id),"
    "  field_id INTEGER NOT NULL REFERENCES profile_fields(id),"
    "  value    TEXT NOT NULL,"
    "  PRIMARY KEY (user_id, field_id)"
    ") WITHOUT ROWID;";

static const char MIGRATION_0081[] =
    /* Out of office: a span and a message, apart from the custom status. Stored
     * as given; whether it is in force (start <= now < end) is decided by
     * whoever reads it, so nothing has to fire when it ends. */
    "ALTER TABLE users ADD COLUMN ooo_start_ms INTEGER NOT NULL DEFAULT 0;"
    "ALTER TABLE users ADD COLUMN ooo_end_ms INTEGER NOT NULL DEFAULT 0;"
    "ALTER TABLE users ADD COLUMN ooo_message TEXT NOT NULL DEFAULT '';";

static const char MIGRATION_0082[] =
    /* A channel's creator (NULL for every channel made before this, and for a
     * DM), and its managers: members who may rename, archive and unarchive it,
     * beside the workspace's owners and admins. The creator is the first; any
     * manager, admin or owner names and removes others. Leaving the channel ends
     * the role. A channel may have none. */
    "ALTER TABLE channels ADD COLUMN created_by INTEGER REFERENCES users(id);"
    "CREATE TABLE channel_managers ("
    "  channel_id    INTEGER NOT NULL REFERENCES channels(id),"
    "  user_id       INTEGER NOT NULL REFERENCES users(id),"
    "  granted_by    INTEGER REFERENCES users(id),"
    "  granted_at_ms INTEGER NOT NULL,"
    "  PRIMARY KEY (channel_id, user_id)"
    ") WITHOUT ROWID;";

static const char MIGRATION_0083[] =
    /* A custom emoji's old names (REQ-072). A rename keeps the old shortcode as
     * an alias of the same image, so the messages and reactions that used it
     * still show it; an alias holds its name against a new emoji. Aliases
     * follow their emoji through a later rename and go with it on a delete. */
    "CREATE TABLE custom_emoji_aliases ("
    "  alias TEXT PRIMARY KEY,"
    "  name  TEXT NOT NULL REFERENCES custom_emoji(name) ON UPDATE CASCADE ON DELETE CASCADE"
    ");"
    "CREATE INDEX custom_emoji_aliases_name ON custom_emoji_aliases(name);";

/* 0084: the conversation an audit entry happened in (REQ-251), so a reader can
 * go to it: the channel for a channel's changes, and the channel a moderated
 * message is in. NULL for the rest, and for every entry written before. */
static const char MIGRATION_0084[] =
    "ALTER TABLE audit_log ADD COLUMN channel_id INTEGER;";

static const char MIGRATION_0085[] =
    /* To-do lists in messages: a list beside the message whose "/todo" body
     * made it, and its tasks in the order they were added. A task is named by
     * its place, which never changes. The rows stay when the message is
     * deleted -- every read requires a message that stands -- so a restore
     * brings the list back as it was. Both tables reference messages(id)
     * directly, as the poll tables do, so a channel's purge can clear them in
     * any order. */
    "CREATE TABLE todo_lists ("
    "  message_id    INTEGER PRIMARY KEY REFERENCES messages(id),"
    "  channel_id    INTEGER NOT NULL REFERENCES channels(id),"
    "  author_id     INTEGER NOT NULL REFERENCES users(id),"
    "  title         TEXT    NOT NULL,"
    "  created_at_ms INTEGER NOT NULL"
    ");"
    "CREATE TABLE todo_tasks ("
    "  message_id    INTEGER NOT NULL REFERENCES messages(id),"
    "  idx           INTEGER NOT NULL,"
    "  name          TEXT    NOT NULL,"
    "  description   TEXT    NOT NULL DEFAULT '',"
    "  done          INTEGER NOT NULL DEFAULT 0 CHECK (done IN (0,1)),"
    "  done_by       INTEGER REFERENCES users(id),"
    "  done_at_ms    INTEGER,"
    "  PRIMARY KEY (message_id, idx),"
    "  UNIQUE (message_id, name)"
    ");";

static const char MIGRATION_0056[] =
    /* Actions (REQ-058, ARCH-115): a message that begins "/me" describes what its
     * author is doing, and the daemon records that as its own object beside the
     * message, whose body stays what was typed. One row per message, keyed on
     * it, as a forward is. actor_name is a webhook's label; NULL means the
     * actor's current name, so a rename follows. text_start and text_len are
     * BYTES into the body.
     *
     * The backfill states libs/octext/src/oct/action.c's rule in SQL -- "/me", one or more
     * spaces, then a byte that is not whitespace -- and a test holds the two to
     * the same answers. A body is stored as a blob by most writers and as text
     * by some, and a blob never equals a text literal, so each is read as text
     * first. Spaces are single bytes, so counting characters across the run of
     * them counts bytes; the lengths are taken as blobs. A call event (kind 1)
     * is never an action, and a tombstone has no body. */
    "CREATE TABLE actions ("
    "  message_id    INTEGER PRIMARY KEY REFERENCES messages(id),"
    "  channel_id    INTEGER NOT NULL REFERENCES channels(id),"
    "  actor_id      INTEGER NOT NULL REFERENCES users(id),"
    "  actor_name    TEXT,"
    "  text_start    INTEGER NOT NULL,"
    "  text_len      INTEGER NOT NULL,"
    "  created_at_ms INTEGER NOT NULL"
    ");"
    "INSERT INTO actions(message_id, channel_id, actor_id, actor_name, text_start, text_len, created_at_ms)"
    "  SELECT id, channel_id, author_id, NULLIF(author_name, ''), s, length(CAST(b AS BLOB)) - s, created_at_ms"
    "  FROM (SELECT id, channel_id, author_id, author_name, b, created_at_ms,"
    "               3 + length(substr(b, 4)) - length(ltrim(substr(b, 4), ' ')) AS s,"
    "               substr(ltrim(substr(b, 4), ' '), 1, 1) AS first"
    "        FROM (SELECT *, CAST(body AS TEXT) AS b FROM messages"
    "              WHERE kind = 0 AND body IS NOT NULL)"
    "        WHERE substr(b, 1, 4) = '/me ')"
    "  WHERE first <> '' AND first NOT IN (char(9), char(10), char(13));"
    /* A forward of an action says so, and its excerpt is the action's text, so
     * the card can read "<name> <text>". The excerpt is the snapshot of the
     * source's opening bytes, so the rule is asked of the excerpt itself. */
    "ALTER TABLE forwards ADD COLUMN src_action INTEGER NOT NULL DEFAULT 0 CHECK (src_action IN (0,1));"
    "UPDATE forwards SET src_action = 1,"
    "    excerpt = substr(CAST(excerpt AS TEXT),"
    "                     4 + length(substr(CAST(excerpt AS TEXT), 4))"
    "                       - length(ltrim(substr(CAST(excerpt AS TEXT), 4), ' ')))"
    "  WHERE substr(CAST(excerpt AS TEXT), 1, 4) = '/me '"
    "    AND substr(ltrim(substr(CAST(excerpt AS TEXT), 4), ' '), 1, 1) NOT IN ('', char(9), char(10), char(13));";

static const char MIGRATION_0057[] =
    /* Channel and DM summaries (REQ-310, ARCH-116, docs/details/SUMMARIES.md). A summary
     * is a tree: chunk summaries of whole messages, a thread's summary over its
     * chunks when it is too big for one, sections over a long list of children,
     * and the summary of a period on top. Every node lists what it was built
     * from in summary_inputs -- a message (with its edited-at stamp at build
     * time, so a late result after an edit is refused) or another node -- so a
     * change to a message deletes exactly the nodes built on it, up the tree.
     * `ikey` names a node's inputs, so the same chunk is found again rather than
     * rebuilt; `version` names the model, prompts and constants it was built
     * with. body is the stored JSON (SUMMARIES.md §3). An id is never reused,
     * so a client can tell a rebuilt summary from the one it holds. */
    "CREATE TABLE summary_nodes ("
    "  id             INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  channel_id     INTEGER NOT NULL,"
    "  kind           INTEGER NOT NULL CHECK (kind IN (0,1,2,3)),"
    "  ikey           TEXT NOT NULL,"
    "  root_id        INTEGER,"
    "  first_msg_id   INTEGER,"
    "  last_msg_id    INTEGER,"
    "  start_ms       INTEGER NOT NULL,"
    "  end_ms         INTEGER NOT NULL,"
    "  tz_offset_min  INTEGER NOT NULL DEFAULT 0,"
    "  version        TEXT NOT NULL,"
    "  body           BLOB NOT NULL,"
    "  tokens_in      INTEGER NOT NULL DEFAULT 0,"
    "  cpu_ms         INTEGER NOT NULL DEFAULT 0,"
    "  created_at_ms  INTEGER NOT NULL"
    ");"
    "CREATE INDEX idx_sum_nodes_ikey ON summary_nodes(ikey, version);"
    "CREATE INDEX idx_sum_nodes_period ON summary_nodes(channel_id, kind, start_ms, end_ms, tz_offset_min);"
    "CREATE TABLE summary_inputs ("
    "  parent_id    INTEGER NOT NULL REFERENCES summary_nodes(id) ON DELETE CASCADE,"
    "  ord          INTEGER NOT NULL,"
    "  child_kind   INTEGER NOT NULL CHECK (child_kind IN (0,1)),"
    "  child_id     INTEGER NOT NULL,"
    "  child_stamp  INTEGER NOT NULL DEFAULT 0,"
    "  PRIMARY KEY (parent_id, ord)"
    ");"
    "CREATE INDEX idx_sum_inputs_child ON summary_inputs(child_kind, child_id);";

static const char MIGRATION_0058[] =
    /* The summaries someone is waiting on (REQ-311, SUMMARIES.md §5): the
     * worker's queue, kept where it can be seen. A row is a SUMMARIZE with no
     * stored answer -- `queued` until the worker takes it, `running` while it
     * is made -- and is deleted when it is answered or its connection closes.
     * Connection ids belong to one run of the daemon, so every row is deleted
     * at start. Its order is `id`: requests are made in the order they came. */
    "CREATE TABLE summary_requests ("
    "  id             INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  conn_id        INTEGER NOT NULL,"
    "  req_id         INTEGER NOT NULL,"
    "  user_id        INTEGER NOT NULL,"
    "  channel_id     INTEGER NOT NULL,"
    "  start_ms       INTEGER NOT NULL,"
    "  end_ms         INTEGER NOT NULL,"
    "  tz_offset_min  INTEGER NOT NULL DEFAULT 0,"
    "  state          TEXT NOT NULL DEFAULT 'queued' CHECK (state IN ('queued','running')),"
    "  created_at_ms  INTEGER NOT NULL,"
    "  started_at_ms  INTEGER"
    ");"
    "CREATE INDEX idx_sum_requests_conn ON summary_requests(conn_id);";

/* 0060: nothing to the schema. The step marks the point from which the writer
 * indexes mentions for messages that have none (dbwriter's index_mentions at
 * start): a workspace loaded from a Slack export (as the summary evaluation did, docs/details/SUMMARIES.md) holds its
 * messages but no `mentions` rows, so the server's unread count, which reads
 * that table, said 0 where the client, which reads the text, counted the
 * @channel and @name lines. A database that is already past this step has had
 * its messages scanned once. */
static const char MIGRATION_0060[] = "SELECT 1;";

/* 0061: an invite that more than one person may redeem (REQ-026, a shareable
 * link). `uses` is how many may: 1 as every invite was, N, or 0 for no limit;
 * `used` counts the redemptions taken. `consumed_at_ms` is still set when the
 * last use is taken, so the outstanding list and a revoke keep their meaning.
 * Every existing row is a single-use invite, which the defaults say. */
static const char MIGRATION_0061[] =
    "ALTER TABLE invites ADD COLUMN uses INTEGER NOT NULL DEFAULT 1;"
    "ALTER TABLE invites ADD COLUMN used INTEGER NOT NULL DEFAULT 0;";

/* 0062: passwords are Argon2id (AUTH.md §2). Each hash is stored beside its
 * settings (`kdf`, "argon2id$v=19$m=…,t=…,p=…") instead of a PBKDF2 count.
 * There are no deployments to carry over: a PBKDF2 credential is deleted, and
 * its account sets a password again by a reset link (RESET_CREDENTIAL). */
static const char MIGRATION_0062[] =
    "DELETE FROM local_credentials;"
    "ALTER TABLE local_credentials ADD COLUMN kdf TEXT NOT NULL DEFAULT '';"
    "ALTER TABLE local_credentials DROP COLUMN iterations;";

/* 0063: a DM encrypted end to end (PRIVATE-DM.md). `e2e` marks it; its
 * message bodies are ciphertext the daemon cannot read, so full-text search
 * leaves them out: the triggers index, and unindex, only rows of a channel
 * without the mark. The mark never changes on a channel, so the two always
 * agree about which rows the index holds. */
static const char MIGRATION_0063[] =
    "ALTER TABLE channels ADD COLUMN e2e INTEGER NOT NULL DEFAULT 0;"
    "DROP TRIGGER messages_fts_ai;"
    "DROP TRIGGER messages_fts_ad;"
    "DROP TRIGGER messages_fts_au;"
    "CREATE TRIGGER messages_fts_ai AFTER INSERT ON messages"
    "  WHEN (SELECT e2e FROM channels WHERE id=new.channel_id) IS NOT 1 BEGIN"
    "  INSERT INTO messages_fts(rowid, body) VALUES (new.id, new.body);"
    "END;"
    "CREATE TRIGGER messages_fts_ad AFTER DELETE ON messages"
    "  WHEN (SELECT e2e FROM channels WHERE id=old.channel_id) IS NOT 1 BEGIN"
    "  INSERT INTO messages_fts(messages_fts, rowid, body) VALUES('delete', old.id, old.body);"
    "END;"
    "CREATE TRIGGER messages_fts_au AFTER UPDATE ON messages"
    "  WHEN (SELECT e2e FROM channels WHERE id=new.channel_id) IS NOT 1 BEGIN"
    "  INSERT INTO messages_fts(messages_fts, rowid, body) VALUES('delete', old.id, old.body);"
    "  INSERT INTO messages_fts(rowid, body) VALUES (new.id, new.body);"
    "END;";

/* The identity's tables (ARCH-66b), each IF NOT EXISTS: made by 0064, and made
 * again at every start (ocd_migrate) for an identity that is new or was lost
 * while its database was already past 0064, so the identity is always there to
 * fill. */
#define IDENTITY_TABLES \
    "CREATE TABLE IF NOT EXISTS ident.server_identity (" \
    "  id            INTEGER PRIMARY KEY CHECK (id = 1)," \
    "  cert_pem      TEXT NOT NULL," \
    "  key_pem       TEXT NOT NULL," \
    "  created_at_ms INTEGER NOT NULL" \
    ");" \
    "CREATE TABLE IF NOT EXISTS ident.enrollment (" \
    "  id              INTEGER PRIMARY KEY CHECK (id = 1)," \
    "  privkey_pem     TEXT NOT NULL," \
    "  audience        TEXT NOT NULL," \
    "  state           TEXT NOT NULL," \
    "  activated_at_ms INTEGER," \
    "  created_at_ms   INTEGER NOT NULL" \
    ");" \
    "CREATE TABLE IF NOT EXISTS ident.acme_account (" \
    "  id              INTEGER PRIMARY KEY CHECK (id = 1)," \
    "  directory_url   TEXT NOT NULL," \
    "  account_key_pem TEXT NOT NULL," \
    "  account_url     TEXT NOT NULL," \
    "  created_at_ms   INTEGER NOT NULL" \
    ");" \
    "CREATE TABLE IF NOT EXISTS ident.tls_certificate (" \
    "  id            INTEGER PRIMARY KEY CHECK (id = 1)," \
    "  source        TEXT NOT NULL," \
    "  names         TEXT NOT NULL," \
    "  chain_pem     TEXT NOT NULL," \
    "  key_pem       TEXT NOT NULL," \
    "  issued_at_ms  INTEGER NOT NULL," \
    "  not_after_ms  INTEGER NOT NULL" \
    ");" \
    "CREATE TABLE IF NOT EXISTS ident.local_issuer (" \
    "  id            INTEGER PRIMARY KEY CHECK (id = 1)," \
    "  key_pem       TEXT NOT NULL," \
    "  issuer        TEXT NOT NULL," \
    "  created_at_ms INTEGER NOT NULL" \
    ");" \
    "CREATE TABLE IF NOT EXISTS ident.factor_key (" \
    "  id            INTEGER PRIMARY KEY CHECK (id = 1)," \
    "  key           BLOB NOT NULL CHECK (length(key) = 32)," \
    "  created_at_ms INTEGER NOT NULL" \
    ");"

/* The identity's rows copied from the data into an identity that has none of
 * each: by 0064, and by ocd_migrate just before it, committed on its own. */
#define IDENTITY_TAKE \
    "INSERT INTO ident.server_identity SELECT * FROM main.server_identity" \
    "  WHERE NOT EXISTS (SELECT 1 FROM ident.server_identity);" \
    "INSERT INTO ident.enrollment SELECT * FROM main.enrollment" \
    "  WHERE NOT EXISTS (SELECT 1 FROM ident.enrollment);" \
    "INSERT INTO ident.acme_account SELECT * FROM main.acme_account" \
    "  WHERE NOT EXISTS (SELECT 1 FROM ident.acme_account);" \
    "INSERT INTO ident.tls_certificate SELECT * FROM main.tls_certificate" \
    "  WHERE NOT EXISTS (SELECT 1 FROM ident.tls_certificate);" \
    "INSERT INTO ident.local_issuer SELECT * FROM main.local_issuer" \
    "  WHERE NOT EXISTS (SELECT 1 FROM ident.local_issuer);"

static const char MIGRATION_0064[] =
    /* The box's identity leaves the database for one of its own (ARCH-66b): the
     * self-signed certificate, the CA-issued certificate and its ACME account,
     * the enrollment with central, the local issuer, and the factor key that
     * seals second steps (AUTH.md §8.6). `ident` is identity/identity.db beside
     * the database, attached before migrating, and replicated on its own
     * (ARCH-3), so the data can be reset or restored while the identity stays.
     * Rows are copied only into an empty identity: a database begun again
     * beside an identity kept from before takes that identity, not its own new
     * one. */
    IDENTITY_TABLES
    IDENTITY_TAKE
    "DROP TABLE main.server_identity;"
    "DROP TABLE main.enrollment;"
    "DROP TABLE main.acme_account;"
    "DROP TABLE main.tls_certificate;"
    "DROP TABLE main.local_issuer;";

static const char MIGRATION_0059[] =
    /* A summary is its asker's, not their connection's (REQ-311, SUMMARIES.md
     * §5). The queue is made again -- its rows were only ever a run's -- with
     * `conn_id` the connection watching the request, 0 when none is (it closed,
     * or its person asked to be told instead); a row now outlives its
     * connection and the daemon, and is deleted when answered or cancelled.
     * `scope` is the span asked for, so asking again joins the request. */
    "DROP TABLE summary_requests;"
    "CREATE TABLE summary_requests ("
    "  id             INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  conn_id        INTEGER NOT NULL DEFAULT 0,"
    "  req_id         INTEGER NOT NULL DEFAULT 0,"
    "  user_id        INTEGER NOT NULL,"
    "  channel_id     INTEGER NOT NULL,"
    "  scope          INTEGER NOT NULL DEFAULT 2,"
    "  start_ms       INTEGER NOT NULL,"
    "  end_ms         INTEGER NOT NULL,"
    "  tz_offset_min  INTEGER NOT NULL DEFAULT 0,"
    "  state          TEXT NOT NULL DEFAULT 'queued' CHECK (state IN ('queued','running')),"
    "  created_at_ms  INTEGER NOT NULL,"
    "  started_at_ms  INTEGER"
    ");"
    "CREATE INDEX idx_sum_requests_conn ON summary_requests(conn_id);"
    "CREATE INDEX idx_sum_requests_user ON summary_requests(user_id);"
    /* What a summary made while its asker was not watching left for them: the
     * summary as it was sent (`body`, the client body), or why it was not made
     * (`reason`). Told on every connection they have and again at sign-in
     * until seen; deleted a day after it was seen. */
    "CREATE TABLE summary_notices ("
    "  id             INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  user_id        INTEGER NOT NULL,"
    "  channel_id     INTEGER NOT NULL,"
    "  scope          INTEGER NOT NULL,"
    "  start_ms       INTEGER NOT NULL,"
    "  end_ms         INTEGER NOT NULL,"
    "  tz_offset_min  INTEGER NOT NULL DEFAULT 0,"
    "  status         INTEGER NOT NULL,"
    "  body           TEXT,"
    "  reason         TEXT,"
    "  made_at_ms     INTEGER NOT NULL,"
    "  seen_at_ms     INTEGER"
    ");"
    "CREATE INDEX idx_sum_notices_user ON summary_notices(user_id, seen_at_ms);";

static const char MIGRATION_0069[] =
    /* When an invitation was made, so INVITE_LIST can say (PROTOCOL.md §5.8).
     * Nullable, with no default: a row made before this has no recorded time,
     * and none is invented for it; INVITE_LIST reports it as 0. */
    "ALTER TABLE invites ADD COLUMN created_at_ms INTEGER;";


static const char MIGRATION_0086[] =
    /* The export of a video message (ARCH-135): the H.264 + MP3 copies the
     * daemon has already made, so a second request for the same video is served
     * rather than transcoded again.
     *
     * `exported_video` is a CACHE, as `rendered_audio` is (0042): keyed by the
     * video's attachment and `version`, which names the encoders and their
     * settings together, so a change to either makes a new copy rather than
     * serving one made differently. A row points at a blob and holds only what
     * EXPORT_INFO needs. It is reclaimable storage, taken before any attachment
     * tier and with no tombstone, least recently used first -- hence the index on
     * `last_used_ms` -- and it goes when its video goes. Losing a row costs one
     * transcode. */
    "CREATE TABLE exported_video ("
    "  attachment_id INTEGER NOT NULL REFERENCES attachments(id),"
    "  version       TEXT NOT NULL,"
    "  blob_key      TEXT NOT NULL,"
    "  bytes         INTEGER NOT NULL,"
    "  duration_ms   INTEGER NOT NULL,"
    "  created_at_ms INTEGER NOT NULL,"
    "  last_used_ms  INTEGER NOT NULL,"
    "  PRIMARY KEY (attachment_id, version)"
    ") WITHOUT ROWID;"
    "CREATE INDEX exported_video_lru ON exported_video(last_used_ms);";

static const char MIGRATION_0087[] =
    /* Calls as objects of their own (CALLS.md §1): until now a call lived only
     * in the net loop's memory and left nothing behind but a missed-call line.
     *
     * `calls` is the call: its subject, who started it, the conversation it was
     * started from (NULL for one started from Calls home; the call has no other
     * tie to it), when it started and ended, and how -- 'left' (the last person
     * left), 'ended' (ended for everyone) or 'stopped' (the daemon stopped with
     * it open). Its id is the call's id everywhere, the HPKE info included, so
     * AUTOINCREMENT: an id is never used twice. A row with no end is a call
     * running, or one the daemon stopped on, which its next start closes. */
    "CREATE TABLE calls ("
    "  id            INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  subject       TEXT NOT NULL,"
    "  starter       INTEGER NOT NULL REFERENCES users(id),"
    "  from_channel  INTEGER REFERENCES channels(id),"
    "  started_at_ms INTEGER NOT NULL,"
    "  ended_at_ms   INTEGER,"
    "  end_reason    TEXT CHECK (end_reason IN ('left','ended','stopped'))"
    ");"
    "CREATE INDEX idx_calls_open ON calls(ended_at_ms) WHERE ended_at_ms IS NULL;"
    /* A participant's stays: one row from a join to its leave. A reconnect
     * within the held seat is the same stay, so it writes nothing. */
    "CREATE TABLE call_participants ("
    "  id            INTEGER PRIMARY KEY,"
    "  call_id       INTEGER NOT NULL REFERENCES calls(id),"
    "  user_id       INTEGER NOT NULL REFERENCES users(id),"
    "  joined_at_ms  INTEGER NOT NULL,"
    "  left_at_ms    INTEGER"
    ");"
    "CREATE INDEX idx_call_parts_call ON call_participants(call_id, joined_at_ms);"
    "CREATE INDEX idx_call_parts_user ON call_participants(user_id, call_id);"
    /* Who was asked, by whom and when, and whether they said no. The starter
     * is the first invitee, asked by themself: being an invitee is what lets
     * anyone see the call, its chat, recording and transcript. */
    "CREATE TABLE call_invitees ("
    "  call_id        INTEGER NOT NULL REFERENCES calls(id),"
    "  user_id        INTEGER NOT NULL REFERENCES users(id),"
    "  invited_by     INTEGER NOT NULL REFERENCES users(id),"
    "  invited_at_ms  INTEGER NOT NULL,"
    "  declined_at_ms INTEGER,"
    "  PRIMARY KEY (call_id, user_id)"
    ") WITHOUT ROWID;"
    "CREATE INDEX idx_call_invitees_user ON call_invitees(user_id, call_id);"
    /* The timeline: cameras, shares, recording and renames, each with who and
     * when; a rename's `detail` is the new subject. */
    "CREATE TABLE call_events ("
    "  id       INTEGER PRIMARY KEY,"
    "  call_id  INTEGER NOT NULL REFERENCES calls(id),"
    "  at_ms    INTEGER NOT NULL,"
    "  user_id  INTEGER NOT NULL REFERENCES users(id),"
    "  kind     TEXT NOT NULL CHECK (kind IN ('camera_on','camera_off','share_on','share_off',"
    "                                         'record_on','record_off','subject')),"
    "  detail   TEXT"
    ");"
    "CREATE INDEX idx_call_events_call ON call_events(call_id, at_ms);"
    /* A recording: made while the Recorder is in the call ('recording'),
     * processed from its spool ('processing') into one file ('ready'), or not
     * ('failed', with why). The file is an attachment of the call's chat, so it
     * is fetched and played as a video message is. `spool` is the directory its
     * streams were kept in, under the data directory, until processing removes
     * it. */
    "CREATE TABLE call_recordings ("
    "  id            INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  call_id       INTEGER NOT NULL REFERENCES calls(id),"
    "  started_by    INTEGER NOT NULL REFERENCES users(id),"
    "  started_at_ms INTEGER NOT NULL,"
    "  stopped_at_ms INTEGER,"
    "  state         TEXT NOT NULL DEFAULT 'recording'"
    "                CHECK (state IN ('recording','processing','ready','failed')),"
    "  spool         TEXT,"
    "  attachment_id INTEGER REFERENCES attachments(id),"
    "  bytes         INTEGER,"
    "  duration_ms   INTEGER,"
    "  error         TEXT"
    ");"
    "CREATE INDEX idx_call_recs_call ON call_recordings(call_id);"
    "CREATE INDEX idx_call_recs_state ON call_recordings(state);"
    /* A call's transcript, made by the system: lines of speaker, start, end
     * (from the call's start) and text, indexed for search; a transcribed call's
     * (CALLS.md §8.5). */
    "CREATE TABLE call_transcripts ("
    "  id            INTEGER PRIMARY KEY,"
    "  call_id       INTEGER NOT NULL UNIQUE REFERENCES calls(id),"
    "  created_at_ms INTEGER NOT NULL,"
    "  language      TEXT"
    ");"
    "CREATE TABLE call_transcript_lines ("
    "  id            INTEGER PRIMARY KEY,"
    "  transcript_id INTEGER NOT NULL REFERENCES call_transcripts(id),"
    "  speaker       INTEGER REFERENCES users(id),"
    "  start_ms      INTEGER NOT NULL,"
    "  end_ms        INTEGER NOT NULL,"
    "  text          TEXT NOT NULL"
    ");"
    "CREATE INDEX idx_call_tlines ON call_transcript_lines(transcript_id, start_ms);"
    "CREATE VIRTUAL TABLE call_transcripts_fts USING fts5("
    "  text, content='call_transcript_lines', content_rowid='id');"
    "CREATE TRIGGER call_transcripts_fts_ai AFTER INSERT ON call_transcript_lines BEGIN"
    "  INSERT INTO call_transcripts_fts(rowid, text) VALUES (new.id, new.text);"
    "END;"
    "CREATE TRIGGER call_transcripts_fts_ad AFTER DELETE ON call_transcript_lines BEGIN"
    "  INSERT INTO call_transcripts_fts(call_transcripts_fts, rowid, text) VALUES('delete', old.id, old.text);"
    "END;"
    /* The call's chat is a conversation the call owns: a DM-kind channel whose
     * members are its invitees, marked with the call, and in no conversation
     * list. */
    "ALTER TABLE channels ADD COLUMN call_id INTEGER REFERENCES calls(id);"
    "CREATE UNIQUE INDEX idx_channels_call ON channels(call_id) WHERE call_id IS NOT NULL;"
    /* The one message a call started from a conversation leaves there (kind
     * OCW_MSG_KIND_CALL), naming its call. A missed-call line from before has
     * none, and reads as it always did. */
    "ALTER TABLE messages ADD COLUMN call_id INTEGER REFERENCES calls(id);"
    "CREATE INDEX idx_messages_call ON messages(call_id) WHERE call_id IS NOT NULL;";

static const char MIGRATION_0088[] =
    /* Image previews (ARCH-137): the daemon's smaller copies of an uploaded
     * JPEG, PNG or WebP, made once at upload on a transfer worker.
     *
     * `width` and `height` on `attachments` are the original's, read from its
     * header when it was previewed; NULL for anything else, and for every
     * attachment uploaded before this.
     *
     * `attachment_previews` holds one row per rung made: 1 the inline rung,
     * 2 the expanded one, each in its original's format. It is DERIVED data, as
     * `exported_video` is (0086): made again from the original, reclaimed
     * before any attachment tier, least recently served first -- hence the
     * index on `last_used_ms` -- and with no tombstone, since a client that
     * finds a rung missing shows the original instead. A row goes when its
     * attachment's bytes go. */
    "ALTER TABLE attachments ADD COLUMN width INTEGER;"
    "ALTER TABLE attachments ADD COLUMN height INTEGER;"
    "CREATE TABLE attachment_previews ("
    "  attachment_id INTEGER NOT NULL REFERENCES attachments(id),"
    "  rung          INTEGER NOT NULL,"
    "  storage_key   TEXT NOT NULL,"
    "  width         INTEGER NOT NULL,"
    "  height        INTEGER NOT NULL,"
    "  size          INTEGER NOT NULL,"
    "  mime          TEXT NOT NULL,"
    "  created_at_ms INTEGER NOT NULL,"
    "  last_used_ms  INTEGER NOT NULL,"
    "  PRIMARY KEY (attachment_id, rung)"
    ") WITHOUT ROWID;"
    "CREATE INDEX attachment_previews_lru ON attachment_previews(last_used_ms);";

static const char MIGRATION_0089[] =
    /* Which messages each read-aloud rendering was looked up for (REQ-250,
     * ARCH-111). A rendering is keyed by what was said and in whose voice, not
     * by message, so a handle worked out again when a message ages out would
     * miss one made before a rename or a change of voice. Recorded as it is
     * looked up, so the storage pass deletes every rendering a removed message
     * was spoken under. Losing a row costs only that: the rendering is then
     * left to the cache's own reclamation. */
    "CREATE TABLE rendered_audio_uses ("
    "  message_id INTEGER NOT NULL REFERENCES messages(id),"
    "  handle     BLOB NOT NULL,"
    "  PRIMARY KEY (message_id, handle)"
    ") WITHOUT ROWID;"
    "CREATE INDEX rendered_audio_uses_handle ON rendered_audio_uses(handle);";

static const char MIGRATION_0090[] =
    /* The token store for the principals that are not people (docs/details/
     * MCP.md §3.1, §10): an agent's tokens now, an app's bot
     * later, in the one table -- `users.kind` (0071) says which. A token is
     * stored as the webhook tokens are (0010): its SHA-256 alone, under a unique
     * index, so a request's lookup is one probe and the raw token is in no row.
     * `scopes` is the space-separated names from the scope catalog
     * (libs/ocwire/src/ocw/scopes.c) chosen when it was minted; `last_used_at_ms` and
     * `last_used_from` are written at most once a minute. Removing the
     * principal deletes its tokens; revoking one deletes its row. */
    "CREATE TABLE principal_tokens ("
    "  id              INTEGER PRIMARY KEY,"
    "  token_hash      BLOB NOT NULL,"
    "  user_id         INTEGER NOT NULL REFERENCES users(id),"
    "  name            TEXT NOT NULL,"
    "  scopes          TEXT NOT NULL DEFAULT '',"
    "  created_by      INTEGER NOT NULL REFERENCES users(id),"
    "  created_at_ms   INTEGER NOT NULL,"
    "  last_used_at_ms INTEGER NOT NULL DEFAULT 0,"
    "  last_used_from  TEXT NOT NULL DEFAULT ''"
    ");"
    "CREATE UNIQUE INDEX principal_tokens_hash ON principal_tokens(token_hash);"
    "CREATE INDEX principal_tokens_user ON principal_tokens(user_id);";

static const char MIGRATION_0091[] =
    /* A person's own AI clients (docs/details/AUTH.md §8.13, MCP.md §3.2): the
     * daemon as the MCP endpoint's OAuth authorization server.
     *
     * `oauth_clients` holds a client that identified itself: registered
     * (Dynamic Client Registration, `kind` 'registered', its `client_id` minted
     * here) or a Client ID Metadata Document (`kind` 'document', its `client_id`
     * the document's https URL, kept 24 hours from `fetched_at_ms`).
     * `redirect_uris` is the declared URIs, one to a line.
     *
     * `oauth_approvals` holds one authorize request until it is collected: the
     * page's own handle and the eight-letter code the person types, each as its
     * SHA-256; the request's checked parameters; and, once the person acted in
     * their app, who did, the lifetime chosen and the authorization code's
     * SHA-256, single use. `status` 0 pending, 1 approved, 2 declined, 3 used.
     *
     * `mcp_connections` holds what an approval made: the person, the client and
     * its name as approved, the lifetime chosen (`lifetime_days` 0: never ends)
     * and its end, the current refresh token's SHA-256, and when it was last
     * used and from where. Revoking sets `revoked_at_ms`; the row stays for the
     * list and the audit. `mcp_access_tokens` holds each hour-long access
     * token's SHA-256 against its connection.
     *
     * `messages.via` names the client a post came through, '' for any other. */
    "CREATE TABLE oauth_clients ("
    "  id            INTEGER PRIMARY KEY,"
    "  client_id     TEXT NOT NULL UNIQUE,"
    "  kind          TEXT NOT NULL CHECK (kind IN ('registered','document')),"
    "  name          TEXT NOT NULL,"
    "  redirect_uris TEXT NOT NULL,"
    "  created_at_ms INTEGER NOT NULL,"
    "  created_from  TEXT NOT NULL DEFAULT '',"
    "  fetched_at_ms INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE TABLE oauth_approvals ("
    "  id              INTEGER PRIMARY KEY,"
    "  request_hash    BLOB NOT NULL UNIQUE,"
    "  code_hash       BLOB NOT NULL UNIQUE,"
    "  client_id       TEXT NOT NULL,"
    "  client_name     TEXT NOT NULL,"
    "  redirect_uri    TEXT NOT NULL,"
    "  code_challenge  TEXT NOT NULL,"
    "  state           TEXT NOT NULL,"
    "  resource        TEXT NOT NULL,"
    "  created_at_ms   INTEGER NOT NULL,"
    "  expires_at_ms   INTEGER NOT NULL,"
    "  created_from    TEXT NOT NULL DEFAULT '',"
    "  status          INTEGER NOT NULL DEFAULT 0,"
    "  approved_by     INTEGER REFERENCES users(id),"
    "  lifetime_days   INTEGER NOT NULL DEFAULT 0,"
    "  auth_code_hash  BLOB,"
    "  auth_code_until INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE UNIQUE INDEX oauth_approvals_auth_code ON oauth_approvals(auth_code_hash) WHERE auth_code_hash IS NOT NULL;"
    "CREATE TABLE mcp_connections ("
    "  id              INTEGER PRIMARY KEY,"
    "  user_id         INTEGER NOT NULL REFERENCES users(id),"
    "  client_id       TEXT NOT NULL,"
    "  client_name     TEXT NOT NULL,"
    "  resource        TEXT NOT NULL,"
    "  lifetime_days   INTEGER NOT NULL DEFAULT 0,"
    "  expires_at_ms   INTEGER NOT NULL DEFAULT 0,"
    "  created_at_ms   INTEGER NOT NULL,"
    "  last_used_at_ms INTEGER NOT NULL DEFAULT 0,"
    "  last_used_from  TEXT NOT NULL DEFAULT '',"
    "  refresh_hash    BLOB,"
    "  revoked_at_ms   INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE UNIQUE INDEX mcp_connections_refresh ON mcp_connections(refresh_hash) WHERE refresh_hash IS NOT NULL;"
    "CREATE INDEX mcp_connections_user ON mcp_connections(user_id);"
    "CREATE TABLE mcp_access_tokens ("
    "  token_hash    BLOB PRIMARY KEY,"
    "  connection_id INTEGER NOT NULL REFERENCES mcp_connections(id),"
    "  expires_at_ms INTEGER NOT NULL"
    ") WITHOUT ROWID;"
    "CREATE INDEX mcp_access_tokens_connection ON mcp_access_tokens(connection_id);"
    "ALTER TABLE messages ADD COLUMN via TEXT NOT NULL DEFAULT '';";
static const char MIGRATION_0092[] =
    /* Outgoing webhooks (docs/details/WEBHOOKS.md): an address the workspace
     * POSTs its events to, signed as APPS.md §5 says. `secret_sealed` is the
     * signing secret sealed under the factor key (libs/openchimed/src/ocd/totp.h), the webhook's
     * id its associated data: the secret has to be opened to sign, so it cannot
     * be kept as a hash, and only the delivery worker opens it. `events` is the
     * space-separated event types it was given; the channels it watches are
     * rows of outgoing_webhook_channels, none meaning user_change alone.
     * `failing_since_ms` is when its deliveries began to fail, 0 while they
     * succeed; after a day of it the writer disables the webhook and says why
     * in `disabled_reason`. A delivery is one event for one webhook, queued in
     * the transaction that wrote the event, so a restart loses none:
     * `event_id` is the same on every attempt, `next_at_ms` when it is next
     * due, `last_reason` the last failure's retry reason. */
    "CREATE TABLE outgoing_webhooks ("
    "  id               INTEGER PRIMARY KEY,"
    "  url              TEXT NOT NULL,"
    "  events           TEXT NOT NULL,"
    "  secret_sealed    BLOB NOT NULL,"
    "  enabled          INTEGER NOT NULL DEFAULT 1,"
    "  disabled_reason  TEXT NOT NULL DEFAULT '',"
    "  created_by       INTEGER NOT NULL REFERENCES users(id),"
    "  created_at_ms    INTEGER NOT NULL,"
    "  failing_since_ms INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE TABLE outgoing_webhook_channels ("
    "  webhook_id INTEGER NOT NULL REFERENCES outgoing_webhooks(id),"
    "  channel_id INTEGER NOT NULL REFERENCES channels(id),"
    "  PRIMARY KEY (webhook_id, channel_id)"
    ") WITHOUT ROWID;"
    "CREATE INDEX outgoing_webhook_channels_channel ON outgoing_webhook_channels(channel_id);"
    "CREATE TABLE webhook_deliveries ("
    "  id          INTEGER PRIMARY KEY,"
    "  webhook_id  INTEGER NOT NULL REFERENCES outgoing_webhooks(id),"
    "  event_id    TEXT NOT NULL,"
    "  payload     TEXT NOT NULL,"
    "  attempts    INTEGER NOT NULL DEFAULT 0,"
    "  next_at_ms  INTEGER NOT NULL,"
    "  last_reason TEXT NOT NULL DEFAULT ''"
    ");"
    "CREATE INDEX webhook_deliveries_due ON webhook_deliveries(next_at_ms);"
    "CREATE INDEX webhook_deliveries_webhook ON webhook_deliveries(webhook_id);";

static const char MIGRATION_0093[] =
    /* A mute for a set time (REQ-137): when it ends, as the daemon resolved it
     * from the minutes the client asked for; 0 is a mute with no end. The
     * reminder tick clears a lapsed one (OCD_JOB_EXPIRE_MUTES), so every reader
     * of `muted` stays as it was. */
    "ALTER TABLE notification_prefs ADD COLUMN muted_until_ms INTEGER NOT NULL DEFAULT 0;";

static const char MIGRATION_0094[] =
    /* Conversations a person leaves out of their search (REQ-081): theirs
     * alone, kept here so every device of theirs searches the same. Leaving a
     * channel keeps the row, so it holds again on rejoining. */
    "CREATE TABLE search_excluded ("
    "  user_id       INTEGER NOT NULL REFERENCES users(id),"
    "  channel_id    INTEGER NOT NULL REFERENCES channels(id),"
    "  created_at_ms INTEGER NOT NULL,"
    "  PRIMARY KEY (user_id, channel_id)"
    ");";

/* 0095: a legal hold's kept originals (REQ-252). While the operator's hold is
 * on, the message as it stood before a delete or an edit, kept here for
 * compliance capture (REQ-345); no client frame reads it. `attachments` is
 * the message's file ids then, comma-separated. The message is `original_id`,
 * not `message_id`, so the sweeps that clear every table naming a message by
 * that column (retention's, a channel purge's) do not take a held copy with
 * it: retention removes a row by its message's creation time once the hold is
 * lifted, and nothing else does. */
static const char MIGRATION_0095[] =
    "CREATE TABLE held_originals ("
    "  id            INTEGER PRIMARY KEY,"
    "  original_id   INTEGER NOT NULL,"
    "  channel_id    INTEGER NOT NULL,"
    "  author_id     INTEGER NOT NULL,"
    "  body          TEXT,"
    "  attachments   TEXT,"
    "  created_at_ms INTEGER NOT NULL,"
    "  edited_at_ms  INTEGER,"
    "  action        TEXT NOT NULL CHECK (action IN ('delete','edit')),"
    "  by_user       INTEGER NOT NULL,"
    "  at_ms         INTEGER NOT NULL"
    ");"
    "CREATE INDEX idx_held_originals_message ON held_originals(original_id);"
    "CREATE INDEX idx_held_originals_age ON held_originals(created_at_ms);";

/* 0096: a member's history floor (SCHEMA.md §3ci). Someone added to a DM
 * "from now" reads nothing at or below the message that was newest when they
 * were added; 0, every row before this, reads all of it. */
static const char MIGRATION_0096[] =
    "ALTER TABLE channel_members ADD COLUMN history_from_id INTEGER NOT NULL DEFAULT 0;";

static const char MIGRATION_0097[] =
    /* An image's description (alt text), written for a reader who cannot see
     * it: set at upload or later by its uploader, at most 1,000 bytes; '' for
     * none. On the attachment, which is the image. */
    "ALTER TABLE attachments ADD COLUMN alt_text TEXT NOT NULL DEFAULT '';";

/* 0098: profile fields that are a date or a person, and grouped in sections
 * (REQ-240). The kind's CHECK widens, so the table is made again, its rows and
 * ids kept, and the values beside it untouched. */
static const char MIGRATION_0098[] =
    "CREATE TABLE profile_fields_new ("
    "  id            INTEGER PRIMARY KEY,"
    "  label         TEXT NOT NULL,"
    "  kind          TEXT NOT NULL CHECK (kind IN ('text','link','date','person')),"
    "  position      INTEGER NOT NULL,"
    "  created_at_ms INTEGER NOT NULL,"
    "  section       TEXT NOT NULL DEFAULT ''"
    ");"
    "INSERT INTO profile_fields_new(id, label, kind, position, created_at_ms) "
    "  SELECT id, label, kind, position, created_at_ms FROM profile_fields;"
    "DROP TABLE profile_fields;"
    "ALTER TABLE profile_fields_new RENAME TO profile_fields;";

static const char MIGRATION_0099[] =
    /* When each member last opened each channel (CHANNEL_VISITED), so a client
     * can offer to tidy up channels not visited in a while; 0 until the first
     * visit, read as the join time. */
    "ALTER TABLE channel_members ADD COLUMN last_visit_ms INTEGER NOT NULL DEFAULT 0;";

static const char MIGRATION_0100[] =
    /* A channel's bookmarks: its standing links, shown under its header.
     * Kept by channel alone (no message_id), so purging a channel removes them
     * with everything else it holds. */
    "CREATE TABLE channel_bookmarks ("
    "  id            INTEGER PRIMARY KEY,"
    "  channel_id    INTEGER NOT NULL REFERENCES channels(id),"
    "  title         TEXT NOT NULL,"
    "  address       TEXT NOT NULL,"
    "  position      INTEGER NOT NULL,"
    "  created_by    INTEGER NOT NULL,"
    "  created_at_ms INTEGER NOT NULL"
    ");"
    "CREATE INDEX channel_bookmarks_by_channel ON channel_bookmarks(channel_id, position);";

static const char MIGRATION_0101[] =
    /* What an edited message said before (REQ-051): each edit keeps the body
     * it replaced, as stored (an encrypted DM's as ciphertext). Not searched,
     * notified or unread: it is part of the message. A deleted message's go
     * with its hold, or at once when it has none. */
    "CREATE TABLE message_versions ("
    "  id             INTEGER PRIMARY KEY,"
    "  message_id     INTEGER NOT NULL REFERENCES messages(id),"
    "  body           BLOB,"
    "  replaced_at_ms INTEGER NOT NULL"
    ");"
    "CREATE INDEX message_versions_msg ON message_versions(message_id, id);";

static const char MIGRATION_0102[] =
    /* Reminders for oneself, another person or a channel, once or repeating
     * (REQ-283). `anchor_day` is the day of the month a monthly one keeps,
     * falling to the month's last when it has fewer. */
    "CREATE TABLE reminders ("
    "  id                INTEGER PRIMARY KEY,"
    "  creator_id        INTEGER NOT NULL REFERENCES users(id),"
    "  target_user_id    INTEGER NOT NULL DEFAULT 0,"
    "  target_channel_id INTEGER NOT NULL DEFAULT 0,"
    "  text              TEXT NOT NULL,"
    "  message_id        INTEGER NOT NULL DEFAULT 0,"
    "  next_at_ms        INTEGER NOT NULL,"
    "  repeat            TEXT NOT NULL DEFAULT 'none' CHECK (repeat IN ('none','daily','weekdays','weekly','monthly')),"
    "  anchor_day        INTEGER NOT NULL DEFAULT 1,"
    "  created_at_ms     INTEGER NOT NULL"
    ");"
    "CREATE INDEX reminders_due ON reminders(next_at_ms);"
    "CREATE INDEX reminders_creator ON reminders(creator_id);";

static const char MIGRATION_0103[] =
    /* A summary of a thread (REQ-310): the request names the thread's root, 0
     * for a span of the conversation. */
    "ALTER TABLE summary_requests ADD COLUMN root_id INTEGER NOT NULL DEFAULT 0;";

static const char MIGRATION_0104[] =
    /* A file a person's delete detached (REQ-052): when, and by whom, so it
     * is kept OPENCHIME_FILE_RECOVERY_DAYS for them to restore. 0 for every
     * other file, and for those a retention pass or a purge detached. */
    "ALTER TABLE attachments ADD COLUMN detached_at_ms INTEGER NOT NULL DEFAULT 0;"
    "ALTER TABLE attachments ADD COLUMN detached_by INTEGER NOT NULL DEFAULT 0;";

static const char MIGRATION_0105[] =
    /* Who may post in a channel: everyone (0, every channel there is), or its
     * managers, admins and owners (1). Changed by UPDATE_CHANNEL ops 7 and 8. */
    "ALTER TABLE channels ADD COLUMN post_policy INTEGER NOT NULL DEFAULT 0;";

static const char MIGRATION_0106[] =
    /* The workspace's linkifiers (MARKDOWN.md §4): a pattern and the https
     * address it links to, in order; at most 50. */
    "CREATE TABLE linkifiers ("
    "  id            INTEGER PRIMARY KEY,"
    "  pattern       TEXT NOT NULL,"
    "  address       TEXT NOT NULL,"
    "  position      INTEGER NOT NULL,"
    "  created_at_ms INTEGER NOT NULL"
    ");";

static const char MIGRATION_0107[] =
    /* A DM or group DM put out of one person's sidebar until a message comes
     * (or they open it): theirs alone, beside their membership. */
    "ALTER TABLE channel_members ADD COLUMN closed INTEGER NOT NULL DEFAULT 0;";


static const char MIGRATION_0108[] =
    /* A DM or group DM proposed to become a private channel, and who has
     * agreed: one proposal at a time per conversation, gone when it is
     * converted, declined or withdrawn. */
    "CREATE TABLE dm_conversions ("
    "  channel_id    INTEGER PRIMARY KEY REFERENCES channels(id),"
    "  proposed_by   INTEGER NOT NULL,"
    "  name          TEXT NOT NULL,"
    "  created_at_ms INTEGER NOT NULL"
    ");"
    "CREATE TABLE dm_conversion_votes ("
    "  channel_id    INTEGER NOT NULL REFERENCES channels(id),"
    "  user_id       INTEGER NOT NULL,"
    "  agreed_at_ms  INTEGER NOT NULL,"
    "  PRIMARY KEY (channel_id, user_id)"
    ");";

static const char MIGRATION_0109[] =
    /* To-do (REQ-231, REQ-283): a saved message can be checked off, and a
     * person keeps to-do items of their own that are not messages, each with a
     * due time and a reminder that fires once, as a saved item's does. */
    "ALTER TABLE saved_items ADD COLUMN done_at_ms INTEGER;"
    "CREATE TABLE todo_items ("
    "  id             INTEGER PRIMARY KEY,"
    "  user_id        INTEGER NOT NULL REFERENCES users(id),"
    "  text           TEXT NOT NULL,"
    "  due_ms         INTEGER,"
    "  remind_at_ms   INTEGER,"
    "  reminded_at_ms INTEGER,"
    "  done_at_ms     INTEGER,"
    "  created_at_ms  INTEGER NOT NULL"
    ");"
    "CREATE INDEX idx_todo_user ON todo_items(user_id, done_at_ms);"
    "CREATE INDEX idx_todo_remind ON todo_items(remind_at_ms) WHERE remind_at_ms IS NOT NULL AND reminded_at_ms IS NULL;";

static const char MIGRATION_0110[] =
    /* A text file's summary (REQ-310): the request names the file (0 for a
     * conversation's span). */
    "ALTER TABLE summary_requests ADD COLUMN attachment_id INTEGER NOT NULL DEFAULT 0;";


static const char MIGRATION_0111[] =
    /* The daily recap (REQ-310): the channels a person chose; their time, days,
     * time-zone offset and last recap; the summary requests a recap queued; and
     * each run's answers until the last is in. */
    "CREATE TABLE recap_channels ("
    "  user_id    INTEGER NOT NULL REFERENCES users(id),"
    "  channel_id INTEGER NOT NULL REFERENCES channels(id),"
    "  PRIMARY KEY (user_id, channel_id)"
    ");"
    "ALTER TABLE users ADD COLUMN recap_time_min INTEGER NOT NULL DEFAULT 480;"
    "ALTER TABLE users ADD COLUMN recap_days INTEGER NOT NULL DEFAULT 62;"
    "ALTER TABLE users ADD COLUMN recap_tz_min INTEGER NOT NULL DEFAULT 0;"
    "ALTER TABLE users ADD COLUMN recap_last_ms INTEGER NOT NULL DEFAULT 0;"
    "ALTER TABLE summary_requests ADD COLUMN recap_run INTEGER NOT NULL DEFAULT 0;"
    "CREATE TABLE recap_runs ("
    "  id            INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  user_id       INTEGER NOT NULL REFERENCES users(id),"
    "  pending       INTEGER NOT NULL,"
    "  created_at_ms INTEGER NOT NULL"
    ");"
    "CREATE TABLE recap_parts ("
    "  run_id     INTEGER NOT NULL REFERENCES recap_runs(id),"
    "  channel_id INTEGER NOT NULL,"
    "  ok         INTEGER NOT NULL,"
    "  body       TEXT,"
    "  PRIMARY KEY (run_id, channel_id)"
    ");";

static const char MIGRATION_0112[] =
    /* Who may start a call from a channel (REQ-301): 0 everyone, the default
     * and every channel there was; 1 its managers, admins and owners; 2 nobody. */
    "ALTER TABLE channels ADD COLUMN call_policy INTEGER NOT NULL DEFAULT 0;";

static const char MIGRATION_0113[] =
    /* A person's own file folders (REQ-143): theirs alone, in their order, and
     * the files in each -- an attachment may be in several. A folder's rows go
     * with it, and an attachment's with the attachment. */
    "CREATE TABLE file_folders ("
    "  id        INTEGER PRIMARY KEY,"
    "  user_id   INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,"
    "  name      TEXT NOT NULL,"
    "  position  INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE INDEX file_folders_user ON file_folders(user_id, position);"
    "CREATE TABLE file_folder_items ("
    "  folder_id     INTEGER NOT NULL REFERENCES file_folders(id) ON DELETE CASCADE,"
    "  attachment_id INTEGER NOT NULL REFERENCES attachments(id) ON DELETE CASCADE,"
    "  added_at_ms   INTEGER NOT NULL,"
    "  PRIMARY KEY (folder_id, attachment_id)"
    ") WITHOUT ROWID;"
    "CREATE INDEX file_folder_items_attachment ON file_folder_items(attachment_id);";

static const char MIGRATION_0114[] =
    /* SCIM provisioning (AUTH.md §8.14): the identity provider's own id for an
     * account it made or manages, as it sent it; NULL for every other account.
     * The account itself is a row like any, its subject `scim:<address>` until
     * its first sign-in binds an identity to it. */
    "ALTER TABLE users ADD COLUMN scim_external_id TEXT;";

static const char MIGRATION_0115[] =
    /* A video message's transcript (VIDEO-MESSAGES.md §10b): a text upload of
     * its lines, kept as its poster is -- shared while its video is, collected
     * with it -- and its words in snippets_fts under the video's id. */
    "ALTER TABLE attachment_media ADD COLUMN transcript_id INTEGER REFERENCES attachments(id);"
    "CREATE INDEX attachment_media_transcript ON attachment_media(transcript_id);";


static const char MIGRATION_0116[] =
    /* The web widget's visitors (WEB-WIDGET.md): each a users row of kind
     * 'visitor' with a session of its own -- its token's SHA-256 (the token is
     * shown once and never kept), the site it came from, and the thread its
     * chat lives in once it has written (0 before). */
    "CREATE TABLE widget_sessions ("
    "  user_id       INTEGER PRIMARY KEY REFERENCES users(id),"
    "  token_hash    BLOB NOT NULL UNIQUE,"
    "  origin        TEXT NOT NULL,"
    "  thread_root   INTEGER NOT NULL DEFAULT 0,"
    "  created_at_ms INTEGER NOT NULL,"
    "  seen_at_ms    INTEGER NOT NULL"
    ");";

static const char MIGRATION_0117[] =
    /* How a person's name is said (REQ-240), as they write it for a reader
     * ("DAH-na LEE"), at most 100 bytes; read aloud on request in their voice.
     * Beside `pronouns` for the reason 0039 gives: read beside a name, so it
     * rides USER_LIST too. Nullable: absent is "not said". */
    "ALTER TABLE users ADD COLUMN pronunciation TEXT;";

/* 0118: named drafts (REQ-223), up to ten a conversation beside its composer's.
 * The composer's draft has no name, and the unique index that keeps one per
 * conversation now covers it alone: a named draft is a row of its own, found
 * by its id. */
static const char MIGRATION_0118[] =
    "ALTER TABLE drafts ADD COLUMN name TEXT NOT NULL DEFAULT '';"
    "DROP INDEX idx_drafts_conv;"
    "CREATE UNIQUE INDEX idx_drafts_conv ON drafts(user_id, channel_id, thread_root) "
    "  WHERE channel_id IS NOT NULL AND name = '';";

static const char MIGRATION_0119[] =
    /* Search channels (SEARCH-CHANNELS.md): a third kind of conversation, whose
     * contents are what its query matches, never stored. SQLite cannot widen a
     * CHECK in place, so `channels` is rebuilt -- new table, copy, drop, rename
     * -- with every column, index and default it has now, foreign keys off
     * around it (OCD_MIGRATE_REBUILD) and checked before it commits. The three
     * search-index triggers on `messages` read `channels`, so they are made
     * again after it, as they were. A search channel's query, its scope -- 0
     * public channels only, 1 also its creator's private channels and DMs --
     * and its creator are a row of `search_channels`. */
    OCD_MIGRATE_REBUILD "channels\n"
    "DROP TRIGGER messages_fts_ai;"
    "DROP TRIGGER messages_fts_ad;"
    "DROP TRIGGER messages_fts_au;"
    "CREATE TABLE channels_new ("
    "  id            INTEGER PRIMARY KEY,"
    "  kind          TEXT NOT NULL CHECK (kind IN ('channel','dm','search')),"
    "  name          TEXT,"
    "  is_public     INTEGER NOT NULL DEFAULT 0 CHECK (is_public IN (0,1)),"
    "  created_at_ms INTEGER NOT NULL,"
    "  dm_key        TEXT,"
    "  topic         TEXT,"
    "  archived_at_ms INTEGER,"
    "  description   TEXT,"
    "  e2e           INTEGER NOT NULL DEFAULT 0,"
    "  created_by    INTEGER REFERENCES users(id),"
    "  call_id       INTEGER REFERENCES calls(id),"
    "  post_policy   INTEGER NOT NULL DEFAULT 0,"
    "  call_policy   INTEGER NOT NULL DEFAULT 0"
    ");"
    "INSERT INTO channels_new(id, kind, name, is_public, created_at_ms, dm_key, topic, archived_at_ms, description, e2e, "
    "  created_by, call_id, post_policy, call_policy) SELECT id, kind, name, is_public, created_at_ms, dm_key, topic, "
    "  archived_at_ms, description, e2e, created_by, call_id, post_policy, call_policy FROM channels;"
    "DROP TABLE channels;"
    "ALTER TABLE channels_new RENAME TO channels;"
    "CREATE UNIQUE INDEX idx_channels_dm_key ON channels(dm_key) WHERE dm_key IS NOT NULL;"
    "CREATE UNIQUE INDEX idx_channels_name ON channels(lower(name)) WHERE kind='channel';"
    "CREATE INDEX idx_channels_archived ON channels(archived_at_ms);"
    "CREATE UNIQUE INDEX idx_channels_call ON channels(call_id) WHERE call_id IS NOT NULL;"
    "CREATE TRIGGER messages_fts_ai AFTER INSERT ON messages "
    "  WHEN (SELECT e2e FROM channels WHERE id=new.channel_id) IS NOT 1 BEGIN"
    "  INSERT INTO messages_fts(rowid, body) VALUES (new.id, oc_unspoiled(new.body));"
    "END;"
    "CREATE TRIGGER messages_fts_ad AFTER DELETE ON messages "
    "  WHEN (SELECT e2e FROM channels WHERE id=old.channel_id) IS NOT 1 BEGIN"
    "  INSERT INTO messages_fts(messages_fts, rowid, body) VALUES('delete', old.id, oc_unspoiled(old.body));"
    "END;"
    "CREATE TRIGGER messages_fts_au AFTER UPDATE ON messages "
    "  WHEN (SELECT e2e FROM channels WHERE id=new.channel_id) IS NOT 1 BEGIN"
    "  INSERT INTO messages_fts(messages_fts, rowid, body) VALUES('delete', old.id, oc_unspoiled(old.body));"
    "  INSERT INTO messages_fts(rowid, body) VALUES (new.id, oc_unspoiled(new.body));"
    "END;"
    "CREATE TABLE search_channels ("
    "  channel_id    INTEGER PRIMARY KEY REFERENCES channels(id),"
    "  query         TEXT NOT NULL,"
    "  scope         INTEGER NOT NULL CHECK (scope IN (0,1)),"
    "  created_by    INTEGER NOT NULL REFERENCES users(id),"
    "  created_at_ms INTEGER NOT NULL"
    ");"
    "CREATE INDEX idx_search_channels_creator ON search_channels(created_by);";

static const char MIGRATION_0120[] =
    /* A channel's RSS and Atom feeds (REQ-403): what each is, what the last
     * fetch said of it (its validators, its newest item), when it was last
     * fetched and answered, and how many fetches in a row have failed; ten
     * pause it. A channel's go with it. */
    "CREATE TABLE channel_feeds ("
    "  id             INTEGER PRIMARY KEY,"
    "  channel_id     INTEGER NOT NULL REFERENCES channels(id) ON DELETE CASCADE,"
    "  url            TEXT NOT NULL,"
    "  title          TEXT NOT NULL DEFAULT '',"
    "  added_by       INTEGER REFERENCES users(id) ON DELETE SET NULL,"
    "  added_at_ms    INTEGER NOT NULL,"
    "  etag           TEXT NOT NULL DEFAULT '',"
    "  last_modified  TEXT NOT NULL DEFAULT '',"
    "  last_item_id   TEXT NOT NULL DEFAULT '',"
    "  last_polled_ms INTEGER NOT NULL DEFAULT 0,"
    "  last_ok_ms     INTEGER NOT NULL DEFAULT 0,"
    "  failures       INTEGER NOT NULL DEFAULT 0,"
    "  paused         INTEGER NOT NULL DEFAULT 0,"
    "  UNIQUE(channel_id, url)"
    ");"
    "CREATE INDEX channel_feeds_due ON channel_feeds(paused, last_polled_ms);";

static const char MIGRATION_0121[] =
    /* Who invited a person (OC onboarding): the member whose invitation made
     * their account, by the sign-up page or by an address-bound invitation at
     * a first sign-in; NULL for every other way in, and for every account
     * before this. The inviter is told when the person joins. */
    "ALTER TABLE users ADD COLUMN invited_by INTEGER;";

static const char MIGRATION_0122[] =
    /* A snippet edited by its uploader (REQ-226): when, on the new text's media
     * row, 0 for one never edited. */
    "ALTER TABLE attachment_media ADD COLUMN edited_at_ms INTEGER NOT NULL DEFAULT 0;";

static const char MIGRATION_0123[] =
    /* The other connections watching a request (REQ-310): the same span asked
     * for again by the same person from another device is the request already
     * waiting, and each of them is answered. The latest is on the request
     * itself (conn_id, req_id); emptied at every start, as those are. */
    "CREATE TABLE summary_watchers ("
    "  id         INTEGER PRIMARY KEY,"
    "  request_id INTEGER NOT NULL REFERENCES summary_requests(id) ON DELETE CASCADE,"
    "  conn_id    INTEGER NOT NULL,"
    "  req_id     INTEGER NOT NULL"
    ");"
    "CREATE INDEX idx_sum_watchers_request ON summary_watchers(request_id);"
    "CREATE INDEX idx_sum_watchers_conn ON summary_watchers(conn_id);";

static const char MIGRATION_0124[] =
    /* A folder's kind (REQ-143): 0 a person's own, 1 their Starred, 2 their
     * Recent. The reserved two are made when first wanted, once each. */
    "ALTER TABLE file_folders ADD COLUMN kind INTEGER NOT NULL DEFAULT 0;"
    "CREATE UNIQUE INDEX file_folders_reserved ON file_folders(user_id, kind) WHERE kind > 0;";

static const char MIGRATION_0125[] =
    /* A bookmark shown as a tab (REQ-397), and the tabs a channel hides
     * (OCW_TAB_*): neither for any there are. */
    "ALTER TABLE channel_bookmarks ADD COLUMN as_tab INTEGER NOT NULL DEFAULT 0;"
    "ALTER TABLE channels ADD COLUMN hidden_tabs INTEGER NOT NULL DEFAULT 0;";

static const char MIGRATION_0126[] =
    /* The email the daemon sends (EMAIL.md, REQ-280). The outbox: a message owed,
     * written with the reason it is, and what came of it. `fields` is the kind's,
     * never message text; `state` 0 waiting, 1 sent, 2 refused, 3 given up. */
    "CREATE TABLE email_outbox ("
    "  id            INTEGER PRIMARY KEY,"
    "  kind          TEXT NOT NULL,"
    "  message_id    TEXT NOT NULL UNIQUE,"
    "  user_id       INTEGER REFERENCES users(id) ON DELETE CASCADE,"
    "  recipient     TEXT NOT NULL,"
    "  fields        TEXT NOT NULL,"
    "  state         INTEGER NOT NULL DEFAULT 0 CHECK (state IN (0,1,2,3)),"
    "  attempts      INTEGER NOT NULL DEFAULT 0,"
    "  created_at_ms INTEGER NOT NULL,"
    "  due_at_ms     INTEGER NOT NULL,"
    "  done_at_ms    INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE INDEX email_outbox_due ON email_outbox(state, due_at_ms);"
    /* What holds a conversation's next mention email back: when one last went to
     * a person about it, and the newest message it counted. */
    "CREATE TABLE email_conversations ("
    "  user_id      INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,"
    "  channel_id   INTEGER NOT NULL REFERENCES channels(id) ON DELETE CASCADE,"
    "  mailed_at_ms INTEGER NOT NULL,"
    "  message_id   INTEGER NOT NULL,"
    "  PRIMARY KEY (user_id, channel_id)"
    ") WITHOUT ROWID;"
    /* With the smtp provider, which addresses agreed to mail, and which stopped it. */
    "CREATE TABLE email_recipients ("
    "  address         TEXT PRIMARY KEY,"
    "  asked_at_ms     INTEGER NOT NULL DEFAULT 0,"
    "  confirmed_at_ms INTEGER NOT NULL DEFAULT 0,"
    "  stopped_at_ms   INTEGER NOT NULL DEFAULT 0"
    ") WITHOUT ROWID;"
    /* The devices an account has signed in on, by what each calls itself. */
    "CREATE TABLE user_devices ("
    "  user_id      INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,"
    "  label        TEXT NOT NULL,"
    "  last_seen_ms INTEGER NOT NULL,"
    "  PRIMARY KEY (user_id, label)"
    ") WITHOUT ROWID;"
    /* Each person's email settings: NULL where they chose nothing. */
    "ALTER TABLE users ADD COLUMN email_mentions INTEGER;"
    "ALTER TABLE users ADD COLUMN email_delay_min INTEGER;"
    "ALTER TABLE users ADD COLUMN email_digest INTEGER;"
    "ALTER TABLE users ADD COLUMN email_digest_days INTEGER;"
    "ALTER TABLE users ADD COLUMN email_digest_min INTEGER;"
    "ALTER TABLE users ADD COLUMN email_digest_last_ms INTEGER NOT NULL DEFAULT 0;"
    "ALTER TABLE users ADD COLUMN email_signin INTEGER;";

static const char MIGRATION_0127[] =
    /* Addresses mail comes in at (EMAIL.md §10): a channel's (kind 0), a person's
     * (1), or the one an outside conversation is answered at (2). `nonce` makes
     * the token under mail.key; the token itself is kept only as its hash. */
    "CREATE TABLE mail_addresses ("
    "  id            INTEGER PRIMARY KEY,"
    "  kind          INTEGER NOT NULL CHECK (kind IN (0,1,2)),"
    "  channel_id    INTEGER REFERENCES channels(id) ON DELETE CASCADE,"
    "  user_id       INTEGER REFERENCES users(id) ON DELETE CASCADE,"
    "  nonce         BLOB NOT NULL,"
    "  token_hash    BLOB NOT NULL UNIQUE,"
    "  policy        INTEGER NOT NULL DEFAULT 0 CHECK (policy IN (0,1,2,3)),"
    "  allow         TEXT NOT NULL DEFAULT '',"
    "  created_by    INTEGER NOT NULL,"
    "  created_at_ms INTEGER NOT NULL,"
    "  retired_at_ms INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE INDEX mail_addresses_channel ON mail_addresses(channel_id);"
    "CREATE INDEX mail_addresses_user ON mail_addresses(user_id);"
    /* Conversations by email with somebody outside. */
    "CREATE TABLE external_conversations ("
    "  channel_id    INTEGER PRIMARY KEY REFERENCES channels(id) ON DELETE CASCADE,"
    "  address       TEXT NOT NULL,"
    "  started_by    INTEGER NOT NULL,"
    "  created_at_ms INTEGER NOT NULL"
    ");";

/* What a workspace import brought (wsimport.h): each record's id where it came from, by the
 * key its export is signed with, and its id here, so importing again adds only what is new.
 * An anonymous poll's votes come without their voters: `carried` is how many. */
static const char M0129_IMPORTED[] =
    "CREATE TABLE imported ("
    "  source TEXT NOT NULL, kind TEXT NOT NULL, source_id INTEGER NOT NULL, local_id INTEGER NOT NULL,"
    "  PRIMARY KEY (source, kind, source_id)"
    ") WITHOUT ROWID;"
    "ALTER TABLE poll_options ADD COLUMN carried INTEGER NOT NULL DEFAULT 0;";

/* A widget chat may have a private channel of its own (channel_id, 0 for one that is a thread
 * in the widget channel), and its visitor may have left an email address to be answered at. */
static const char M0130_WIDGET_LANDING[] =
    "ALTER TABLE widget_sessions ADD COLUMN channel_id INTEGER NOT NULL DEFAULT 0;"
    "ALTER TABLE widget_sessions ADD COLUMN email TEXT;";

/* Who a widget visitor is (WEB-WIDGET.md §3c): `known` 0 nobody said, 1 a name it gave that
 * nobody vouched for, 2 one the operator's webhook vouched for, 3 the site's signed token;
 * and the name it gave, as it gave it. */
static const char M0131_WIDGET_IDENTITY[] =
    "ALTER TABLE widget_sessions ADD COLUMN known INTEGER NOT NULL DEFAULT 0;"
    "ALTER TABLE widget_sessions ADD COLUMN name TEXT;";

/* 0132: the HTTP API (docs/details/API.md). A user group set aside
 * (usergroups.disable): NULL while it is in use; a disabled group keeps its
 * members and its channels, is mentioned by nobody and is listed only when
 * asked for. And what a post under an Idempotency-Key asked for, so the same
 * key with another request is refused, not taken for a replay. And an upload
 * an agent may still send (files.getUploadURLExternal): the address's ticket,
 * as its SHA-256, taken once, by the token that asked, before it expires. */
static const char M0132_API[] =
    "ALTER TABLE user_groups ADD COLUMN disabled_at_ms INTEGER;"
    "ALTER TABLE sent_messages ADD COLUMN request_digest BLOB;"
    "CREATE TABLE api_uploads ("
    "  attachment_id INTEGER PRIMARY KEY REFERENCES attachments(id),"
    "  ticket_hash   BLOB NOT NULL UNIQUE,"
    "  token_id      INTEGER NOT NULL,"
    "  expires_at_ms INTEGER NOT NULL"
    ");";

/* Apps (docs/details/APPS.md): an install of an app, its
 * bot (a `users` row of kind 'bot') and the package files it runs from; an
 * upload waiting for an owner's or admin's approval, as a new install or an
 * update; and on the one token store, what a token is for and when it ends. */
static const char M0133_APPS[] =
    "CREATE TABLE app_installs ("
    "  id                INTEGER PRIMARY KEY,"
    "  app_key           TEXT NOT NULL,"
    "  bot_user_id       INTEGER NOT NULL REFERENCES users(id),"
    "  type              TEXT NOT NULL CHECK (type IN ('external','in-workspace')),"
    "  name              TEXT NOT NULL,"
    "  version           TEXT NOT NULL,"
    "  manifest          TEXT NOT NULL,"
    "  scopes            TEXT NOT NULL DEFAULT '',"
    "  package_digest    BLOB NOT NULL,"
    "  signer            TEXT NOT NULL,"
    "  icon              BLOB,"
    "  signing_secret    BLOB NOT NULL,"
    "  installed_by      INTEGER NOT NULL,"
    "  installed_via     TEXT NOT NULL CHECK (installed_via IN ('upload','oauth')),"
    "  installed_at_ms   INTEGER NOT NULL,"
    "  updated_at_ms     INTEGER NOT NULL,"
    "  uninstalled_at_ms INTEGER NOT NULL DEFAULT 0,"
    "  runtime_enabled   INTEGER NOT NULL DEFAULT 1,"
    "  quarantined_at_ms INTEGER NOT NULL DEFAULT 0,"
    "  refresh_hash      BLOB,"
    /* An in-workspace app's inbound webhook address: its token's hash. */
    "  hook_hash         BLOB,"
    /* What it hears (APPS.md §5): the events its manifest subscribes to,
     * space-separated, how they reach it, and where, for HTTP. */
    "  events            TEXT NOT NULL DEFAULT '',"
    "  delivery          TEXT NOT NULL DEFAULT 'http' CHECK (delivery IN ('http','socket')),"
    "  events_url        TEXT NOT NULL DEFAULT '',"
    "  commands_url      TEXT NOT NULL DEFAULT '',"
    "  interactivity_url TEXT NOT NULL DEFAULT ''"
    ");"
    "CREATE UNIQUE INDEX app_installs_live ON app_installs(app_key) WHERE uninstalled_at_ms=0;"
    "CREATE INDEX app_installs_bot ON app_installs(bot_user_id);"
    "CREATE TABLE app_files ("
    "  install_id INTEGER NOT NULL REFERENCES app_installs(id),"
    "  name       TEXT NOT NULL,"
    "  data       BLOB NOT NULL,"
    "  PRIMARY KEY (install_id, name)"
    ");"
    /* Events on their way to an app, as webhook_deliveries holds a webhook's:
     * tried again on failure, and gone with its install. */
    "CREATE TABLE app_deliveries ("
    "  id          INTEGER PRIMARY KEY,"
    "  install_id  INTEGER NOT NULL REFERENCES app_installs(id),"
    "  event_id    TEXT NOT NULL,"
    "  payload     TEXT NOT NULL,"
    "  attempts    INTEGER NOT NULL DEFAULT 0,"
    "  next_at_ms  INTEGER NOT NULL,"
    "  last_reason TEXT NOT NULL DEFAULT ''"
    ");"
    "CREATE INDEX app_deliveries_due ON app_deliveries(next_at_ms);"
    "CREATE INDEX app_deliveries_install ON app_deliveries(install_id);"
    /* An install's slash commands and shortcuts, from its manifest (APPS.md
     * §6): kind 'command' (name, its usage hint, scope 'channel' or
     * 'workspace'), 'global' or 'message' (a shortcut: name its label). */
    "CREATE TABLE app_commands ("
    "  install_id  INTEGER NOT NULL REFERENCES app_installs(id),"
    "  kind        TEXT NOT NULL CHECK (kind IN ('command','global','message')),"
    "  name        TEXT NOT NULL,"
    "  callback_id TEXT NOT NULL DEFAULT '',"
    "  description TEXT NOT NULL DEFAULT '',"
    "  usage_hint  TEXT NOT NULL DEFAULT '',"
    "  channel     INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE INDEX app_commands_name ON app_commands(name);"
    "CREATE INDEX app_commands_install ON app_commands(install_id);"
    /* A response_url's: its token's hash, the run it answers -- who, where,
     * and for an interaction the message -- and how many uses and how long it
     * has left. */
    "CREATE TABLE app_responses ("
    "  id          INTEGER PRIMARY KEY,"
    "  install_id  INTEGER NOT NULL REFERENCES app_installs(id),"
    "  token_hash  BLOB NOT NULL UNIQUE,"
    "  user_id     INTEGER NOT NULL,"
    "  channel_id  INTEGER NOT NULL,"
    "  thread_root INTEGER NOT NULL DEFAULT 0,"
    "  message_id  INTEGER NOT NULL DEFAULT 0,"
    "  uses_left   INTEGER NOT NULL,"
    "  expires_at_ms INTEGER NOT NULL"
    ");"
    "CREATE INDEX app_responses_install ON app_responses(install_id);"
    /* A view an app shows a person (APPS.md §7.2): a modal, in a stack of
     * at most three under root_id, or the person's Home tab, one an app; its
     * JSON as the app sent it, the hash an update must name, its external_id. */
    "CREATE TABLE app_views ("
    "  id            INTEGER PRIMARY KEY,"
    "  install_id    INTEGER NOT NULL REFERENCES app_installs(id),"
    "  user_id       INTEGER NOT NULL,"
    "  type          TEXT NOT NULL CHECK (type IN ('modal','home')),"
    "  root_id       INTEGER NOT NULL DEFAULT 0,"
    "  previous_id   INTEGER NOT NULL DEFAULT 0,"
    "  view          TEXT NOT NULL,"
    "  hash          TEXT NOT NULL,"
    "  external_id   TEXT,"
    "  updated_at_ms INTEGER NOT NULL"
    ");"
    "CREATE UNIQUE INDEX app_views_home ON app_views(install_id, user_id) WHERE type='home';"
    "CREATE UNIQUE INDEX app_views_external ON app_views(install_id, external_id) WHERE external_id IS NOT NULL;"
    "CREATE INDEX app_views_user ON app_views(user_id);"
    /* A message's Block Kit (APPS.md §7), beside it: its body holds the text. */
    "CREATE TABLE message_blocks ("
    "  message_id INTEGER PRIMARY KEY REFERENCES messages(id),"
    "  blocks     TEXT NOT NULL"
    ");"
    "CREATE TABLE app_pending ("
    "  id             INTEGER PRIMARY KEY,"
    "  app_key        TEXT NOT NULL UNIQUE,"
    "  version        TEXT NOT NULL,"
    "  package        BLOB NOT NULL,"
    "  digest         BLOB NOT NULL,"
    "  signer         TEXT NOT NULL,"
    "  uploaded_by    INTEGER NOT NULL,"
    "  uploaded_at_ms INTEGER NOT NULL"
    ");"
    /* An in-workspace app's services (APPS.md §10.4), each per install and
     * gone with it: its key-value store and its files, under quotas; its
     * secrets, sealed, set by owners and admins; when each schedule last
     * ran; and each person's connection to a provider it names, the tokens
     * sealed, with the single-use states that start one. */
    "CREATE TABLE app_kv ("
    "  install_id INTEGER NOT NULL REFERENCES app_installs(id),"
    "  key        TEXT NOT NULL,"
    "  value      TEXT NOT NULL,"
    "  PRIMARY KEY (install_id, key)"
    ") WITHOUT ROWID;"
    "CREATE TABLE app_data ("
    "  install_id    INTEGER NOT NULL REFERENCES app_installs(id),"
    "  name          TEXT NOT NULL,"
    "  data          BLOB NOT NULL,"
    "  updated_at_ms INTEGER NOT NULL,"
    "  PRIMARY KEY (install_id, name)"
    ");"
    "CREATE TABLE app_secrets ("
    "  install_id INTEGER NOT NULL REFERENCES app_installs(id),"
    "  name       TEXT NOT NULL,"
    "  sealed     BLOB NOT NULL,"
    "  set_by     INTEGER NOT NULL,"
    "  set_at_ms  INTEGER NOT NULL,"
    "  PRIMARY KEY (install_id, name)"
    ");"
    "CREATE TABLE app_schedules ("
    "  install_id  INTEGER NOT NULL REFERENCES app_installs(id),"
    "  name        TEXT NOT NULL,"
    "  last_run_ms INTEGER NOT NULL,"
    "  PRIMARY KEY (install_id, name)"
    ");"
    "CREATE TABLE app_links ("
    "  install_id      INTEGER NOT NULL REFERENCES app_installs(id),"
    "  user_id         INTEGER NOT NULL REFERENCES users(id),"
    "  provider        TEXT NOT NULL,"
    "  sealed          BLOB NOT NULL,"
    "  connected_at_ms INTEGER NOT NULL,"
    "  PRIMARY KEY (install_id, user_id, provider)"
    ");"
    "CREATE TABLE app_link_states ("
    "  hash          BLOB PRIMARY KEY,"
    "  install_id    INTEGER NOT NULL REFERENCES app_installs(id),"
    "  user_id       INTEGER NOT NULL,"
    "  provider      TEXT NOT NULL,"
    "  expires_at_ms INTEGER NOT NULL"
    ");"
    "ALTER TABLE principal_tokens ADD COLUMN purpose TEXT NOT NULL DEFAULT 'api'"
    "  CHECK (purpose IN ('api','bot','app'));"
    "ALTER TABLE principal_tokens ADD COLUMN expires_at_ms INTEGER NOT NULL DEFAULT 0;"
    /* An install by OAuth (APPS.md §9.2) waits as a person's AI client does,
     * in oauth_approvals, naming the app; approved, it names the install. */
    "ALTER TABLE oauth_approvals ADD COLUMN app_key TEXT NOT NULL DEFAULT '';"
    "ALTER TABLE oauth_approvals ADD COLUMN install_id INTEGER NOT NULL DEFAULT 0;";

/* An external app's OAuth client secret (docs/details/APPS.md §9.2): its
 * SHA-256, minted at the app's first upload, carried to its install on
 * approval and kept across updates; NULL for none. */
static const char M0134_APP_CLIENT_SECRET[] =
    "ALTER TABLE app_pending ADD COLUMN client_secret_hash BLOB;"
    "ALTER TABLE app_installs ADD COLUMN client_secret_hash BLOB;";

/* When a delivery was first tried (docs/details/WEBHOOKS.md §5): retries stop
 * 24 hours after it. 0 until the first attempt fails. */
static const char M0135_DELIVERY_FIRST_AT[] =
    "ALTER TABLE webhook_deliveries ADD COLUMN first_at_ms INTEGER NOT NULL DEFAULT 0;"
    "ALTER TABLE app_deliveries ADD COLUMN first_at_ms INTEGER NOT NULL DEFAULT 0;";

/* The icon an app posted a message under (chat:write.customize,
 * docs/details/APPS.md §7.3): an emoji's `:name:` or an https address, NULL
 * for none. Its name is the column a webhook's is, author_name. */
static const char M0136_AUTHOR_ICON[] =
    "ALTER TABLE messages ADD COLUMN author_icon TEXT;";

/* User tokens (docs/details/APPS.md §4, §9.2): an app acting as the person
 * who approved it. One per person per install, kept as the SHA-256 of the
 * whole token (`ocpu_…`) under a unique index, as every OAuth secret is; with
 * the app's token rotation, `expires_at_ms` and the refresh token's SHA-256,
 * else 0 and NULL. `scopes` the person approved, space-separated, from the
 * catalog's user scopes. `last_used_at_ms` is written at most once a minute.
 * Revoking one, uninstalling its app or deactivating its person deletes the
 * row. An install request by OAuth keeps what it asks of the person
 * approving, `user_scope`, and whether it asks only that (`user_only`, for an
 * app already installed, which any member may approve). */
static const char M0137_USER_TOKENS[] =
    "CREATE TABLE app_user_tokens ("
    "  id              INTEGER PRIMARY KEY,"
    "  install_id      INTEGER NOT NULL REFERENCES app_installs(id),"
    "  user_id         INTEGER NOT NULL REFERENCES users(id),"
    "  token_hash      BLOB NOT NULL,"
    "  refresh_hash    BLOB,"
    "  scopes          TEXT NOT NULL DEFAULT '',"
    "  created_at_ms   INTEGER NOT NULL,"
    "  expires_at_ms   INTEGER NOT NULL DEFAULT 0,"
    "  last_used_at_ms INTEGER NOT NULL DEFAULT 0,"
    "  last_used_from  TEXT NOT NULL DEFAULT '',"
    "  UNIQUE (install_id, user_id)"
    ");"
    "CREATE UNIQUE INDEX app_user_tokens_hash ON app_user_tokens(token_hash);"
    "CREATE UNIQUE INDEX app_user_tokens_refresh ON app_user_tokens(refresh_hash) WHERE refresh_hash IS NOT NULL;"
    "CREATE INDEX app_user_tokens_user ON app_user_tokens(user_id);"
    "ALTER TABLE oauth_approvals ADD COLUMN user_scope TEXT NOT NULL DEFAULT '';"
    "ALTER TABLE oauth_approvals ADD COLUMN user_only INTEGER NOT NULL DEFAULT 0;";

const ocd_migration ocd_migrations[] = {
    { 1, MIGRATION_0001 },
    { 2, MIGRATION_0002 },
    { 3, MIGRATION_0003 },
    { 4, MIGRATION_0004 },
    { 5, MIGRATION_0005 },
    { 6, MIGRATION_0006 },
    { 7, MIGRATION_0007 },
    { 8, MIGRATION_0008 },
    { 9, MIGRATION_0009 },
    { 10, MIGRATION_0010 },
    { 11, MIGRATION_0011 },
    { 12, MIGRATION_0012 },
    { 13, MIGRATION_0013 },
    { 14, MIGRATION_0014 },
    { 15, MIGRATION_0015 },
    { 16, MIGRATION_0016 },
    { 17, MIGRATION_0017 },
    { 18, MIGRATION_0018 },
    { 19, MIGRATION_0019 },
    { 20, MIGRATION_0020 },
    { 21, MIGRATION_0021 },
    { 22, MIGRATION_0022 },
    { 23, MIGRATION_0023 },
    { 24, MIGRATION_0024 },
    { 25, MIGRATION_0025 },
    { 26, MIGRATION_0026 },
    { 27, MIGRATION_0027 },
    { 28, MIGRATION_0028 },
    { 29, MIGRATION_0029 },
    { 30, MIGRATION_0030 },
    { 31, MIGRATION_0031 },
    { 32, MIGRATION_0032 },
    { 33, MIGRATION_0033 },
    { 34, MIGRATION_0034 },
    { 35, MIGRATION_0035 },
    { 36, MIGRATION_0036 },
    { 37, MIGRATION_0037 },
    { 38, MIGRATION_0038 },
    { 39, MIGRATION_0039 },
    { 40, MIGRATION_0040 },
    { 41, MIGRATION_0041 },
    { 42, MIGRATION_0042 },
    { 43, MIGRATION_0043 },
    { 44, MIGRATION_0044 },
    { 45, MIGRATION_0045 },
    { 46, MIGRATION_0046 },
    { 47, MIGRATION_0047 },
    { 48, MIGRATION_0048 },
    { 49, MIGRATION_0049 },
    { 50, MIGRATION_0050 },
    { 51, MIGRATION_0051 },
    { 52, MIGRATION_0052 },
    { 53, MIGRATION_0053 },
    { 54, MIGRATION_0054 },
    { 55, MIGRATION_0055 },
    { 56, MIGRATION_0056 },
    { 57, MIGRATION_0057 },
    { 58, MIGRATION_0058 },
    { 59, MIGRATION_0059 },
    { 60, MIGRATION_0060 },
    { 61, MIGRATION_0061 },
    { 62, MIGRATION_0062 },
    { 63, MIGRATION_0063 },
    { 64, MIGRATION_0064 },
    { 65, MIGRATION_0065 },
    { 66, MIGRATION_0066 },
    { 67, MIGRATION_0067 },
    { 68, MIGRATION_0068 },
    { 69, MIGRATION_0069 },
    { 70, MIGRATION_0070 },
    { 71, MIGRATION_0071 },
    { 72, MIGRATION_0072 },
    { 73, MIGRATION_0073 },
    { 74, MIGRATION_0074 },
    { 75, MIGRATION_0075 },
    { 76, MIGRATION_0076 },
    { 77, MIGRATION_0077 },
    { 78, MIGRATION_0078 },
    { 79, MIGRATION_0079 },
    { 80, MIGRATION_0080 },
    { 81, MIGRATION_0081 },
    { 82, MIGRATION_0082 },
    { 83, MIGRATION_0083 },
    { 84, MIGRATION_0084 },
    { 85, MIGRATION_0085 },
    { 86, MIGRATION_0086 },
    { 87, MIGRATION_0087 },
    { 88, MIGRATION_0088 },
    { 89, MIGRATION_0089 },
    { 90, MIGRATION_0090 },
    { 91, MIGRATION_0091 },
    { 92, MIGRATION_0092 },
    { 93, MIGRATION_0093 },
    { 94, MIGRATION_0094 },
    { 95, MIGRATION_0095 },
    { 96, MIGRATION_0096 },
    { 97, MIGRATION_0097 },
    { 98, MIGRATION_0098 },
    { 99, MIGRATION_0099 },
    { 100, MIGRATION_0100 },
    { 101, MIGRATION_0101 },
    { 102, MIGRATION_0102 },
    { 103, MIGRATION_0103 },
    { 104, MIGRATION_0104 },
    { 105, MIGRATION_0105 },
    { 106, MIGRATION_0106 },
    { 107, MIGRATION_0107 },
    { 108, MIGRATION_0108 },
    { 109, MIGRATION_0109 },
    { 110, MIGRATION_0110 },
    { 111, MIGRATION_0111 },
    { 112, MIGRATION_0112 },
    { 113, MIGRATION_0113 },
    { 114, MIGRATION_0114 },
    { 115, MIGRATION_0115 },
    { 116, MIGRATION_0116 },
    { 117, MIGRATION_0117 },
    { 118, MIGRATION_0118 },
    { 119, MIGRATION_0119 },
    { 120, MIGRATION_0120 },
    { 121, MIGRATION_0121 },
    { 122, MIGRATION_0122 },
    { 123, MIGRATION_0123 },
    { 124, MIGRATION_0124 },
    { 125, MIGRATION_0125 },
    { 126, MIGRATION_0126 },
    { 127, MIGRATION_0127 },
    { 128, OCD_EXPORT_KEY_TABLE },
    { 129, M0129_IMPORTED },
    { 130, M0130_WIDGET_LANDING },
    { 131, M0131_WIDGET_IDENTITY },
    { 132, M0132_API },
    { 133, M0133_APPS },
    { 134, M0134_APP_CLIENT_SECRET },
    { 135, M0135_DELIVERY_FIRST_AT },
    { 136, M0136_AUTHOR_ICON },
    { 137, M0137_USER_TOKENS },
};
const int ocd_migrations_count = (int)(sizeof ocd_migrations / sizeof ocd_migrations[0]);

/* --- Runner ------------------------------------------------------------- */

int ocd_schema_version(sqlite3 *db) {
    sqlite3_stmt *st = NULL;
    /* Prepare fails cleanly if the table doesn't exist yet — treat as v0. */
    if (sqlite3_prepare_v2(db, "SELECT COALESCE(MAX(version), 0) FROM schema_version;",
                           -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        return 0;
    }
    int ver = 0;
    if (sqlite3_step(st) == SQLITE_ROW) ver = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    return ver;
}

int ocd_migrate_attach_identity(sqlite3 *db, const char *path, char **errmsg) {
    if (errmsg) *errmsg = NULL;
    char *sql = sqlite3_mprintf("ATTACH DATABASE %Q AS ident;", path && *path ? path : ":memory:");
    if (!sql) return SQLITE_NOMEM;
    int rc = sqlite3_exec(db, sql, NULL, NULL, errmsg);
    sqlite3_free(sql);
    return rc;
}

static int table_in_main(sqlite3 *db, const char *name) {
    sqlite3_stmt *st = NULL;
    int found = 0;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM main.sqlite_master WHERE type='table' AND name=?;", -1, &st, NULL) ==
        SQLITE_OK) {
        sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
        found = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    return found;
}

static int identity_attached(sqlite3 *db) {
    sqlite3_stmt *st = NULL;
    int found = 0;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM pragma_database_list WHERE name='ident';", -1, &st, NULL) == SQLITE_OK)
        found = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    return found;
}

/* oc_unspoiled(body): the body with what its spoilers hide removed (oct_rt_unspoiled),
 * NULL for NULL. Its result is as long as the body at most. */
static void sql_unspoiled(sqlite3_context *cx, int argc, sqlite3_value **argv) {
    (void)argc;
    const char *t = (const char *)sqlite3_value_text(argv[0]);
    int n = sqlite3_value_bytes(argv[0]);
    if (!t) { sqlite3_result_null(cx); return; }
    char *out = malloc((size_t)n + 1);
    if (!out) { sqlite3_result_error_nomem(cx); return; }
    size_t w = oct_rt_unspoiled(t, (size_t)n, out, (size_t)n + 1);
    sqlite3_result_text(cx, out, (int)w, free);
}

/* Every excerpt the daemon sends -- a channel's preview, a thread's, an
 * activity row's, a search hit's -- is made by oct_rt_plain_excerpt, so what a
 * spoiler hides is never in one (MARKDOWN.md §1d). They are built in SQL, so
 * the helper is a function there: oc_excerpt(text, bytes), and
 * oc_has_spoiler(text) for where FTS's snippet() would otherwise cut a window. */
static void sql_excerpt(sqlite3_context *cx, int argc, sqlite3_value **argv) {
    (void)argc;
    const char *t = (const char *)sqlite3_value_text(argv[0]);
    int n = sqlite3_value_bytes(argv[0]);
    sqlite3_int64 cap = sqlite3_value_int64(argv[1]);
    if (!t) { sqlite3_result_null(cx); return; }
    if (cap <= 0 || cap > 65536) cap = 65536;
    char *out = malloc((size_t)cap + 1);
    if (!out) { sqlite3_result_error_nomem(cx); return; }
    size_t w = oct_rt_plain_excerpt(t, (size_t)n, out, (size_t)cap + 1);
    sqlite3_result_text(cx, out, (int)w, free);
}
static void sql_has_spoiler(sqlite3_context *cx, int argc, sqlite3_value **argv) {
    (void)argc;
    const char *t = (const char *)sqlite3_value_text(argv[0]);
    int n = sqlite3_value_bytes(argv[0]);
    sqlite3_result_int(cx, t && oct_rt_spoilers(t, (size_t)n, NULL, 0) > 0);
}

/* All three, on every connection that registers them: the daemon's own and a
 * test's alike, so a query or trigger that runs on one runs on the other. */
void ocd_migrate_functions(sqlite3 *db) {
    sqlite3_create_function(db, "oc_unspoiled", 1, SQLITE_UTF8 | SQLITE_DETERMINISTIC | SQLITE_INNOCUOUS,
                            NULL, sql_unspoiled, NULL, NULL);
    sqlite3_create_function(db, "oc_excerpt", 2, SQLITE_UTF8 | SQLITE_DETERMINISTIC, NULL, sql_excerpt, NULL, NULL);
    sqlite3_create_function(db, "oc_has_spoiler", 1, SQLITE_UTF8 | SQLITE_DETERMINISTIC, NULL, sql_has_spoiler, NULL, NULL);
}

int ocd_migrate(sqlite3 *db, const ocd_migration *set, int n, char **errmsg) {
    if (errmsg) *errmsg = NULL;
    ocd_migrate_functions(db);

    int rc = sqlite3_exec(db,
        "CREATE TABLE IF NOT EXISTS schema_version ("
        "  version    INTEGER PRIMARY KEY,"
        "  applied_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now'))"
        ");", NULL, NULL, errmsg);
    if (rc != SQLITE_OK) return rc;
    /* Migrations from 0064 on write the identity's tables (ARCH-66b): a
     * database opened without its identity file (the tests) gets one in memory. */
    if (!identity_attached(db) && (rc = ocd_migrate_attach_identity(db, NULL, errmsg)) != SQLITE_OK) return rc;

    int cur = ocd_schema_version(db);

    for (int i = 0; i < n; i++) {
        if (set[i].version <= cur) continue;

        /* 0064 copies the identity out of the data and drops the data's
         * tables in one transaction across two WAL databases, which SQLite does
         * not make atomic across them: it commits `main` first, so a crash
         * between the two commits would leave the tables dropped and the
         * identity never written. The copy is made first, in a transaction of
         * its own that has committed in the identity before 0064 begins; 0064's
         * own copy then finds the identity filled and copies nothing. */
        if (set[i].version == 64 && table_in_main(db, "server_identity")) {
            rc = sqlite3_exec(db, IDENTITY_TABLES "BEGIN;" IDENTITY_TAKE "COMMIT;", NULL, NULL, errmsg);
            if (rc != SQLITE_OK) {
                sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
                return rc;
            }
        }

        /* A table rebuilt (OCD_MIGRATE_REBUILD): its old self is dropped while
         * rows still refer to it, which foreign keys forbid. They are off for
         * that migration alone -- a pragma that cannot change inside a
         * transaction -- and checked whole before it commits. */
        int rebuild = strncmp(set[i].sql, OCD_MIGRATE_REBUILD, sizeof OCD_MIGRATE_REBUILD - 1) == 0;
        int fk_was = 0;
        if (rebuild) {
            sqlite3_stmt *fs = NULL;
            if (sqlite3_prepare_v2(db, "PRAGMA foreign_keys;", -1, &fs, NULL) == SQLITE_OK && sqlite3_step(fs) == SQLITE_ROW)
                fk_was = sqlite3_column_int(fs, 0);
            sqlite3_finalize(fs);
            if (fk_was) sqlite3_exec(db, "PRAGMA foreign_keys=OFF;", NULL, NULL, NULL);
        }

        rc = sqlite3_exec(db, "BEGIN;", NULL, NULL, errmsg);
        if (rc != SQLITE_OK) { if (fk_was) sqlite3_exec(db, "PRAGMA foreign_keys=ON;", NULL, NULL, NULL); return rc; }

        rc = sqlite3_exec(db, set[i].sql, NULL, NULL, errmsg);
        if (rc == SQLITE_OK && rebuild) {
            /* Every row that refers to the rebuilt table still finds it. */
            char tbl[64] = "";
            const char *tn = set[i].sql + sizeof OCD_MIGRATE_REBUILD - 1;
            size_t tl = strcspn(tn, "\n");
            if (tl < sizeof tbl) { memcpy(tbl, tn, tl); tbl[tl] = '\0'; }
            sqlite3_stmt *ck = NULL;
            if (!tbl[0] || sqlite3_prepare_v2(db, "SELECT 1 FROM pragma_foreign_key_check WHERE \"parent\"=?1 LIMIT 1;",
                                              -1, &ck, NULL) != SQLITE_OK) rc = SQLITE_ERROR;
            else {
                sqlite3_bind_text(ck, 1, tbl, -1, SQLITE_STATIC);
                if (sqlite3_step(ck) == SQLITE_ROW) {
                    rc = SQLITE_CONSTRAINT;
                    if (errmsg) *errmsg = sqlite3_mprintf("migration %d left a row referring to no %s", set[i].version, tbl);
                }
            }
            sqlite3_finalize(ck);
        }
        if (rc == SQLITE_OK) {
            char *ins = sqlite3_mprintf(
                "INSERT INTO schema_version(version) VALUES(%d);", set[i].version);
            rc = sqlite3_exec(db, ins, NULL, NULL, errmsg);
            sqlite3_free(ins);
        }

        if (rc != SQLITE_OK) {
            sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL); /* leave db at `cur` */
            if (fk_was) sqlite3_exec(db, "PRAGMA foreign_keys=ON;", NULL, NULL, NULL);
            return rc;
        }

        rc = sqlite3_exec(db, "COMMIT;", NULL, NULL, errmsg);
        if (fk_was) sqlite3_exec(db, "PRAGMA foreign_keys=ON;", NULL, NULL, NULL);
        if (rc != SQLITE_OK) return rc;
        cur = set[i].version;
    }
    /* Past 0064 the identity's tables are made whenever they are not there: an
     * identity new beside data that already moved its rows out, or lost, is
     * begun empty rather than leaving the daemon nothing to read. */
    if (cur >= 64) return sqlite3_exec(db, IDENTITY_TABLES, NULL, NULL, errmsg);
    return SQLITE_OK;
}

int ocd_migrate_default(sqlite3 *db, char **errmsg) {
    if (errmsg) *errmsg = NULL;
    /* A database written by a newer daemon has tables this one does not know,
     * or knows in an older shape: running on it could lose what the newer one
     * kept. Refused before anything is written. */
    if (ocd_schema_version(db) > ocd_migrations[ocd_migrations_count - 1].version) return OCD_MIGRATE_TOO_NEW;
    return ocd_migrate(db, ocd_migrations, ocd_migrations_count, errmsg);
}
