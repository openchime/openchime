# OpenChime — Database Schema

The SQLite schema (ARCH-2) and how it evolves. The migration *mechanism* is
ARCH-27 (§1); the daemon applies migrations 0001–0089 (`libs/openchimed/src/ocd/migrate.c`,
`ocd_migrations`), in order, and new tables/columns arrive as later numbered
migrations, never as edits to an existing one. 0001 establishes the core
messaging tables; **0002** (§3) the authentication data model (sessions, local
credentials, invites, `users` role/avatar, [AUTH.md](./AUTH.md)); **0003** (§3a) the
`users.disabled` lockout flag; **0004** (§3b) reactions; **0005** (§3c) threads;
**0006** (§3d) FTS5 search; **0007** (§3e) delivery cursors; **0008** (§3f) the
persisted server TLS identity; **0009** (§3g) attachments; **0010–0011** (§3h/§3i)
incoming webhooks and the message display-name override; **0012** (§3j)
notification preferences and the DND window; **0013** (§3k) synced client
settings; **0014–0015** attachment tombstones and reclaim reason; **0016** (§3l)
the audit log; **0017** (§3m) enrollment; **0018** (§3n) push device
tokens; **0019** (§3o) the DM participant-set key; **0020** (§3p) the
unique channel name; **0021** (§3q) resolved @mentions; **0022** (§3r) pinned messages; **0023** (§3s) the channel-files index; **0024** (§3t) channel topic + archive; **0025** (§3u) saved items;
**0026** (§3v) channel mute + the delivery-cursor index; **0027** (§3w) profile
depth — custom status with expiry, title, timezone, avatar; **0028** (§3x) the
global notification default; **0029** (§3y) custom emoji; **0030–0031** (§3z)
drafts, then unaddressed drafts; **0032** (§3aa) scheduled messages;
**0033–0035** (§3j) the notification pause, the per-weekday schedule that
replaces the DND window, and keywords + priority people; **0036** (§3ab) thread
follows and per-thread read cursors; **0037** the attachment idempotency token;
**0038** (§3ac) link unfurls; **0039** (§3ad) the rest of the profile;
**0040** (§3ae) what a forward points at; **0041** (§3af) a video message's media row;
**0042** (§3ag) the author's voice and the rendered-audio cache; **0043** (§3ah)
a message's kind; **0044** (§3ai) OIDC identities; **0045** (§3aj) invites bound
to an address; **0046** (§3ak) a channel's description; **0047** (§3al) a
credential's version;
**0048** (§3am) user groups, and membership through them; **0049** (§3an) a
CA-issued TLS certificate and the ACME account behind it; **0050** (§3ao) the
daemon's issuer for its local accounts; **0051** (§3ap) alerts; **0052** (§3aq)
delete holds; **0053** (§3ar) TOTP and recovery codes; **0054** (§3as)
credential resets; **0055** (§3at) passkeys; **0056** (§3au) actions;
**0057–0059** (§3av–§3ax) summaries, their queue and notices; **0060** (§3ay)
no schema change, a mention-index point; **0061** (§3az) multi-use invites;
**0062** (§3ba) Argon2id credentials; **0063** (§3bb) encrypted DMs; **0064**
(§3bc) the identity in a database of its own; **0065** (§3bd) polls; **0066** (§3be) the workspace's own sender; **0067** (§3bf) whether a member set their own quiet hours; **0068** (§3bg) read receipts as a choice; **0069** (§3bh) an invitation's creation time; **0070** (§3bi) collapsed messages; **0071** (§3bj) the kind of principal; **0072** (§3bk) search without what spoilers hide; **0073** (§3bl) a reply also posted to the channel; **0074** (§3bm) following every thread in a conversation; **0075** (§3bn) reminders on saved items; **0076** (§3bo) active days; **0077** (§3bp) muted people; **0078** (§3bq) snippets; **0079** (§3br) blocks and DM privacy; **0080** (§3bs) profile fields; **0081** (§3bt) out of office; **0082** (§3bu) channel managers; **0083** (§3bv) custom emoji aliases; **0084** (§3bw) the channel of an audit entry; **0085** (§3bx) to-do lists; **0086** (§3by) exported copies of video messages; **0087** (§3bz) calls; **0088** (§3ca) image previews; **0089** (§3cb) which messages each read-aloud rendering speaks.

*Presence and typing are deliberately
schema-less — ephemeral in-memory net-thread state by design
(ARCH-67/68) — and will never get a table.*

Section ordering note: sections run in migration order, but columns a later
migration adds to a table are sometimes documented with that table's section
(0033–0035 in §3j, 0026 and 0028 also in §3j, 0037 in §3g, 0045, 0047, 0061 and 0062
also in §3, 0063's `channels.e2e` in §2), and 0014–0015 have no
letter. The list above is the authoritative order.

---

## 1. The migration mechanism (ARCH-27)

- Migrations are an ordered, embedded C array (`ocd_migrations` in
  `libs/openchimed/src/ocd/migrate.c`): `{ version, sql }`, versions strictly increasing from 1.
- On startup the daemon attaches its identity database (§3bc) and calls
  `ocd_migrate_default(db, …)`, which:
  0. refuses a database whose highest applied version is above the newest
     migration it has: one a newer daemon wrote (below);
  1. ensures a `schema_version` table exists;
  2. reads the highest applied version;
  3. for each embedded migration newer than that, runs it **in its own
     transaction** and records the version in `schema_version` on commit.
- **Atomicity and resume:** each migration is one transaction, so a failure
  rolls back that step and leaves the database at the last good version; a
  restart resumes from exactly there. This is why each step is independently
  committed rather than all-pending-in-one transaction.
- **Forward-only:** there are no down-migrations. Recovery from a bad migration
  is roll-forward (a new migration) or restore from the operator's own backup
  (ARCH-3), consistent with the island model (ARCH-4).
- **A newer database is refused.** An older daemon started on a database a newer
  one migrated would meet tables it does not know, or knows in an older shape,
  and could lose what the newer one kept. It writes nothing, says which version
  it found and which it knows, and exits with status 4, so whatever started it
  can tell "go back to the newer image, or to a copy this one wrote" from a
  failure. `openchimed --check-data PATH` asks the same question read-only;
  the image's entrypoint asks it before Litestream starts, since Litestream
  exits 1 for any failure of the daemon it runs (ARCH-39).

`schema_version`:

| column       | type    | notes                                        |
|--------------|---------|----------------------------------------------|
| `version`    | INTEGER | primary key; the migration number.           |
| `applied_at` | TEXT    | ISO-8601 UTC timestamp, defaulted on insert. |

---

## 2. Migration 0001 — core messaging tables

All timestamps are `INTEGER` milliseconds since the Unix epoch UTC (`*_ms`),
matching the wire protocol's `u64` time fields ([PROTOCOL.md](./PROTOCOL.md) §7).
Foreign keys are declared for integrity; the daemon runs with
`PRAGMA foreign_keys = ON`.

### `users`
A tenant user, provisioned by **either** auth mode (REQ-023) — `subject` is the
unique identity key, namespaced by source: `local:<username>` or
`oidc:<issuer>|<sub>` (ARCH-19), or `visitor:<opaque>` for a web visitor (§3bj). `id` is the tenant-local
`user_id` carried in `AUTH_OK` and `BROADCAST.author_id`. Columns added by later
migrations (0002, 0003, 0012/0033/0034, 0025, 0027, 0028, 0039, 0042) are
documented in their own sections below.

| column          | type    | notes                                            |
|-----------------|---------|--------------------------------------------------|
| `id`            | INTEGER | primary key (tenant-local user id).              |
| `subject`       | TEXT    | unique; `local:<username>` or `oidc:<issuer>\|<sub>`. |
| `email`         | TEXT    | from the token; display/convenience.             |
| `display_name`  | TEXT    | optional.                                        |
| `created_at_ms` | INTEGER | first seen.                                      |

### `channels`
A channel or a direct-message conversation (REQ-050). `is_public` distinguishes
open channels from private ones for the read/post gate in REQ-031. A **DM** is a
`kind='dm'` row with `name=NULL`, `is_public=0`, and its participants as members
— one for a self-DM (notes to self, REQ-055), two for a 1:1, or **three to nine
for a group DM** (REQ-056) — via `OPEN_DM` / `OPEN_GROUP_DM`, so
messaging/backfill/search reuse the ordinary membership path. A group DM is not a
second kind: it is the same `kind='dm'` row under the same `dm_key`, which is why
no migration and no second membership path were needed. The channel-management ops act only on `kind='channel'`.

| column          | type    | notes                                            |
|-----------------|---------|--------------------------------------------------|
| `id`            | INTEGER | primary key (the wire `channel_id`).             |
| `kind`          | TEXT    | `CHECK (kind IN ('channel','dm'))`.              |
| `name`          | TEXT    | null for DMs.                                     |
| `is_public`     | INTEGER | `0`/`1`; private channels are members-only.       |
| `created_at_ms` | INTEGER |                                                  |
| `e2e`           | INTEGER | `0`/`1`, added by migration 0063 (§3bb): `1` for an encrypted DM ([PRIVATE-DM.md](./PRIVATE-DM.md)), whose message bodies are ciphertext. Never changes on a row. |

### `channel_members`  — resolves REQ-031
Membership is independent of any tenant role. Only members may read/post in a
non-public channel; this table is that membership set. The channel-management
frames ([PROTOCOL.md](./PROTOCOL.md) §5.7) maintain it: create/join/invite insert rows,
leave/remove delete them, and posting to a *public* channel auto-joins the
sender. Public channels are readable/postable by any tenant user; private
channels are members-only, reachable only via `INVITE_TO_CHANNEL` (REQ-033) or
through a user group the channel has (`CHANNEL_ADD_GROUP`, §3am).
`membership_sync` in `libs/openchimed/src/ocd/dbwriter.c` is the only code that writes or
deletes a row, but for the purge of a closed encrypted DM (§3bb).

| column         | type    | notes                                    |
|----------------|---------|------------------------------------------|
| `channel_id`   | INTEGER | → `channels(id)`.                        |
| `user_id`      | INTEGER | → `users(id)`.                           |
| `joined_at_ms` | INTEGER |                                          |
|                |         | primary key `(channel_id, user_id)`.     |

### `messages`
`id` is the server-assigned, tenant-monotonic message id (ARCH-43) — declared
`AUTOINCREMENT` so ids never decrease even if a row were ever removed, which is
what makes ascending `id` equal accept order within a channel (REQ-092) and lets
backfill replay `id > cursor` (REQ-101). Deletion is a **tombstone**, not a row
removal (REQ-052): the body is nulled while author, timestamps, and id are kept
so thread links and reply counts don't break. `deleted_by` distinguishes a
self-delete from a moderator delete (REQ-032). Edits keep the original
`created_at_ms` and set `edited_at_ms` (REQ-051).

| column          | type    | notes                                                  |
|-----------------|---------|--------------------------------------------------------|
| `id`            | INTEGER | primary key `AUTOINCREMENT` (wire `message_id`).       |
| `channel_id`    | INTEGER | → `channels(id)`.                                      |
| `author_id`     | INTEGER | → `users(id)`.                                         |
| `body`          | TEXT    | `NULL` once tombstoned.                                |
| `created_at_ms` | INTEGER | server send time (REQ-050); unchanged by edits.        |
| `edited_at_ms`  | INTEGER | null unless edited (REQ-051).                          |
| `deleted_at_ms` | INTEGER | null unless tombstoned (REQ-052).                     |
| `deleted_by`    | INTEGER | → `users(id)`; author vs moderator (REQ-032).          |

Index `idx_messages_channel (channel_id, id)` serves per-channel ordered reads
and backfill (`WHERE channel_id = ? AND id > ? ORDER BY id`).

### `sent_messages`  — idempotency map (ARCH-44)
The dedup mapping for safe send-retry (REQ-093). A `SEND`'s
`(channel_id, idempotency_token)` is looked up here; a hit re-returns the
existing `message_id` instead of inserting a duplicate. Pruned after a bounded
window at runtime (target 24h, ARCH-44) — pruning is a delete job, not schema.

| column              | type    | notes                                        |
|---------------------|---------|----------------------------------------------|
| `channel_id`        | INTEGER |                                              |
| `idempotency_token` | BLOB    | the 16-byte client token ([PROTOCOL.md](./PROTOCOL.md) §7).   |
| `message_id`        | INTEGER | → `messages(id)`.                            |
| `created_at_ms`     | INTEGER | for the pruning window.                      |
|                     |         | primary key `(channel_id, idempotency_token)`.|

---

## 3. Migration 0002 — authentication, sessions, roles

Adds the tables the real auth design ([AUTH.md](./AUTH.md), ARCH-55–60) needs,
and extends `users`. Appended as `MIGRATION_0002` + a `{ 2, ... }` entry in
`ocd_migrations` — the runner is unchanged (§1). `users` gains columns via
`ALTER TABLE ADD COLUMN` (SQLite-supported; existing rows default).

### `users` (added columns)
`subject` remains the unique identity key, namespaced by source
(`oidc:<issuer>|<sub>` or `local:<username>`, ARCH-19).

| column       | type    | notes                                                     |
|--------------|---------|-----------------------------------------------------------|
| `role`       | TEXT    | `NOT NULL DEFAULT 'member' CHECK (role IN ('owner','admin','member'))` — tenant role (ARCH-60, REQ-030). |
| `avatar_key` | TEXT    | unused: the avatar is `avatar_attachment_id` (migration 0027, §3w); always null. |

### `sessions`  — daemon-issued sessions (ARCH-58)
The convergence point of both auth modes. Stores only the **hash** of the
session token, so a DB leak does not expose live sessions.

| column         | type    | notes                                                  |
|----------------|---------|--------------------------------------------------------|
| `id`           | INTEGER | primary key.                                           |
| `token_hash`   | BLOB    | `NOT NULL UNIQUE` — SHA-256 of the 32-byte session token. |
| `user_id`      | INTEGER | → `users(id)`.                                         |
| `created_at_ms`| INTEGER |                                                        |
| `expires_at_ms`| INTEGER | daemon-set lifetime (REQ-181).                         |
| `last_seen_ms` | INTEGER | updated on use.                                        |
| `device_label` | TEXT    | optional, for "log out other devices" (REQ-182).       |

Index `idx_sessions_user (user_id)`. Reconnect hashes the presented token and
looks it up here; logout/revoke deletes the row(s) (REQ-182).

### `local_credentials`  — local-mode passwords (ARCH-59)
Only local users have a row. Argon2id ([AUTH.md](./AUTH.md) §2); never a plaintext password.

| column        | type    | notes                                                   |
|---------------|---------|---------------------------------------------------------|
| `user_id`     | INTEGER | primary key, → `users(id)`.                             |
| `salt`        | BLOB    | per-user random salt.                                   |
| `kdf`         | TEXT    | the hash's settings, `argon2id$v=19$m=19456,t=2,p=1` (migration 0062): the memory cost is read from the row, so it can be raised; any other algorithm, version, pass or lane count matches no password. |
| `hash`        | BLOB    | the derived key.                                        |
| `updated_at_ms`| INTEGER |                                                        |
| `version`     | INTEGER | `NOT NULL DEFAULT 0` — from `credential_version_seq`, new on every write (migration 0047). |

### `invites`  — local-mode account creation (ARCH-59, REQ-033)
An owner/admin issues an invite; the invitee sets a password by presenting it.

| column        | type    | notes                                                   |
|---------------|---------|---------------------------------------------------------|
| `token_hash`  | BLOB    | primary key — SHA-256 of the invite token.              |
| `created_by`  | INTEGER | → `users(id)`.                                          |
| `role`        | TEXT    | role the invitee will receive.                          |
| `expires_at_ms`| INTEGER |                                                        |
| `consumed_at_ms`| INTEGER | null until the last use is taken.                     |
| `email`       | TEXT    | null for a bearer invite (migration 0045, §3aj).        |
| `uses`, `used`| INTEGER | how many may redeem it, and how many have (migration 0061, §3az). |
| `created_at_ms`| INTEGER | when the invitation was made; null for one made before migration 0069 (§3bh), listed as `0`. |

The `invites` and `local_credentials` tables are exercised by the tenant-admin
wire ops ([PROTOCOL.md](./PROTOCOL.md) §5.8): `INVITE_USER` inserts an `invites` row and the
sign-up page ([AUTH.md](./AUTH.md) §8.10) consumes it while creating the account.

---

## 3a. Migration 0003 — member removal

`REMOVE_USER` (REQ-033) locks a member out of the tenant rather than deleting
their row (which authored messages/tombstones still reference). Appended as
`MIGRATION_0003` + a `{ 3, ... }` entry in `ocd_migrations`.

### `users` (added column)

| column     | type    | notes                                                        |
|------------|---------|--------------------------------------------------------------|
| `disabled` | INTEGER | `NOT NULL DEFAULT 0 CHECK (disabled IN (0,1))` — `1` once removed (deactivated); every auth path (local/session/oidc) refuses a disabled user. Removal also deletes the user's `sessions`, `local_credentials`, `device_tokens`, `drafts`, `scheduled_messages` and `user_group_members`, disables the webhooks they created, and their `channel_members` rows except in DMs and group DMs, which keep them. No message, pin, mention, action or channel is deleted. |

---

## 3b. Migration 0004 — reactions

Emoji reactions (REQ-070/071), added as `MIGRATION_0004`.

### `reactions`
The composite primary key enforces REQ-070's "one reaction of a given emoji per
user per message": an add is `INSERT OR IGNORE` (no stacking), a remove is a
delete (toggle), and the aggregate per emoji is a `COUNT(*)`. A message tombstone
(REQ-052) deletes its reaction rows.

| column          | type    | notes                                            |
|-----------------|---------|--------------------------------------------------|
| `message_id`    | INTEGER | → `messages(id)`.                                |
| `user_id`       | INTEGER | → `users(id)`.                                   |
| `emoji`         | TEXT    | the reacted emoji (≤ 32 bytes on the wire).       |
| `created_at_ms` | INTEGER |                                                  |
|                 |         | primary key `(message_id, user_id, emoji)`.      |

Index `idx_reactions_message (message_id)` serves per-message aggregation and the
`LIST_REACTIONS` inspection query ([PROTOCOL.md](./PROTOCOL.md) §5.9).

---

## 3c. Migration 0005 — threads

Message threads (REQ-060), added as `MIGRATION_0005`.

### `messages` (added column)

| column      | type    | notes                                                     |
|-------------|---------|-----------------------------------------------------------|
| `parent_id` | INTEGER | → `messages(id)`; `NULL` for a top-level message. A reply threads under a **top-level root** (replying to a reply flattens to that reply's root), so `parent_id` always names a top-level message. Existing rows default to `NULL`. |

Index `idx_messages_parent (parent_id, id)` serves the per-thread reply query
(`LIST_THREAD`) and the reply-count subqueries. The main-scroll backfill filters
`parent_id IS NULL` so replies never appear inline ([PROTOCOL.md](./PROTOCOL.md) §5.10).

---

## 3d. Migration 0006 — full-text search

Full-text search over message bodies (REQ-080, ARCH-15), added as
`MIGRATION_0006`. Requires FTS5, which the vendored SQLite (`external/sqlite`) is
built with (`-DSQLITE_ENABLE_FTS5`, tools/make/deps.mk).

### `messages_fts`  (FTS5 virtual table)
An **external-content** FTS5 index (`content='messages', content_rowid='id'`)
over `messages.body` — it stores only the inverted index, not a copy of the
bodies. Three triggers keep it in sync:

- `messages_fts_ai` (after insert) indexes a new message;
- `messages_fts_au` (after update) re-indexes on edit and drops the text on
  tombstone (body → NULL);
- `messages_fts_ad` (after delete) removes the entry.

Since migration 0063 (§3bb) all three skip a message in an encrypted DM, and
since 0072 (§3bk) they index the body without what its spoilers hide.

The migration seeds the index from existing rows. `SEARCH` ([PROTOCOL.md](./PROTOCOL.md) §5.11)
joins `messages_fts MATCH ?` back to `messages`/`channels`, filters tombstones
and to the user's readable channels (REQ-031), and returns `snippet()` excerpts
newest-first.

---

## 3e. Migration 0007 — delivery cursors

Server-side delivery accounting (REQ-090); see the server-robustness notes in
REQ-090. A `delivery_cursors` row per `(user, channel)` advanced by
`CLIENT_ACK` so a cursorless backfill can resume where the user left off.

### `delivery_cursors`
- `(user_id, channel_id)` (PK) — one row per user per channel.
- `message_id` (INTEGER) — the highest cumulatively acked message id.
- `updated_at_ms` (INTEGER) — when it last advanced.

---

## 3f. Migration 0008 — server identity

Persists the daemon's self-signed TLS identity across restart/restore, so the
fingerprint people trusted (ARCH-10) survives a redeploy.

### `server_identity`
- `id` (INTEGER PK, `CHECK (id = 1)`) — a single-row table; the daemon has one
  identity.
- `cert_pem` / `key_pem` (TEXT) — the self-signed certificate and its private
  key, PEM-encoded; what makes a trusted fingerprint survive a restore onto a
  new box (ARCH-66b). Since migration 0064 this table lives in the identity
  database (`ident.server_identity`, §3bc).
- `created_at_ms` (INTEGER) — when the identity was generated.

---

## 3g. Migration 0009 — attachments (REQ-140, ARCH-17/69/70)

Attachment **bytes live in object storage, never in SQLite** — this table holds
only the pointer and metadata. Bytes are proxied through the daemon in chunks
([PROTOCOL.md](./PROTOCOL.md) §5.14); this row is the durable record the transfer produces.

### `attachments`
- `id` (PK) — the `attachment_id` on the wire.
- `channel_id` (FK `channels`) — the channel/DM the upload targeted; access
  control derives from this via the message it is linked to (REQ-141).
- `message_id` (FK `messages`, nullable) — the message that published the
  attachment. **NULL while pending** (uploaded but not yet referenced); set when
  a `SEND`/`SEND_REPLY` references the id.
- `uploader_id` (FK `users`) — who uploaded it; the only user allowed to link a
  pending attachment.
- `storage_key` (TEXT) — opaque object-storage key (never exposed on the wire).
- `idem_token` (BLOB, nullable, migration 0037) — the 16-byte token from
  `UPLOAD_BEGIN`, with a **partial** `UNIQUE (channel_id, uploader_id,
  idem_token) WHERE idem_token IS NOT NULL`, which is what makes a retried
  declaration return the first row instead of minting a second. The **uploader
  is in the key**, where `sent_messages` needs only `(channel, token)`: replaying
  a SEND token returns a message id, while replaying this one returns a storage
  key the net loop opens for *writing*, so a lookup that ignored the uploader
  would let one member stream over another's attachment. The row already records
  its owner as the only user allowed to link it (above), and the index matches
  the lookup exactly so the two cannot disagree about what "already declared"
  means. Held here rather than in a
  `sent_messages`-style side map because an attachment is *reclaimable*
  (REQ-215/217): a map row would outlive the attachment the storage sweep
  deleted and hand a client back an id for something gone. NULL on every row
  predating the migration, and NULLs do not collide in a UNIQUE index.
- `filename`, `mime` (TEXT) — original name and declared content type.
- `alt_text` (TEXT, migration 0097) — an image's description, `''` for none (§3cj).
- `size` (INTEGER) — byte length, verified against the streamed total on
  `UPLOAD_END`.
- `sha256` (BLOB) — content digest, returned in `UPLOAD_OK` / `DOWNLOAD_INFO`.
- `created_at_ms` (INTEGER) — upload time; drives the orphan sweep of pending rows
  whose blob was never finalized/linked (time-gated, like `sent_messages`
  pruning, ARCH-44/70).

Indexed by `message_id` (fetch a message's attachments for delivery/backfill)
and by `(uploader_id, created_at_ms)` (sweep abandoned pending uploads). A committed
attachment's lifetime is tied to its message: a tombstoned/deleted message's
attachment blob is eligible for removal (REQ-141, "as long as the message
exists").

---

## 3h. Migration 0010 — incoming webhooks (REQ-170, ARCH-32/71)

Lets an uncontrolled third party post a message into one channel over the HTTP
endpoint without a user session or JWT.

### `webhooks`
- `id` (PK) — the webhook id (returned to the creating client).
- `channel_id` (FK `channels`) — the single channel this token may post to.
- `creator_id` (FK `users`) — the member who minted it; posts are attributed to
  this user.
- `token_hash` (BLOB) — **SHA-256 of the 32-byte token**, never the token
  itself (the raw value is shown once at creation, like a session — ARCH-58).
- `label` (TEXT) — a human note (e.g. "GitHub CI").
- `disabled` (INTEGER 0/1) — a soft off switch; a disabled token 404s.
- `created_at_ms` (INTEGER).

A **unique index on `token_hash`** makes the per-request HTTP-side lookup a
single indexed probe and forbids duplicate tokens.

---

## 3i. Migration 0011 — message display-name override (REQ-170)

`ALTER TABLE messages ADD COLUMN author_name TEXT;` — NULL for an ordinary
message (the client renders the `author_id` user's own name), set to the
webhook's label for a webhook post so it shows as e.g. "GitHub CI". Persisting it
on the message (not just the live broadcast) keeps the name consistent through
backfill. A metadata-only default-NULL add.

---

## 3j. Migration 0012 — notification preferences (REQ-130/131, ARCH-72)

Server-authoritative notification settings, synced across a user's devices.

### `notification_prefs`
- `(user_id, channel_id)` (PK) — one row per user per channel.
- `level` (INTEGER 0/1/2) — 0 all, 1 mentions-only, 2 none. An **absent row falls
  back to `users.notify_default`** (migration 0028, REQ-134), not to a hardcoded
  "all", so the table stays sparse and the per-user default is what fills the
  gap: the push query reads `COALESCE(np.level, u.notify_default)`.
- `muted` (INTEGER 0/1, migration 0026) — distinct from `level`. Level decides
  whether the daemon notifies; mute additionally de-emphasises the sidebar row
  and drops the conversation from the unread badge (REQ-137). Push excludes a
  muted channel unconditionally, so mute outranks both the level and a priority
  person.
- `muted_until_ms` (INTEGER, migration 0093) — when a timed mute ends; `0` is a
  mute with no end. See §3cf.

### `users` (added columns)
- `dnd_mode` (INTEGER 0-3, migration 0034) — the notification schedule (REQ-136):
  `0` off, `1` every day, `2` weekdays, `3` custom. It **replaced** `dnd_enabled`,
  which is dropped.
- `allow_start_min`, `allow_end_min` (INTEGER) — the daily window as minutes of
  day, wrapping past midnight when `start > end`. Renamed from `dnd_start_min`/
  `dnd_end_min` in migration 0034 **because the sense flipped**: this is the range
  in which notifications are **allowed**, the complement of the quiet window it
  replaced. Existing values were swapped as they were carried forward. Suppresses
  push, not in-app unread.
- `tz_offset_min` (INTEGER, migration 0034) — minutes east of UTC. A per-weekday window is only
  meaningful on the user's local calendar day, and the daemon cannot resolve an
  IANA zone per push (ARCH-103). **The app-core refreshes it on every connect**
  (`SET_TZ_OFFSET`, sent straight after `AUTH_OK` so no frontend has to
  remember to), and it also rides `SET_SCHEDULE` — so travel and
  daylight-saving turnover correct themselves at the next connect.
- `dnd_until_ms` (INTEGER, migration 0033) — a **pause** (REQ-278): the absolute
  instant it ends, `0` for none. A different type from the window above, not a
  longer version of it — the window is periodic by construction, this is one
  moment, and neither can express the other, which is why "do not disturb until
  5pm" was unbuildable with the window alone.

  **Enforced on read**, the pattern migration 0027 proved for status expiry: a
  stamp that has passed reads as absent everywhere (the push worker, the auth
  result, the prefs snapshot), so a client that is not running to clear its own
  state costs nothing and there is no sweep to keep correct. Ending a pause early
  writes `0` — the same op with 0 minutes, not a second one.

### `notify_schedule` (migration 0034)
- `(user_id, weekday)` (PK), `enabled`, `start_min`, `end_min` — used by
  **custom** mode only. Sparse on purpose: no row for a day means that day is
  quiet, so a schedule listing Monday to Friday is a statement about the weekend
  too rather than an omission.

### `thread_follows`, `thread_reads` (migration 0036)
- `thread_follows (user_id, root_id)` + `channel_id`, `state`, `updated_ms` — **overrides only**
  (REQ-062, ARCH-104). Participation is derived from `messages.parent_id`: you are
  in a thread if you wrote its root or a reply. `state` 1 is an explicit follow of
  one you did not write in, `state` 0 an explicit unfollow of one you did — and
  the unfollow outranks participation, which is what "turn off replies" means.
- `thread_reads (user_id, root_id)` + `last_read_reply_id`, `updated_ms` — a per-thread cursor,
  advancing only. It cannot be derived from `delivery_cursors`: that advances when
  the CHANNEL is read, and thread replies are deliberately not in the main scroll
  (REQ-060), so the channel cursor sweeps past replies nobody has seen.

### `notify_keywords`, `priority_people` (migration 0035)
- `notify_keywords (user_id, term)` — one term per row, stored lowercased.
  Matching is case-insensitive and **exact** ("deploy" does not match
  "deployment"), done by `libs/octext/src/oct/mention.c` and never by SQL, because the client
  has to highlight precisely what the server notified on (REQ-135, ARCH-103).
- `priority_people (user_id, person_id)` — a relation, not a level: every other
  notification setting says *where*, this one says *who*. Pierces a level and a
  pause, never a mute.
- A keyword hit is written into **`mentions`** with `kind = 4`, so the push
  query, the activity feed and the reader's highlight all keep working with no
  further change.

**Email notifications** (REQ-365–370, ARCH-126) will add, in migrations of
their own: a person's mention email and digest settings beside these, the
workspace's switches and member defaults on its settings, the outbox, and what
holds back the next mention email per conversation and the next digest. Their
shape is [EMAIL.md](./EMAIL.md) §2, §4 and §6; each is documented here with its
migration.

---

## 3k. Migration 0013 — synced client settings

The daemon-side layer of the client's config: portable, cross-device UI prefs a
frontend chooses to sync (the machine-local `~/.config/openchime/config` still
holds terminal-bound defaults; the synced value, when present, wins). Opaque
key/value storage — the daemon stores and fans it back, the frontend owns the
meaning ([PROTOCOL.md](./PROTOCOL.md): `SET_CLIENT_SETTING` / `LIST_CLIENT_SETTINGS` /
`CLIENT_SETTINGS`).

### `client_settings`
- `(user_id, client_type, key)` (PK) — one value per user, per frontend bucket,
  per key. `client_type` (`tui` or `gui`) partitions the store so
  one frontend's prefs never collide with another's.
- `value` (TEXT) — the setting value; an empty value on `SET` deletes the row, so
  the bucket stays sparse and a deleted key falls back to the client's file
  default.
- `updated_ms` (INTEGER) — last-write timestamp (last-writer-wins; no vector
  clock — these are single-user, low-contention prefs).

A `SET` returns a fresh bucket snapshot, which the daemon fans to **all** of the
user's live connections; each client folds only the snapshot whose `client_type`
matches its own, so a change on one device reaches the user's other same-type
devices.

## Migrations 0014–0015 — attachment tombstones

`attachments.reclaimed_at_ms` (0 = the blob is present) plus an index on
`(reclaimed_at_ms, created_at_ms)` for the maintenance pass's oldest-first scan
(REQ-215/217, ARCH-77/78).

When storage pressure evicts a blob or it ages past the configured maximum, the
**bytes** go but the **row stays**, stamped with when it was reclaimed. A
client then renders "no longer available" instead of failing an opaque
download, and message history (REQ-053) is untouched — only attachment bytes
are ever removed, never messages.

Migration 0015 adds `reclaim_reason` (1 orphan, 2 aged out, 3 evicted under
pressure; and since 0087, 4, a call's recording deleted by its starter or an
admin). The table already recorded *when* a blob went; this records *which
tier took it*, which makes REQ-215's audit trail a query against a table we
already keep rather than a second, ever-growing log — and eviction is
default-on and destroys data nobody approved individually, so being able to ask
exactly what it took matters.

Ordering note: the row is tombstoned by the writer *before* the transfer pool
deletes the bytes. A crash between the two leaves an orphaned blob, which the
next orphan sweep collects. That asymmetry is deliberate — dangling metadata
pointing at bytes that are gone is a visible bug, whereas a stray blob is
merely wasted space.

## 3l. Migration 0016 — audit log (REQ-251, ARCH-79)

A bounded, queryable record of security-sensitive events (auth failures, admin and
moderation actions, account changes) for owner/admin review — never message content.

### `audit_log`
- `id` (INTEGER PK, AUTOINCREMENT); `at_ms` (event time).
- `family` (INTEGER) — 1 admin, 2 account, 3 security, 4 moderation, 5 MCP access ([MCP.md](./MCP.md) §11, kept 365 days whatever the others' age), 6 content check (send-time DLP's decisions, [DLP.md](./DLP.md) §8: never what was written).
- `action` (TEXT) — e.g. `auth.failed`, `webhook.create`.
- `actor_id` / `actor_name` — the actor (NULL id for an unauthenticated event; the name
  is denormalized so a later-removed actor is still legible).
- `target_id` / `target`; `outcome` (1 ok, 0 denied/failed); `detail` (TEXT).
- `channel_id` (INTEGER, nullable; migration 0084, §3bw) — the channel the entry
  happened in.
- Indexes on `(family, at_ms)` and `(at_ms)`. Entries age out after 365 days on the
  maintenance pass, family by family (ARCH-79); the read path pages newest-first.

## 3m. Migration 0017 — enrollment (ARCH-84)

A single-row table holding the box's enrollment identity, so an enrolled box
keeps its audience + key across restarts (the same key-survival pattern as the TLS
identity, ARCH-66b).

### `enrollment`
- `id` (INTEGER PK, `CHECK (id = 1)`) — one row.
- `privkey_pem` (TEXT) — the daemon's ECDSA-P256 enrollment private key (the public half
  lives only in central).
- `audience` (TEXT) — the opaque `ws_…` audience id (also the OIDC `aud`).
- `state` (TEXT) — `pending` | `active`.
- `activated_at_ms` (nullable) / `created_at_ms`.

Since migration 0064 this table is in the identity database (`ident.enrollment`, §3bc).

## 3n. Migration 0018 — push device tokens (REQ-132/133, ARCH-85)

The daemon owns the mobile-push device registry — central's push gateway is a
stateless relay that stores nothing (REQ-041). A client registers its APNs/FCM token
over its authenticated connection (`REGISTER_DEVICE_TOKEN`), the emitter reads it to
decide who to notify, and prunes it when the gateway reports it stale.

### `device_tokens`
- `id` (INTEGER PK, AUTOINCREMENT).
- `user_id` (INTEGER → `users.id`) — the owner; a removed member's rows go with them.
- `platform` (TEXT) — `apns` | `fcm`.
- `token` (TEXT) — the provider device token (an opaque device handle, not identity).
- `created_at_ms` / `last_seen_ms` (INTEGER) — first registration / last refresh.
- `UNIQUE(user_id, token)` — re-registering the same token upserts `last_seen_ms`;
  index on `user_id` for the recipient join.

---

## 3o. Migration 0019 — a DM's participant set is its identity (REQ-050/055)

Adds `channels.dm_key` and a **partial unique index** over it
(`WHERE dm_key IS NOT NULL`, so named channels are unconstrained).

- `dm_key` (TEXT) — the participant ids, sorted, as `"1"` for a self-DM or
  `"1,2"` for a pair. Written by `process_open_dm` and matched with one indexed
  probe.

*Why.* A DM identified only by its membership rows — a count-join asserting
"exactly these participants" — is fragile: **anything that deletes a membership
row leaves a DM the lookup can no longer match**, and the next
`OPEN_DM` creates a *duplicate conversation*. Making the participant set a
unique key means the duplicate state cannot be represented at all, rather than
being prevented by every write path remembering to.

The backfill uses `MIN`/`MAX` rather than `group_concat`, whose ordering SQLite
does not guarantee — the key must be byte-identical to the one the daemon
computes. A DM holds one participant (self-DM), two, or up to nine for a group DM
(`OCW_MAX_GROUP_DM` is 8 others plus the caller) — the same key over a longer
sorted list, which is exactly why group DMs (REQ-056) needed no migration.

*Pre-existing violations are deleted, not merged* — this shipped before any
release, and merging two conversations is a judgement no migration should make
silently. Member-less DM channels go; where a participant set is duplicated only
the oldest channel survives, with the others' messages and membership removed.

---

## 3p. Migration 0020 — a channel name is unique (REQ-036)

Adds a **partial unique index** on `lower(name)` `WHERE kind='channel'`, so two
`#test` channels cannot coexist and `#Test` cannot shadow `#test`. DMs are
excluded because their `name` is legitimately NULL.

*Why.* Without the index, same-named channels accumulate and are
indistinguishable in the sidebar. This is the same defect class as
§3o: the constraint belongs in the schema, where it cannot be forgotten, rather
than in the one write path that happens to remember it. The daemon also
pre-checks and returns `CHANNEL_EXISTS` (3017) so the client gets a usable
message instead of a constraint failure.

*Pre-existing duplicates are deleted, keeping the lowest id* — the same
pre-release reasoning as §3o. Deletion walks every table that references
`channels` or the affected `messages` (`sent_messages`, `reactions`,
`attachments`, `webhooks`, `notification_prefs`, `delivery_cursors`,
`messages`, `channel_members`) in dependency order: a missed reference aborts the migration
on a foreign-key constraint, which fails the daemon at boot rather than
degrading.

---

## 3q. Migration 0021 — resolved @mentions (REQ-221, ARCH-89)

```sql
CREATE TABLE mentions (
  message_id INTEGER NOT NULL REFERENCES messages(id),
  channel_id INTEGER NOT NULL REFERENCES channels(id),
  user_id    INTEGER REFERENCES users(id),   — NULL for a broadcast audience
  kind       INTEGER NOT NULL,               — 0 user, 1 here, 2 channel, 3 everyone
  span_start INTEGER NOT NULL,               — byte offset of '@' in the body
  span_len   INTEGER NOT NULL,
  created_at_ms INTEGER NOT NULL);
```

with indexes on `(user_id, message_id)` (a user's mention feed, REQ-139),
`(message_id)` (the push gate) and `(channel_id, message_id)`. Later: kind 4 is
a keyword hit (§3j) and kind 5 a group mention, with `group_id` (migration 0048,
§3am).

*Why a table and not a body encoding.* The body stays plain UTF-8 (REQ-054) with
the literal `@alice`, so it remains readable in the database, in a webhook
payload, in a log line, and to FTS5 (§3d). The resolved id — the part that must
survive a display-name change — lives here beside it, which is what ARCH-89
records. `user_id` is NULL for `@here`/`@channel`/`@everyone`: the audience is
the channel's membership, which is already a table.

*Rows are written by the daemon at send time*, resolving each name
case-insensitively against the channel's members; in a public channel a matching
non-member is mentioned too (REQ-288), since they can open the message, while in
a private channel or DM a non-member is not, so nobody is notified about a
message they cannot open. The sender is told of names that reached nobody in the
channel (REQ-287). `process_remove_user` (REQ-033) deletes no mention: a removed
member's messages, and the conversations they were in, all stay.

---

## 3r. Migration 0022 — pinned messages (REQ-230, ARCH-90)

```sql
CREATE TABLE pins (
  message_id    INTEGER PRIMARY KEY REFERENCES messages(id),
  channel_id    INTEGER NOT NULL REFERENCES channels(id),
  pinned_by     INTEGER REFERENCES users(id),   — nullable: the pin outlives the pinner
  created_at_ms INTEGER NOT NULL);
CREATE INDEX idx_pins_channel ON pins(channel_id, created_at_ms DESC);
```

*Why `message_id` is the primary key.* A pin belongs to the **channel**, not to
the person who placed it — every member sees the same set — so a message is
pinned or it is not. Pinning twice is a no-op rather than a second row. This is
precisely what will separate a pin from a **saved item** (REQ-231), which is
per-user and private; the two read alike in a menu and are opposite in the
schema.

*`pinned_by` is nullable* for the same reason: it is attribution, not ownership,
and the pin must survive the account that placed it. Removing a user (REQ-033)
disables rather than deletes the row (§3a), so this does not dangle in practice,
and their DMs keep their pins, as they keep their messages.

*`channel_id` is denormalised* from the message exactly as in §3q: listing a
channel's pins is the hot path and should not need a join to know what it can
see. The index is descending on time because the list is newest-pin-first.

*The 100-per-channel cap lives in the daemon*, not in a constraint: SQLite
cannot express "at most N rows per group" without a trigger, and the check has
to distinguish a new pin from a re-pin — which is application logic, and is
tested as such.

*A delete removes the pin* (a tombstone has nothing to pin to, REQ-052), and a
restore does not bring it back.

---

## 3s. Migration 0023 — reading a channel's files (REQ-143, ARCH-91)

```sql
CREATE INDEX idx_attachments_channel ON attachments(channel_id, created_at_ms DESC)
  WHERE message_id IS NOT NULL;
```

No new columns: §3g's `attachments` has carried `channel_id` since it was
created. What was missing is an index for reading them *that* way — 0009 indexes
by message and by uploader, so "this channel's files, newest first" was a full
scan of every attachment in the workspace.

*Partial on `message_id`*: a pending upload has no message yet and is not a
shared file, so keeping those rows out of the index keeps it to exactly what the
query reads.

The member roster (REQ-031) needed no migration at all — `channel_members` is
keyed `(channel_id, user_id)`, so listing one channel's members already reads a
prefix of the primary key.

---

## 3t. Migration 0024 — channel topic and archive (REQ-034/035/036, ARCH-93)

```sql
ALTER TABLE channels ADD COLUMN topic TEXT;
ALTER TABLE channels ADD COLUMN archived_at_ms INTEGER;
CREATE INDEX idx_channels_archived ON channels(archived_at_ms);
```

*Two columns for three features.* **Rename needs no column at all** — the name
was always mutable and everything durable keys on `channels.id`, so a rename is
an `UPDATE`. There is deliberately **no name-history table**: ARCH-93 records why
(permalinks must key on ids).

*`archived_at_ms` non-NULL is the flag*, rather than a boolean beside a date. One
column cannot disagree with itself, "when was this archived" comes free, and
unarchive is a single NULL write.

*`topic`* is NULL or `''` for "none" — the writer stores NULL when given an empty
string, so the two spellings do not both end up in the table.

The index is on `archived_at_ms` because the sidebar's default query is "channels
I can see that are **not** archived".

---

## 3u. Migration 0025 — saved items, and the activity watermark (REQ-231/139, ARCH-95)

```sql
CREATE TABLE saved_items (
  user_id       INTEGER NOT NULL REFERENCES users(id),
  message_id    INTEGER NOT NULL REFERENCES messages(id),
  created_at_ms INTEGER NOT NULL,
  PRIMARY KEY (user_id, message_id));
CREATE INDEX idx_saved_user ON saved_items(user_id, created_at_ms DESC);

ALTER TABLE users ADD COLUMN activity_seen_ms INTEGER NOT NULL DEFAULT 0;
```

*The mirror of pins.* §3r keys a pin on the **message alone** because a pin
belongs to the channel; a saved item is keyed on **(user, message)** because it
belongs to a person. Same gesture, opposite ownership — and the reason ARCH-90
wrote the distinction down before this table existed.

*The activity feed has no table.* It is a query over rows that already exist and
are already indexed (`idx_mentions_user` was built by §3q for exactly this read).
What a query cannot cheaply carry is read state, so `activity_seen_ms` is the
whole of it: one watermark per user, stamped when the feed is opened, enough to
mark what is new. Per-item read/dismiss is the point at which a table would earn
its place — see ARCH-95.

---

## 3v. Migration 0026 — mute, and the read-cursor index (REQ-137/235)

```sql
ALTER TABLE notification_prefs ADD COLUMN muted INTEGER NOT NULL DEFAULT 0
  CHECK (muted IN (0,1));
CREATE INDEX IF NOT EXISTS idx_cursors_user ON delivery_cursors(user_id, channel_id);
```

*Mute is a column, not a fourth level.* `level` decides whether the daemon
notifies; mute additionally de-emphasises the sidebar row and drops the unread
badge. The two are independent because a user can want a channel quiet but still
countable, or countable but silent.

*The index serves mark-unread.* `process_client_ack` upserts
`MAX(message_id, excluded.message_id)`, so the read cursor is monotonic by
construction and a replayed ack can never move it backwards — a correctness
property worth keeping, which is why marking unread gets its own op
(`SET_READ_CURSOR`) rather than reusing the ack. The cursor needs no schema
change; this index is what makes recomputing "unread from here" cheap.

## 3w. Migration 0027 — profile depth and custom status (REQ-240/241/122)

```sql
ALTER TABLE users ADD COLUMN status_emoji TEXT;
ALTER TABLE users ADD COLUMN status_text TEXT;
ALTER TABLE users ADD COLUMN status_expires_ms INTEGER NOT NULL DEFAULT 0;
ALTER TABLE users ADD COLUMN title TEXT;
ALTER TABLE users ADD COLUMN timezone TEXT;
ALTER TABLE users ADD COLUMN avatar_attachment_id INTEGER;
```

All on `users`: they are facts about a person and there is exactly one row per
person, so a side table would buy nothing but a join.

`status_expires_ms` is why a status is not two text columns. "In a meeting until
3pm" has to stop being true on its own, and a client cannot be trusted to clear
it because it may not be running — so the daemon **enforces expiry on read**, and
`0` means no expiry. That pattern is reused for the notification pause (§3j,
migration 0033).

The avatar is an **attachment id**, not a blob column: the attachment store
already handles upload, the size cap and reclamation (REQ-215,
ARCH-78), and a second image path would reimplement all of it. Reclamation
excludes avatars, which building them exposed.

*The roster carries them too* (REQ-289). `title`, `timezone`, `status_emoji` and
`status_text` travel on `USER_LIST` as well as `PROFILE_INFO` — `PROFILE_INFO`
is sent only to the user who edited them, so the roster is the one place every
client learns everyone else's. Expired status reads as absent there too,
applying `build_profile`'s rule in the second place that needs it.

## 3x. Migration 0028 — the global notification default (REQ-134)

```sql
ALTER TABLE users ADD COLUMN notify_default INTEGER NOT NULL DEFAULT 0
  CHECK (notify_default IN (0,1,2));
```

`notification_prefs` is a per-channel **override**, so a channel the user has
never touched had no answer but a compiled-in constant — which the user could not
change. One column on `users` supplies it, per-channel rows keep overriding it,
and the push query reads `COALESCE(np.level, u.notify_default)`. Storage is on
`users` rather than a sentinel row in `notification_prefs`: a default is a
property of the person, and a `channel_id` of 0 in a table keyed by channel is a
trap for every later query.

## 3y. Migration 0029 — custom emoji (REQ-072)

```sql
CREATE TABLE custom_emoji (
  name          TEXT PRIMARY KEY,
  attachment_id INTEGER NOT NULL REFERENCES attachments(id),
  created_by    INTEGER NOT NULL REFERENCES users(id),
  created_at_ms INTEGER NOT NULL);
```

**The name is the identity** and the namespace is flat and workspace-wide, so
`:shipit:` means one image or every message containing it is ambiguous. A
duplicate is refused rather than replacing the image existing messages already
refer to. The image is an attachment id for the same reason an avatar is (§3w).
Any member may add one; deleting is the creator or an admin, because deletion
breaks every message that used the shortcode.

## 3z. Migrations 0030–0031 — drafts, addressed and unaddressed (REQ-223/229, ARCH-101)

0030 created the table keyed on the conversation. **0031 rebuilt it** so a draft
may exist before it has a recipient (REQ-229's New Message pane autosaves before
you choose one), which the original primary key could not express:

```sql
CREATE TABLE drafts (
  id          INTEGER PRIMARY KEY,
  user_id     INTEGER NOT NULL REFERENCES users(id),
  channel_id  INTEGER REFERENCES channels(id),   — NULL = unaddressed
  thread_root INTEGER NOT NULL DEFAULT 0,
  recipients  TEXT    NOT NULL DEFAULT '',
  body        TEXT    NOT NULL,
  updated_ms  INTEGER NOT NULL);
CREATE UNIQUE INDEX idx_drafts_conv ON drafts(user_id, channel_id, thread_root)
  WHERE channel_id IS NOT NULL;
CREATE INDEX idx_drafts_user ON drafts(user_id, updated_ms DESC);
```

The addressed case keeps exactly its old shape through the **partial unique
index** rather than through the primary key, so one conversation still holds at
most one draft while an unaddressed draft — `channel_id` NULL, its `recipients`
beside it — is representable and repeatable. The surrogate `id` is what the wire
returns so a client can address a specific unaddressed draft.

*Its own table, not the `client_settings` bucket.* That bucket was the cheap
answer and is wrong twice: it is keyed `(user, client_type, key)` and
**partitioned per frontend by design**, so a draft written in the GUI would be
invisible in the TUI — the opposite of REQ-223's "synced across that user's
devices" — and its own notes here describe its contents as low-contention
*prefs*, while a draft is the one thing we would put there that the user typed as
a **message**.

*Two indexes, each with a job.* `idx_drafts_conv` enforces one draft per
conversation (and only for addressed drafts, which is what the `WHERE` clause
buys); `idx_drafts_user` orders "all my drafts, newest first", which is what the
Drafts pane asks for.

*`thread_root` is in the key from the start*, 0 meaning the channel itself. The
thread pane shares the one composer, so clients write 0, but the costs are
asymmetric: one column, against a migration on a table of
**user content** plus a change to two wire ops that shipped clients already
speak.

*Deleted only when the thing it belongs to is gone*: on send (in the send's own
transaction), and with the user on removal. **Not** on archive and not on
leaving, both of which are reversible (REQ-035) — discarding typed content for an
undoable act is a permanent consequence of a temporary one. A draft for a channel
you are not in is simply not listed until you return.

## 3aa. Migration 0032 — scheduled messages (REQ-224, ARCH-102)

```sql
CREATE TABLE scheduled_messages (
  id          INTEGER PRIMARY KEY,
  user_id     INTEGER NOT NULL REFERENCES users(id),
  channel_id  INTEGER REFERENCES channels(id),
  thread_root INTEGER NOT NULL DEFAULT 0,
  recipients  TEXT NOT NULL DEFAULT '',
  body        TEXT NOT NULL,
  send_at_ms  INTEGER NOT NULL,
  created_ms  INTEGER NOT NULL,
  state       TEXT NOT NULL DEFAULT 'pending'
              CHECK (state IN ('pending','sent','failed')),
  fail_reason TEXT,
  message_id  INTEGER);
CREATE INDEX idx_sched_due  ON scheduled_messages(send_at_ms) WHERE state='pending';
CREATE INDEX idx_sched_user ON scheduled_messages(user_id, send_at_ms);
```

**Its own table, not a flag on `messages`.** A scheduled message is not a message
yet: nothing can link to it, it is invisible to search and to every member but its
author, and it may never exist at all. A "pending" flag would make every history,
search, backfill, unread and mention query responsible for excluding it, and the
first one that forgot would leak unsent text into somebody else's transcript.

The partial `idx_sched_due` is what the ~15 s firing sweep reads; `state` carries the outcome, and `fail_reason` is
shown to the author, because a message promised and not sent is the one case
where silence is indefensible.

## 3ab. Migration 0036 — thread follows and per-thread reads (REQ-062, ARCH-104)

Documented with the notification tables in §3j, since they arrived together.

## 3ac. Migration 0038 — link unfurls (REQ-222, ARCH-105)

```sql
CREATE TABLE unfurls (
  message_id    INTEGER NOT NULL REFERENCES messages(id),
  channel_id    INTEGER NOT NULL REFERENCES channels(id),
  url           TEXT    NOT NULL,
  title         TEXT,
  descr         TEXT,
  created_at_ms INTEGER NOT NULL,
  PRIMARY KEY (message_id, url));
```

**Completed fetches only — there is no pending state.** A fetch that fails or
never finishes leaves nothing to clean up, nothing to sweep, and nothing to
replay. The primary key makes a re-fetch (after an edit re-adds a URL, or on the
`INSERT OR REPLACE` a duplicate store performs) an upsert rather than a second
row.

*`channel_id` is denormalised* from the message exactly as `mentions` (§3q) and
`pins` (§3r) do it: the backfill replay reads unfurls by message and must not
join per row. *No thumbnail column* — an unfurl carries a title and a description and no
image (ARCH-105). Rows are deleted with the message's other
body-attached state (pins, reactions, actions, polls) on tombstone, and wholesale on edit, since
they describe the old body; the net thread re-fetches from the new one.

## 3ad. Migration 0039 — the rest of the profile (REQ-240)

```sql
ALTER TABLE users ADD COLUMN full_name TEXT;
ALTER TABLE users ADD COLUMN phone TEXT;
ALTER TABLE users ADD COLUMN pronouns TEXT;
```

All on `users`, for the reason 0027's fields are: they are facts about a person,
there is exactly one row per person, and a side table would buy nothing but a
join.

*`full_name` beside `display_name`* is the split the reference product makes,
and the two answer different questions — what you are called on paper, and what
a transcript calls you. Neither substitutes for the other, which is why one
column could not serve both.

*Two of the three ride the roster, one does not.* `full_name` and `pronouns` are
read beside a name, so they travel on `USER_LIST` as well as `PROFILE_INFO` —
the People directory (REQ-289) can learn them nowhere else, since `PROFILE_INFO`
reaches only the person who edited it. **`phone` stays off the roster**: it is
contact detail, and every member's number in every fan-out is a size and privacy
cost nobody asked for.

*All nullable, no defaults.* An absent value means the person has not said,
which is a different thing from an empty string they typed and cleared.

*`timezone` is unaffected and stays what it was* — the human-readable fact for
the profile. Quiet hours run on `users.tz_offset_min`, which the client
refreshes from the OS on every connect (ARCH-103); a zone chosen on the profile
screen says where somebody is, not when to stop notifying them.

## 3ae. Migration 0040 — what a forward points at (REQ-057, ARCH-117)

```sql
CREATE TABLE forwards (
  message_id  INTEGER PRIMARY KEY REFERENCES messages(id),
  src_channel INTEGER NOT NULL,
  src_message INTEGER NOT NULL,
  src_author  INTEGER NOT NULL,
  excerpt     TEXT    NOT NULL,
  n_attach    INTEGER NOT NULL,
  attach_name TEXT    NOT NULL DEFAULT ''
);
```

*A side table, not columns on `messages`*, following `unfurls` (§3ac): almost no
message is a forward, and five sparse columns on the hot table would be paid for
on every row to serve a rare one. One row per message, so the primary key is the
message.

*`src_channel` and `src_message` are deliberately NOT foreign keys.* The source
may be tombstoned (REQ-052) or its channel archived, and a forward has to outlive
both — it records what was forwarded, it is not a live pointer. A foreign key
would make deleting the original either fail or silently erase the record that
the forward ever happened.

*`src_author`, `excerpt` and `n_attach` are a snapshot* taken when the forward
was sent, and all three are resolved **by the daemon** from the source row rather
than taken from the client: what the destination is told about the original is
what the daemon read, not what the sender claimed. Editing the original
afterwards does not rewrite what was forwarded.

*`n_attach` counts the source's files and `attach_name` holds the first one's
name.* That is what a card can show — five filenames is a wall, "report.txt and
4 more" is a sentence. The files themselves stay on the source message
(`attachments.message_id`, §3g, is one row, one message), so the card **names**
them and the card itself opens the original. Copying would mean either a second
row sharing a `storage_key`, which breaks the orphan model reclamation counts on
(ARCH-77/78), or duplicating the bytes.

## 3af. Migration 0041 — a video message's media row (REQ-162/164, ARCH-110)

```sql
CREATE TABLE attachment_media (
  attachment_id INTEGER PRIMARY KEY REFERENCES attachments(id),
  kind          INTEGER NOT NULL,
  duration_ms   INTEGER NOT NULL,
  width         INTEGER NOT NULL,
  height        INTEGER NOT NULL,
  poster_id     INTEGER REFERENCES attachments(id),
  created_at_ms INTEGER NOT NULL
);
CREATE INDEX attachment_media_poster ON attachment_media(poster_id);
```

*A side table keyed on the attachment*, as `forwards` (§3ae) is on the message:
almost no attachment is a video message, and columns on `attachments` would be
paid for on every row to serve a rare one. Written by `ATTACH_MEDIA_SET` before
the video is sent, and fixed once it is.

*`duration_ms`, `width` and `height` are the client's measurements.* The daemon
links no codec and cannot check them; they are display facts, and the byte cap
(`OPENCHIME_MAX_VIDEO_SIZE`) is what bounds a video message.

*`poster_id` is an attachment of its own* — the same uploader's JPEG in the same
channel — that no message references, so the storage sweep (§3g) would take it for
an orphan. The sweep reads this column instead: a poster is kept while its video
is sent and unreclaimed, reclaimed in the same pass as its video, and collected as
an orphan once its video is not live. The index serves that lookup.

## 3ag. Migration 0042 — the voice a person is read in, and the renderings (REQ-292/293, ARCH-111)

```sql
ALTER TABLE users ADD COLUMN voice_id TEXT;
CREATE TABLE rendered_audio (
  handle        BLOB NOT NULL,
  model_version TEXT NOT NULL,
  blob_key      TEXT NOT NULL,
  bytes         INTEGER NOT NULL,
  duration_ms   INTEGER NOT NULL,
  created_at_ms INTEGER NOT NULL,
  last_used_ms  INTEGER NOT NULL,
  PRIMARY KEY (handle, model_version)
) WITHOUT ROWID;
CREATE INDEX rendered_audio_lru ON rendered_audio(last_used_ms);
```

*`users.voice_id` is the AUTHOR's voice, not a listener's preference.* One
rendering serves every listener (ARCH-111), so the voice belongs to the person
being read and is a fact on their profile like `pronouns` beside it. Nullable: an
absent value means the daemon has not chosen one yet. It chooses on the first
request — matching declared pronouns where there are any, else a stable hash of
the user id — and writes that choice back, which is what makes it visible on the
card and changeable, rather than a rule recomputed differently by a later build.

*`rendered_audio` is a cache, keyed on what was said and how.* `handle` is
SHA-256 over the speakable text and the voice, so identical text in the same voice
is rendered once and an edit simply mints another handle. `model_version` names
the model, the pronunciation data and the speaking rate together: change any of
them and the old rendering is not served in a voice the daemon no longer has. The
pair is the key, so both versions can sit side by side while one is retired.

*A row points at a blob* (`blob_key`, §3g's store) and holds only what the
`AUDIO_INFO` frame needs. Nothing references it, and losing one costs a
re-render — so unlike an attachment (§3g's tombstones, REQ-215) it is **evicted
first and without a tombstone**: the storage sweep takes the least recently
listened-to renderings before anything a user uploaded, which is what the
`last_used_ms` index is for. Serving one marks it used.

## 3ah. Migration 0043 — what a message is (REQ-304, ARCH-90/113)

```sql
ALTER TABLE messages ADD COLUMN kind INTEGER NOT NULL DEFAULT 0;
```

*`0` is something someone said* — the default, and every ordinary message. *`1` is a call event* the
daemon wrote: a missed call, when a call ends with nobody but its starter having
joined ([CALLS.md](./CALLS.md) §4). It is authored by the call's starter, so it has an author,
and carries a readable body ("Missed call"), so anything that ignores the column
still shows sense. It is otherwise an ordinary row — unread, backfill, history —
travelling on `BROADCAST` with its kind ([PROTOCOL.md](./PROTOCOL.md) §5.3); full-text search and
read-aloud skip it.

Until migration 0087 calls had **no table**; since it, a call is a row of its own
(§3bz), and kind `1` is also the one message a call started from a conversation
leaves there. A missed-call line stored before 0087 names no call
(`messages.call_id` is NULL) and reads as it always did. A device's public key
reaches the daemon on `CALL_JOIN` and is kept, in memory only, for the length of
that participation; its private key never leaves the device (ARCH-113).

## 3ai. Migration 0044 — identities ([AUTH.md](./AUTH.md) §8.4)

A person who signs in by OIDC is **(upstream issuer, subject)**, whichever source
delivered them, so the same person arriving by two ways in is one account.

### `user_identities`

| Column | Type | Notes |
|---|---|---|
| `id` | INTEGER PK | |
| `user_id` | INTEGER NOT NULL → `users.id` | |
| `issuer` | TEXT NOT NULL | The provider's issuer — the part of the token's `sub` before the first bar. |
| `subject` | TEXT NOT NULL | The provider's stable subject — the rest. `UNIQUE (issuer, subject)`. |
| `idp`, `tenant` | TEXT | Which provider vouched, and for which organization, at the last sign-in. |
| `email`, `email_verified` | TEXT, INTEGER 0/1 | As the provider gave them at the last sign-in. |
| `first_seen_ms`, `last_login_ms` | INTEGER NOT NULL | |

Index `user_identities_user (user_id)`.

A person has one row per way they sign in: a new identity whose verified
address is verified on exactly one active member's identity is filed under that
member ([AUTH.md](./AUTH.md) §8.4). A sign-in updates this row only: `users.display_name` and `users.email` are set
at a person's first sign-in and are theirs afterwards. The migration files
existing accounts from `users.subject` (`oidc:<central issuer>|<issuer>|<subject>`);
an account whose string has no second bar gets its row at its next sign-in.

## 3aj. Migration 0045 — invites bound to an address ([AUTH.md](./AUTH.md) §8.4)

`invites.email` (TEXT, NULL, lowercased), with a partial index `invites_email`
`WHERE email IS NOT NULL`. NULL is a bearer invite, redeemed for a
local account. Set, the invite names who may join where a provider signs people
in: it is spent by that address's first verified sign-in, which takes the role the
invite names, and the sign-up page never matches it.

## 3ak. Migration 0046 — a channel's long-form description (REQ-034, ARCH-93)

`channels.description` (TEXT, NULL). The channel's purpose, norms and standing
links, beside the one-line `topic` rather than in it. NULL and `''` both mean
none, as for the topic. Any member may set it, on the same reasoning as the
topic, and it is capped at `OCW_MAX_DESCRIPTION` bytes.

It is **not** carried on `CHANNEL_LIST`. The list is a single frame covering every
channel, and text this long on each entry is what would make a large workspace's
list stop fitting the frame; the description is fetched with
`GET_CHANNEL_DESCRIPTION` when a conversation's About is opened, and pushed to
members as `CHANNEL_DESCRIPTION` when it changes ([PROTOCOL.md](./PROTOCOL.md)).

## 3al. Migration 0047 — a credential's version ([AUTH.md](./AUTH.md) §2)

`local_credentials.version` (INTEGER, `NOT NULL DEFAULT 0`) and
`credential_version_seq`, one row (`id` 1) holding the next version to give out.
Every write of a credential — an account's first password, a changed one --
takes `next` and moves it up by one in the same transaction, so versions only
rise and none is ever given twice. Rows written before this migration are 0,
which the counter never gives.

A password sign-in reads the credential and its version on a reader, checks the
password on the auth pool, and mints the session on the writer only if the row
for that user still carries that version. A password changed in between, or an
account removed (and its id given to another), fails the sign-in rather than
letting a password that was right a moment ago open the account as it is now.

## 3am. Migration 0048 — user groups, and membership through them (REQ-307-309, ARCH-114)

```sql
ALTER TABLE channel_members ADD COLUMN direct INTEGER NOT NULL DEFAULT 1 CHECK (direct IN (0,1));
CREATE TABLE user_groups (id INTEGER PRIMARY KEY, handle TEXT NOT NULL, name TEXT NOT NULL,
                          description TEXT, created_by INTEGER, created_at_ms INTEGER NOT NULL);
CREATE UNIQUE INDEX idx_user_groups_handle ON user_groups(lower(handle));
CREATE TABLE user_group_members (group_id, user_id, added_at_ms, PRIMARY KEY (group_id, user_id));
CREATE INDEX idx_user_group_members_user ON user_group_members(user_id);
CREATE TABLE channel_groups (channel_id, group_id, added_by, added_at_ms, PRIMARY KEY (channel_id, group_id));
CREATE INDEX idx_channel_groups_group ON channel_groups(group_id);
ALTER TABLE mentions ADD COLUMN group_id INTEGER REFERENCES user_groups(id);
```

A group in a channel is a **reference**. The channel records the group
(`channel_groups`), and the group's members are in the channel through it for as
long as both hold.

`channel_members` stays the **effective** membership, which every access check,
fan-out, push and badge query reads. A row exists exactly when the person was
added directly (`direct = 1`), or is in a group the channel has. One function in
the writer, `membership_sync`, is the only code that writes or deletes a row
(but for the purge of a closed encrypted DM, §3bb, which removes the channel
whole), and it writes that rule. So no sequence of joins, leaves, group edits and attachments
can leave a row the rule would not. A row that stays keeps its `joined_at_ms`.
Every row before this migration was added directly.

A handle is unique without case (`lower(handle)`). The rule that it is also nobody's display name and no broadcast word spans two tables, so the writer keeps it.

A mention of a group is **one `mentions` row per member it reached**, with
`kind = 5` and the group in `group_id`, so every query that counts a personal
mention counts it too:
- the push decision: `kind IN (0,5)`;
- the badge: `kind IN (0,4,5)`;
- the activity feed: the row is mine, or a broadcast.

Rows are resolved at send time, so who is in the group later changes later
mentions, not this one. Deleting a group sets its rows' `group_id` to NULL and
keeps the rows.

## 3an. Migration 0049 — a CA-issued TLS certificate (ARCH-10)

```sql
CREATE TABLE acme_account (
  id              INTEGER PRIMARY KEY CHECK (id = 1),
  directory_url   TEXT NOT NULL,
  account_key_pem TEXT NOT NULL,
  account_url     TEXT NOT NULL,
  created_at_ms   INTEGER NOT NULL
);
CREATE TABLE tls_certificate (
  id            INTEGER PRIMARY KEY CHECK (id = 1),
  source        TEXT NOT NULL,        — 'acme' | 'central'
  names         TEXT NOT NULL,        — comma-separated
  chain_pem     TEXT NOT NULL,
  key_pem       TEXT NOT NULL,
  issued_at_ms  INTEGER NOT NULL,
  not_after_ms  INTEGER NOT NULL
);
```

### `acme_account`
The ACME account (RFC 8555) the daemon made with its CA: its key and URL, kept
with the **directory** it belongs to, so a daemon moved to another CA makes a new
account rather than presenting one CA's key to another. Written once, by the
certificate worker, through the writer.

### `tls_certificate`
The CA-issued certificate the daemon presents, with where it came from, the
names it covers and when it runs out. At boot it is presented at once if it is
from the source configured, for the names configured, and not expired; the
worker renews it within the CA's renewal window, or its own from 60% to
two-thirds of its life. Both tables hold a private key, like
`server_identity`. Since migration 0064 both are in the identity database
(`ident.acme_account`, `ident.tls_certificate`, §3bc).

---

## 3ao. Migration 0050 — the daemon's issuer for local accounts ([AUTH.md](./AUTH.md) §8.10)

```sql
CREATE TABLE local_issuer (
  id            INTEGER PRIMARY KEY CHECK (id = 1),
  key_pem       TEXT NOT NULL,
  issuer        TEXT NOT NULL,
  created_at_ms INTEGER NOT NULL
);
```

### `local_issuer`
The P-256 key that signs the ID token a browser sign-in on the daemon's own
pages ends with, and the issuer name (`openchime-local:<random>`) the token
carries. Made once, when the writer first starts on the identity, and kept, so a
restored database still verifies what it signed. A private key, like
`server_identity`. Since migration 0064 this table is in the identity database (`ident.local_issuer`, §3bc).

## 3ap. Migration 0051 — the daemon's critical failures (REQ-263)

```sql
CREATE TABLE alerts (
  id         INTEGER PRIMARY KEY,
  key        TEXT NOT NULL,
  message    TEXT NOT NULL,
  first_ms   INTEGER NOT NULL,
  last_ms    INTEGER NOT NULL,
  count      INTEGER NOT NULL DEFAULT 1,
  current    INTEGER NOT NULL DEFAULT 1 CHECK (current IN (0,1)),
  cleared_ms INTEGER,
  acked_ms   INTEGER,
  acked_by   INTEGER REFERENCES users(id)
);
CREATE UNIQUE INDEX alerts_current_key ON alerts(key) WHERE current = 1;
```

### `alerts`
What the daemon cannot fix alone, kept where it can show owners and admins
([PROTOCOL.md](./PROTOCOL.md) §5.16c). One row per failure, by what failed (`key`): raised again
on the same row while it holds — `count` up, `last_ms` and `message` the latest —
and no longer `current` once it stops (`cleared_ms`); a failure that comes back
is a new row. Acknowledging records who and when, and survives a repeat of a
failure still holding. At most one current row per key. Bounded to 100 rows: past
that, the oldest that no longer hold are deleted, as the audit log is bounded
(ARCH-79).


## 3aq. Migration 0052 — a delete that can be taken back (REQ-052)

```sql
CREATE TABLE deleted_holds (
  message_id    INTEGER PRIMARY KEY REFERENCES messages(id),
  body          TEXT,
  deleted_by    INTEGER NOT NULL REFERENCES users(id),
  deleted_at_ms INTEGER NOT NULL,
  attach_ids    TEXT NOT NULL DEFAULT ''
);
CREATE TABLE deleted_hold_reactions (
  message_id    INTEGER NOT NULL REFERENCES deleted_holds(message_id),
  user_id       INTEGER NOT NULL,
  emoji         TEXT NOT NULL,
  created_at_ms INTEGER NOT NULL
);
CREATE INDEX deleted_hold_reactions_msg ON deleted_hold_reactions(message_id);
```

### `deleted_holds`, `deleted_hold_reactions`
What a tombstone gave up — the body, the ids of the files it carried
(comma-separated), its reactions — kept for the two minutes the person who
deleted the message may take it back ([PROTOCOL.md](./PROTOCOL.md), `RESTORE`). Nothing reads
them but a restore, which puts the body back, re-links the files the storage
sweep has not reclaimed and re-adds the reactions, then removes the hold. Every
delete and restore first purges holds past the window, so a deleted body is kept
no longer than it can be asked back.

## 3ar. Migration 0053 — a local account's second step ([AUTH.md](./AUTH.md) §8.6, REQ-184)

```sql
CREATE TABLE local_totp (
  user_id         INTEGER PRIMARY KEY REFERENCES users(id),
  secret          BLOB NOT NULL,
  confirmed_at_ms INTEGER,
  last_step       INTEGER NOT NULL DEFAULT 0
);
CREATE TABLE local_recovery (
  id         INTEGER PRIMARY KEY,
  user_id    INTEGER NOT NULL REFERENCES users(id),
  code_hash  BLOB NOT NULL,
  used_at_ms INTEGER
);
CREATE INDEX local_recovery_user ON local_recovery(user_id);
```

### `local_totp`
An account's TOTP secret, **sealed**: AES-256-GCM under the factor key
(`ident.factor_key`, in the identity database, §3bc), which is kept outside the data database,
with the account's id as associated data — a 12-byte nonce, the ciphertext and a
16-byte tag. The database alone therefore gives away no second step, and a
secret moved to another account does not open. **A backup needs the identity database
(`identity/identity.db`) as well as the data**; restored without it, accounts with a second step cannot
sign in until it is set up again. The step is asked for only once
`confirmed_at_ms` is set. `last_step` is the last thirty-second step a code was
accepted for, so a code is never good twice.

### `local_recovery`
One row per recovery code: a 16-byte salt and the SHA-256 of salt and code, the
code being its ten letters and digits. Spending one sets `used_at_ms`; it is
never good again.

## 3as. Migration 0054 — an administrator's reset ([AUTH.md](./AUTH.md) §2)

```sql
CREATE TABLE credential_resets (
  token_hash     BLOB PRIMARY KEY,
  user_id        INTEGER NOT NULL REFERENCES users(id),
  created_by     INTEGER NOT NULL REFERENCES users(id),
  created_at_ms  INTEGER NOT NULL,
  expires_at_ms  INTEGER NOT NULL,
  consumed_at_ms INTEGER,
  clear_factors  INTEGER NOT NULL DEFAULT 0 CHECK (clear_factors IN (0,1))
);
```

### `credential_resets`
A one-time link to set a local account's password, kept as the SHA-256 of its
token: a day to live, spent once (`consumed_at_ms`), and whether using it also
turns the account's second step off.

## 3at. Migration 0055 — passkeys ([AUTH.md](./AUTH.md) §8.6)

```sql
CREATE TABLE webauthn_credentials (
  id              INTEGER PRIMARY KEY,
  user_id         INTEGER NOT NULL REFERENCES users(id),
  cred_id         BLOB NOT NULL UNIQUE,
  cose_key        BLOB NOT NULL,
  sign_count      INTEGER NOT NULL DEFAULT 0,
  rp_id           TEXT NOT NULL,
  name            TEXT NOT NULL DEFAULT '',
  created_at_ms   INTEGER NOT NULL,
  last_used_at_ms INTEGER
);
CREATE INDEX webauthn_credentials_user ON webauthn_credentials(user_id);
```

### `webauthn_credentials`
A passkey that answers a local account's second step: the credential's id, its
COSE public key, the signature counter it last gave, and the relying party —
the workspace name — it was made for, which it answers on and nowhere else.
Public keys only; nothing here signs anything.

---

## 3au. Migration 0056 — actions (REQ-058, ARCH-115)

```sql
CREATE TABLE actions (
  message_id    INTEGER PRIMARY KEY REFERENCES messages(id),
  channel_id    INTEGER NOT NULL REFERENCES channels(id),
  actor_id      INTEGER NOT NULL REFERENCES users(id),
  actor_name    TEXT,
  text_start    INTEGER NOT NULL,
  text_len      INTEGER NOT NULL,
  created_at_ms INTEGER NOT NULL);
ALTER TABLE forwards ADD COLUMN src_action INTEGER NOT NULL DEFAULT 0 CHECK (src_action IN (0,1));
```

*Its own table, keyed on the message*, as `forwards` (§3ae) is: almost no message
is an action, and the body stays exactly what was typed (REQ-054). One row per
message; `channel_id` is denormalised as in `mentions` (§3q) and `pins` (§3r).
`text_start` and `text_len` are **bytes** of the body. `actor_name` is a webhook's
label and NULL otherwise, so the actor's current name is used and a rename follows.

*Written from the body as it stands*, inside the transaction of every write that
sets one — send, reply, webhook post, edit, restore — by one function that
replaces whatever was there, so an edit that adds or removes `/me` needs nothing
of its own. A delete removes the row with the body.

*The backfill* states `libs/octext/src/oct/action.c`'s rule in SQL over existing messages,
reading each body as text first — most writers store a blob, and a blob never
equals a text literal — and a test holds the two to the same answers on the same
bodies, stored both ways. A forward's `src_action` is backfilled by asking the
same question of its excerpt, which then keeps only the action text.

## 3av. Migration 0057 — summaries (REQ-310–313, ARCH-116)

```sql
CREATE TABLE summary_nodes (
  id             INTEGER PRIMARY KEY AUTOINCREMENT,
  channel_id     INTEGER NOT NULL,
  kind           INTEGER NOT NULL CHECK (kind IN (0,1,2,3)),  — chunk, thread, section, period
  ikey           TEXT NOT NULL,
  root_id        INTEGER,
  first_msg_id   INTEGER,
  last_msg_id    INTEGER,
  start_ms       INTEGER NOT NULL,
  end_ms         INTEGER NOT NULL,
  tz_offset_min  INTEGER NOT NULL DEFAULT 0,
  version        TEXT NOT NULL,
  body           BLOB NOT NULL,
  tokens_in      INTEGER NOT NULL DEFAULT 0,
  cpu_ms         INTEGER NOT NULL DEFAULT 0,
  created_at_ms  INTEGER NOT NULL);
CREATE INDEX idx_sum_nodes_ikey ON summary_nodes(ikey, version);
CREATE INDEX idx_sum_nodes_period ON summary_nodes(channel_id, kind, start_ms, end_ms, tz_offset_min);
CREATE TABLE summary_inputs (
  parent_id    INTEGER NOT NULL REFERENCES summary_nodes(id) ON DELETE CASCADE,
  ord          INTEGER NOT NULL,
  child_kind   INTEGER NOT NULL CHECK (child_kind IN (0,1)),  — a message, a node
  child_id     INTEGER NOT NULL,
  child_stamp  INTEGER NOT NULL DEFAULT 0,
  PRIMARY KEY (parent_id, ord));
CREATE INDEX idx_sum_inputs_child ON summary_inputs(child_kind, child_id);
```

*A summary is a tree* ([SUMMARIES.md](./SUMMARIES.md) §2): chunk summaries over messages (or
over the parts of a message too big for a chunk), a big thread's summary over its
chunks, sections over a list too long for one summary, a period on top.
Each node is a row, and `summary_inputs` lists what it was built from, in order:
a message with the `edited_at_ms` it had when read (`child_stamp`, 0 never
edited), or another node. `ikey` names a node's inputs — a chunk's messages as
read, or the keys of a node's children — so the same node is found again rather
than made again; `version` names the model, prompts and
constants it was made with. `body` is the stored JSON ([SUMMARIES.md](./SUMMARIES.md) §3).
`AUTOINCREMENT`, so an id is never reused and a client can tell a rebuilt summary
from the one it holds.

*Purged in the writer's transaction* (`ocd_sum_purge`): a send, reply, edit,
delete or restore deletes, through `idx_sum_inputs_child` and one recursive
query, every node built on the message or its thread's root and every period
whose span holds the message's time, then everything built on those; the cascade
takes their inputs. *Stored by the
writer only if its messages are unchanged* (the stamps) and its node inputs still
exist.

## 3aw. Migration 0058 — the summary queue (REQ-311, ARCH-116)

```sql
CREATE TABLE summary_requests (
  id             INTEGER PRIMARY KEY AUTOINCREMENT,
  conn_id        INTEGER NOT NULL,
  req_id         INTEGER NOT NULL,
  user_id        INTEGER NOT NULL,
  channel_id     INTEGER NOT NULL,
  start_ms       INTEGER NOT NULL,
  end_ms         INTEGER NOT NULL,
  tz_offset_min  INTEGER NOT NULL DEFAULT 0,
  state          TEXT NOT NULL DEFAULT 'queued' CHECK (state IN ('queued','running')),
  created_at_ms  INTEGER NOT NULL,
  started_at_ms  INTEGER
);
CREATE INDEX idx_sum_requests_conn ON summary_requests(conn_id);
```

The summaries someone is waiting on ([SUMMARIES.md](./SUMMARIES.md) §5): a SUMMARIZE with no stored
answer, in the order asked (`id`). The writer adds a row, marks the one the worker
takes `running`, and deletes it when it is answered or its connection closes. A
connection id belongs to one run of the daemon, so every row is deleted at start.
Remade by migration 0059 (§3ax): a request now outlives its connection.

## 3ax. Migration 0059 — summaries owned by their asker, and notices (REQ-310–311, ARCH-116)

```sql
DROP TABLE summary_requests;
CREATE TABLE summary_requests (
  id             INTEGER PRIMARY KEY AUTOINCREMENT,
  conn_id        INTEGER NOT NULL DEFAULT 0,
  req_id         INTEGER NOT NULL DEFAULT 0,
  user_id        INTEGER NOT NULL,
  channel_id     INTEGER NOT NULL,
  scope          INTEGER NOT NULL DEFAULT 2,
  start_ms       INTEGER NOT NULL,
  end_ms         INTEGER NOT NULL,
  tz_offset_min  INTEGER NOT NULL DEFAULT 0,
  state          TEXT NOT NULL DEFAULT 'queued' CHECK (state IN ('queued','running')),
  created_at_ms  INTEGER NOT NULL,
  started_at_ms  INTEGER
);
CREATE INDEX idx_sum_requests_conn ON summary_requests(conn_id);
CREATE INDEX idx_sum_requests_user ON summary_requests(user_id);
CREATE TABLE summary_notices (
  id             INTEGER PRIMARY KEY AUTOINCREMENT,
  user_id        INTEGER NOT NULL,
  channel_id     INTEGER NOT NULL,
  scope          INTEGER NOT NULL,
  start_ms       INTEGER NOT NULL,
  end_ms         INTEGER NOT NULL,
  tz_offset_min  INTEGER NOT NULL DEFAULT 0,
  status         INTEGER NOT NULL,
  body           TEXT,
  reason         TEXT,
  made_at_ms     INTEGER NOT NULL,
  seen_at_ms     INTEGER
);
CREATE INDEX idx_sum_notices_user ON summary_notices(user_id, seen_at_ms);
```

**`summary_requests`** is the queue again, its rows now its askers'. `conn_id`
and `req_id` are the connection watching a request and the id it asked by, 0
when nobody watches: its connection closed, or its person detached
(`SUMMARY_DETACH`). At start every row is queued again, watched by nobody, so a
request outlives the daemon. A request is deleted when answered or cancelled.
The same person asking for the same channel, scope, zone and start (and, for a
range, end) joins the row already there (§3di). `scope` is the span asked for
(OC_SUM_*).

**`summary_notices`** holds what a request left for its person: the summary as it
was sent (`body`, the client body, [SUMMARIES.md](./SUMMARIES.md) §3) when made, or why it was not
(`reason`), with `status` as `SUMMARY`'s. Every finished request leaves one; one
given live to the connection watching it is seen at once (`seen_at_ms`). Unseen,
it is told on every sign-in; seen, it is deleted a day later
(`SUM_NOTICE_KEEP_MS`, by the storage sweep). The involved Activity feed lists a
person's notices as kind 4.

## 3ay. Migration 0060 — indexing mentions once

```sql
SELECT 1;
```

No schema change. The step marks the point from which the writer, at start,
writes `mentions` rows (§3q) for messages that have none (`index_mentions` in
`libs/openchimed/src/ocd/dbwriter.c`): a workspace loaded from a Slack export holds its messages
but no `mentions` rows, so the server's unread count, which reads that table,
said 0 where the client, which reads the text, counted the mentions. A database
already past this step has had its messages scanned once.

## 3az. Migration 0061 — an invite more than one person may redeem (REQ-026)

```sql
ALTER TABLE invites ADD COLUMN uses INTEGER NOT NULL DEFAULT 1;
ALTER TABLE invites ADD COLUMN used INTEGER NOT NULL DEFAULT 0;
```

`uses` is how many may redeem it: 1 as every invite was, N, or 0 for no limit
until it expires; `used` counts the redemptions taken. `consumed_at_ms` is still
set when the last use is taken, so the outstanding list and a revoke keep their
meaning. An address-bound invite (§3aj) is always one use, and an invite of any
other count makes members only. Every existing row is a single-use invite,
which the defaults say.

## 3ba. Migration 0062 — Argon2id credentials ([AUTH.md](./AUTH.md) §2)

```sql
DELETE FROM local_credentials;
ALTER TABLE local_credentials ADD COLUMN kdf TEXT NOT NULL DEFAULT '';
ALTER TABLE local_credentials DROP COLUMN iterations;
```

Passwords are hashed with Argon2id, and each row carries its settings in `kdf`
in place of a PBKDF2 count, so the memory cost can be raised later without a
format change; passes and lanes are fixed (t=2, p=1), and a row naming others
matches no password (§3). The PBKDF2 rows are deleted rather than carried:
there were no deployments to keep. An account that had one sets a password
again by a reset link (`RESET_CREDENTIAL`).

## 3bb. Migration 0063: encrypted DMs ([PRIVATE-DM.md](./PRIVATE-DM.md), ARCH-118)

```sql
ALTER TABLE channels ADD COLUMN e2e INTEGER NOT NULL DEFAULT 0;
DROP TRIGGER messages_fts_ai;
DROP TRIGGER messages_fts_ad;
DROP TRIGGER messages_fts_au;
CREATE TRIGGER messages_fts_ai AFTER INSERT ON messages
  WHEN (SELECT e2e FROM channels WHERE id=new.channel_id) IS NOT 1 BEGIN
  INSERT INTO messages_fts(rowid, body) VALUES (new.id, new.body);
END;
CREATE TRIGGER messages_fts_ad AFTER DELETE ON messages
  WHEN (SELECT e2e FROM channels WHERE id=old.channel_id) IS NOT 1 BEGIN
  INSERT INTO messages_fts(messages_fts, rowid, body) VALUES('delete', old.id, old.body);
END;
CREATE TRIGGER messages_fts_au AFTER UPDATE ON messages
  WHEN (SELECT e2e FROM channels WHERE id=new.channel_id) IS NOT 1 BEGIN
  INSERT INTO messages_fts(messages_fts, rowid, body) VALUES('delete', old.id, old.body);
  INSERT INTO messages_fts(rowid, body) VALUES (new.id, new.body);
END;
```

An encrypted DM is a `kind='dm'` row with `e2e=1`, made new for each conversation:
its `dm_key` is `e:<lo>,<hi>:<ms>.<seq>` (the two user ids, the time and a counter),
so it never meets the pair's ordinary DM or an earlier encrypted one under the
unique index (§3o). Its message bodies are ciphertext the daemon cannot read, so
the full-text triggers index, and unindex, only rows of a channel without the
mark. The mark never changes on a channel, so the two always agree about which
rows the index holds.

When the conversation ends the channel is closed (`archived_at_ms` set), and at
daemon start every open one is. The storage maintenance pass deletes an `e2e`
channel closed more than 24 hours ago, with every row of every table that has a
`channel_id` naming it or a `message_id` naming one of its messages, then its
messages and the channel row; the tables are found from the schema, so one added
later is covered.

---

## 3bc. Migration 0064: the identity in a database of its own (ARCH-66b)

The box's identity leaves the data for `identity/identity.db` beside it,
attached to the daemon's connection as `ident` before migrating:
`server_identity` (§3f), `enrollment` (§3m), `acme_account` and
`tls_certificate` (0049), `local_issuer` (0050), and a new `factor_key`. Each is
created `IF NOT EXISTS` in `ident` with its columns unchanged, its rows copied
from `main` only when the `ident` table is empty, and the `main` table dropped:

```sql
CREATE TABLE IF NOT EXISTS ident.server_identity (...);   — as 0008
CREATE TABLE IF NOT EXISTS ident.enrollment (...);        — as 0017
CREATE TABLE IF NOT EXISTS ident.acme_account (...);      — as 0049
CREATE TABLE IF NOT EXISTS ident.tls_certificate (...);   — as 0049
CREATE TABLE IF NOT EXISTS ident.local_issuer (...);      — as 0050
CREATE TABLE IF NOT EXISTS ident.factor_key (
  id            INTEGER PRIMARY KEY CHECK (id = 1),
  key           BLOB NOT NULL CHECK (length(key) = 32),
  created_at_ms INTEGER NOT NULL
);
INSERT INTO ident.server_identity SELECT * FROM main.server_identity
  WHERE NOT EXISTS (SELECT 1 FROM ident.server_identity);
-- likewise enrollment, acme_account, tls_certificate, local_issuer
DROP TABLE main.server_identity;
-- likewise the other four
```

Copying only into an empty identity is what lets the data begin again beside
an identity kept from before: a fresh database's migrations create the old
tables empty, 0064 finds the restored identity already there and keeps it.

**The copy is made before 0064, on its own.** A transaction across two WAL
databases is atomic in each but not across them, and SQLite commits `main`
first, so a crash between 0064's two commits could leave the data's tables
dropped and the identity never written. `ocd_migrate` therefore runs the same
create-and-copy in a transaction of its own just before 0064, committed to the
identity before 0064 begins; 0064's copy then finds each table filled and
copies nothing, and its drop can only land with the identity already safe.

`factor_key` holds the key second-step secrets are sealed under ([AUTH.md](./AUTH.md) §8.6),
which was a `factor.key` file beside the database. The daemon fills it at
startup, not this migration: from the file if one is there (then removed), or a
new key, but never a new key while `local_totp` holds sealed secrets, which a
new key could never open.

The identity is in WAL like the data and is replicated on its own (ARCH-3), so
the data can be begun again or restored to an earlier time while the identity
stays, and a copy of the data alone still gives away no second step. A database
opened without an identity file (the tests) gets one in memory.

## 3bd. Migration 0065 — polls (REQ-225, ARCH-119)

```sql
CREATE TABLE polls (
  message_id    INTEGER PRIMARY KEY REFERENCES messages(id),
  channel_id    INTEGER NOT NULL REFERENCES channels(id),
  multi         INTEGER NOT NULL DEFAULT 0,
  anonymous     INTEGER NOT NULL DEFAULT 0,
  close_at_ms   INTEGER,
  created_at_ms INTEGER NOT NULL);
CREATE TABLE poll_options (
  message_id INTEGER NOT NULL REFERENCES messages(id),
  idx        INTEGER NOT NULL,
  label      TEXT NOT NULL,
  PRIMARY KEY (message_id, idx));
CREATE TABLE poll_votes (
  message_id  INTEGER NOT NULL REFERENCES messages(id),
  user_id     INTEGER NOT NULL REFERENCES users(id),
  idx         INTEGER NOT NULL,
  voted_at_ms INTEGER NOT NULL,
  PRIMARY KEY (message_id, user_id, idx));
CREATE INDEX poll_votes_option ON poll_votes(message_id, idx);
```

*Keyed on the message*, as `actions` (§3au) is: a poll is a message whose body is
its question, so it is placed, permissioned and deleted as the message is. One
`polls` row per poll; `close_at_ms` NULL means it never closes. `poll_options`
holds two to ten labels of at most 100 bytes, numbered from 0; the author's edit
replaces them, and the settings, only while `poll_votes` holds nothing for the
poll. `poll_votes` holds a row per option a voter picked; a single-choice poll
is the writer replacing a voter's rows, since the key has to admit several. An
anonymous poll's voters are stored like any other's — one vote each needs them —
and never sent.

*Every table carries `message_id` and references `messages(id)` directly*, not
`polls`: the purge of a closed encrypted DM (§3bb) clears each table holding a
`message_id` in creation order, and a chain through `polls` would have it meet a
row it must delete first. (An encrypted DM takes no poll, so the case is one of
keeping the purge generic rather than one that arises.)

*Written* in the send's own transaction: `POST_POLL` is posted as a `SEND` (or,
with a parent, `SEND_REPLY`) job, and the writer stores the poll in it; a vote replaces the voter's rows in one transaction of its own. A delete
removes all three tables' rows with the body, and a restore does not bring them
back.

## 3be. Migration 0066 — the workspace's own sender

```sql
ALTER TABLE users ADD COLUMN is_system INTEGER NOT NULL DEFAULT 0 CHECK (is_system IN (0,1));
```

*One row posts what the workspace says* — the welcome a new member is sent
(`OPENCHIME_WELCOME_MESSAGE`) — so the message has an author like any other and
every join on `author_id`, a permalink and an export keep working. The row is
`subject` `system:workspace`, display name `Workspace`, `is_system` 1.

*Made the first time it is needed*, not by the migration: a row made then would
take id 1 in a new workspace, ahead of its first person.

*Nothing signs in as it and no list offers it.* It has no `local_credentials`
row and no `user_identities` row, and a lookup by subject skips it. It is left
out of the user cap, of mention resolution, and of a DM's or a role change's
targets; `USER_LIST` carries it marked ([PROTOCOL.md](./PROTOCOL.md), `flags`), so a client can
draw its messages as the workspace's and keep it out of its people lists. A
message to it is refused: nobody reads its DMs.
## 3bf. Migration 0067 — a member's own quiet hours

```sql
ALTER TABLE users ADD COLUMN dnd_own INTEGER NOT NULL DEFAULT 0 CHECK (dnd_own IN (0,1));
UPDATE users SET dnd_own = 1 WHERE dnd_mode <> 0;
```

*Whether a member set their own schedule* (REQ-136), stored rather than
inferred: one who never did follows the workspace's default
(`OPENCHIME_DEFAULT_QUIET_HOURS`), and "any time" chosen on purpose is not the
same as never having chosen. `SET_SCHEDULE` sets it; `SET_SCHEDULE` with mode
`OCW_DND_FROM_DEFAULT` alone clears it. The schedule a member's clients are sent
and the one the push decision reads are the same resolved one. A schedule set
before the migration counts as the member's own.
## 3bg. Migration 0068 — read receipts as a choice (REQ-090)

```sql
ALTER TABLE users ADD COLUMN share_receipts INTEGER NOT NULL DEFAULT 1 CHECK (share_receipts IN (0,1));
ALTER TABLE users ADD COLUMN receipts_since_ms INTEGER NOT NULL DEFAULT 0;
```

*`share_receipts`* is the person's own choice, set with `READ_RECEIPTS`: 0 keeps
their read position from the others and still shows them everyone else's.

*`receipts_since_ms`* makes neither switch retroactive. Another member's
position is sent only when its `delivery_cursors.updated_at_ms` is at or after
it. Turning sharing back on sets it to now. A daemon starting with
`OPENCHIME_READ_RECEIPTS` off sets it to −1 for everyone (and for anyone who
joins meanwhile), which shows nothing. Starting with receipts on again sets
every −1 to now.

## 3bh. Migration 0069 — an invitation's creation time (REQ-026)

```sql
ALTER TABLE invites ADD COLUMN created_at_ms INTEGER;
```

When an invitation was made, written by both inserts (an owner's or admin's
`INVITE_USER`, and the demo's invite spent at once) and returned by `INVITE_LIST`
as `created_at` ([PROTOCOL.md](./PROTOCOL.md) §5.8). *Nullable, with no default*: an invitation
made before this has no recorded time, none is invented for it, and it lists as
`0`. Invitations expire, so after one invitation lifetime every outstanding row
carries a real time.

## 3bi. Migration 0070 — collapsed messages

```sql
CREATE TABLE collapsed_messages (
  user_id       INTEGER NOT NULL REFERENCES users(id),
  message_id    INTEGER NOT NULL REFERENCES messages(id),
  created_at_ms INTEGER NOT NULL,
  PRIMARY KEY (user_id, message_id));
```

The messages a person has folded away (`SET_COLLAPSED`, [PROTOCOL.md](./PROTOCOL.md)), kept for
them on every device. A set per person, keyed as `saved_items` (§3u) is, rather
than a client setting, which would grow without bound. *Written* by the
collapse and expand themselves; *read* by backfill, which replays the
requester's own as `COLLAPSED_UPDATED`. A delete removes the message's rows with
its body, and the purge of a channel clears them as it clears every table
holding a `message_id`.

## 3bj. Migration 0071 — the kind of principal

```sql
ALTER TABLE users ADD COLUMN kind TEXT NOT NULL DEFAULT 'human'
  CHECK (kind IN ('human','agent','bot','visitor'));
```

*What a user row is.* Every row before this is a person and reads `human`. A
**web visitor** is a row with `kind` `visitor` and `subject` `visitor:<opaque>`:
someone outside the workspace writing through the embeddable widget. Its
membership is its only authority, and it reaches nothing but its own
conversation. It takes no seat (the user cap counts `human` only, [AUTH.md](./AUTH.md) §2),
`LIST_USERS` leaves it out, nobody can open a DM with it or put it in a channel
or a user group, and it is never a mention's target or a typing relay's
recipient.

*`agent` and `bot` are allowed now*, though nothing creates either yet: the
agent and bot principals use this column, and SQLite cannot widen a CHECK
without rebuilding `users`. The cap counts `human` only, so neither takes a
seat.

## 3bk. Migration 0072 — search leaves out what a spoiler hides

No table changes. The three `messages_fts` triggers (§3d) are made again to
index `oc_unspoiled(body)` rather than `body`: the body with the text each
spoiler hides removed and everything else kept (`oct_rt_unspoiled`,
[MARKDOWN.md](./MARKDOWN.md) §1d). A word that appears only inside a spoiler finds nothing, for
everyone, its author included; a word outside one still finds the message. An
FTS5 `'delete'` must be given what was indexed, so the delete and update
triggers give it `oc_unspoiled(old.body)` too.

Then each existing message that may hold a spoiler (a body containing `>!` or
```` ```spoiler ````, outside an encrypted DM) is indexed again: its old entry,
the whole body, is deleted, and `oc_unspoiled(body)` indexed in its place. A
body the test picks that holds no spoiler is indexed as it was.

*`oc_unspoiled` is a function the daemon registers* (`ocd_migrate_functions`,
`libs/openchimed/src/ocd/migrate.c`), on every connection it migrates and on its own reader and
writer connections. A connection without it cannot write `messages`: an
insert, update or delete fails with "no such function: oc_unspoiled". So a
change made to a stopped daemon's database by hand, with the `sqlite3` shell,
must not touch `messages`; restore a backup instead.

`SEARCH` already shows a message with a spoiler by its covered excerpt rather
than by FTS's `snippet()`, which reads the stored body and would cut a window
into the hidden text; it does so still.

## 3bl. Migration 0073 — a reply also posted to the channel

```sql
ALTER TABLE messages ADD COLUMN also_channel INTEGER NOT NULL DEFAULT 0;
```

*A thread reply also in the channel's main scroll* (REQ-062): `1` on a reply
sent with `SEND_REPLY`'s `also_channel` ([PROTOCOL.md](./PROTOCOL.md) §5.10). It is one row, its
`parent_id` its thread's root as any reply's is, never a copy. *Read* wherever
the main scroll is: backfill, history pages, and the channel list's last
message, unread count and preview take `parent_id IS NULL OR also_channel=1`
where they took `parent_id IS NULL`. Every row before this reads `0`.

## 3bm. Migration 0074 — following every thread in a conversation

```sql
ALTER TABLE notification_prefs ADD COLUMN follow_threads INTEGER NOT NULL DEFAULT 0;
```

*Follow every thread in a conversation* (REQ-282): `1` makes every reply in it
count as one in a thread this person is in. *Written* by
`SET_CHANNEL_THREAD_FOLLOW` ([PROTOCOL.md](./PROTOCOL.md) §5.12), one column touched as mute's
upsert touches one; *read* by `OCD_THREAD_PARTICIPANT_SQL` (`libs/openchimed/src/ocd/dbwriter.h`),
which the push audience, the threads view and `THREAD_REPLY`'s per-recipient
byte all ask, under the explicit per-thread unfollow, and listed in
`NOTIFY_PREFS`. Every row before this reads `0`.

## 3bn. Migration 0075 — reminders on saved items (REQ-283)

```sql
ALTER TABLE saved_items ADD COLUMN remind_at_ms INTEGER;
ALTER TABLE saved_items ADD COLUMN reminded_at_ms INTEGER;
CREATE INDEX idx_saved_remind ON saved_items(remind_at_ms)
  WHERE remind_at_ms IS NOT NULL AND reminded_at_ms IS NULL;
```

*A reminder is a saved item with a time.* It is as private as the item: keyed
on (user, message), told only to its owner's devices. `remind_at_ms` is when,
NULL for none; `reminded_at_ms` is when it fired, so it fires once. Setting a
new time clears `reminded_at_ms`; clearing the reminder clears both; unsaving
deletes the row and the reminder with it. A deleted message's reminders are
cleared at once, so a restore cannot bring one back to fire late.

*Fired on the scheduled-message tick*, not the maintenance pass: within fifteen
seconds of its time rather than five minutes. The partial index holds only the
reminders still to fire, which is all the tick reads. A fired reminder is an
activity entry (`OCW_ACT_REMINDER`) by the same query-over-rows design as the
rest of the feed (§3u): a row with `reminded_at_ms` set, while it is saved, the
message stands and its owner is still in the conversation.

## 3bo. Migration 0076 — active days

```sql
CREATE TABLE user_active_days (
  user_id INTEGER NOT NULL REFERENCES users(id),
  day     INTEGER NOT NULL,
  PRIMARY KEY (user_id, day)) WITHOUT ROWID;
CREATE INDEX user_active_days_day ON user_active_days(day);
```

The days a member was active, for the console's usage figures (`USAGE`,
[PROTOCOL.md](./PROTOCOL.md); REQ-043): one row a member a day, `day` being days since the epoch
in UTC. *Written*, insert-or-ignore, when a member signs in, when a session is
resumed, and when a session in use is marked seen, which the net loop does at
least once in each UTC day a connection sends anything. It holds nothing the
member wrote. *Read* by `USAGE_REQ` for daily and weekly active members; the
message counts come from `messages` itself, so no counter is kept.

## 3bp. Migration 0077 — muted people

```sql
CREATE TABLE muted_users (
  user_id       INTEGER NOT NULL REFERENCES users(id),
  muted_id      INTEGER NOT NULL REFERENCES users(id),
  created_at_ms INTEGER NOT NULL,
  PRIMARY KEY (user_id, muted_id)) WITHOUT ROWID;
```

Whom each person has muted (`SET_USER_MUTE`, [PROTOCOL.md](./PROTOCOL.md)): a set per person, as
`priority_people` (0035) is, the other list about who. *Written* by the mute and
unmute themselves, one person at a time. *Read* by the push audience query
(`muted_author`, beside the conversation's mute), by the channel list's unread
count, the thread list's unread count and the activity feed, which leave a muted
author's messages, mentions, reactions and replies out, by the reaction counts a
person is sent (a replay's and each reaction's fan-out), which leave out the
reactions of the people they muted, and by `LIST_NOTIFY_PREFS`, which sends the list as
`MUTED_USERS`. The muted person's own rows and counts are untouched.

## 3bq. Migration 0078 — snippets (REQ-226)

```sql
ALTER TABLE attachment_media ADD COLUMN title TEXT;
ALTER TABLE attachment_media ADD COLUMN language TEXT;
CREATE VIRTUAL TABLE snippets_fts USING fts5(title, body);
```

*A snippet is an attachment with a media row*, as a video message is (§3af):
`kind` 2, its `duration_ms`, `width` and `height` zero, no poster, and a `title`
and `language` (NULL for every other kind). Its bytes, placement, permissions,
retention and reclaim are an attachment's, unchanged.

*`snippets_fts` holds what search finds*: its title and the first 64 KiB of
its text, keyed on the attachment id, written when the upload is marked a
snippet. It is a table of its own rather than more of `messages_fts`, whose
rows are the messages' bodies and kept by triggers on `messages`. A row is
deleted when its message is deleted and when the storage sweep reclaims its
bytes.

## 3br. Migration 0079 — blocks and DM privacy

```sql
CREATE TABLE blocks (
  user_id       INTEGER NOT NULL REFERENCES users(id),
  blocked_id    INTEGER NOT NULL REFERENCES users(id),
  created_at_ms INTEGER NOT NULL,
  PRIMARY KEY (user_id, blocked_id)) WITHOUT ROWID;
CREATE TABLE withheld_messages (
  user_id    INTEGER NOT NULL REFERENCES users(id),
  message_id INTEGER NOT NULL REFERENCES messages(id),
  PRIMARY KEY (user_id, message_id)) WITHOUT ROWID;
ALTER TABLE users ADD COLUMN dm_privacy TEXT NOT NULL DEFAULT 'anyone'
  CHECK (dm_privacy IN ('anyone','nobody'));
```

*A block is its blocker's alone* (`SET_BLOCK`, [PROTOCOL.md](./PROTOCOL.md) §5.20), and nothing
tells the person blocked. While `blocks` holds (`user_id`, `blocked_id`), the
blocked person can open no direct conversation, one-to-one or group, that names
the blocker: `OPEN_DM` and `OPEN_GROUP_DM` answer `DM_REFUSED`. A conversation
the two already share stays, and what the blocked person writes into it is
stored and reaches its other members, but not the blocker: the send writes a
`withheld_messages` row for the blocker, and the fan-out, push, backfill,
history, an opened thread, the thread list's and every other unread count,
activity, search (messages and snippets), pins and files all leave those
messages out for that reader. So does the fan-out of every later change to
such a message: an edit, a link preview, a vote or poll edit, a change to its
to-do list, a reaction, a pin, a deletion and a restore. The rows outlive the block, so lifting it brings back nothing that was
withheld. Channels are untouched: there, muting a person is the tool. The
workspace's own sender cannot be blocked.

*`dm_privacy`* says who may start a new direct conversation with a person:
`anyone`, or `nobody`, which refuses every new one naming them with the same
`DM_REFUSED`. One that already exists carries on.

*Written* by `SET_BLOCK` (audited `block.place` and `block.lift`, moderation
family), `SET_DM_PRIVACY` and the send; *read* by the DM openers and every
reader above, and by `LIST_BLOCKS` for an owner or admin. A channel purge
clears `withheld_messages` with every table holding a `message_id`.

## 3bs. Migration 0080 — a workspace's own profile fields

```sql
CREATE TABLE profile_fields (
  id            INTEGER PRIMARY KEY,
  label         TEXT NOT NULL,
  kind          TEXT NOT NULL CHECK (kind IN ('text','link')),
  position      INTEGER NOT NULL,
  created_at_ms INTEGER NOT NULL);
CREATE TABLE profile_field_values (
  user_id  INTEGER NOT NULL REFERENCES users(id),
  field_id INTEGER NOT NULL REFERENCES profile_fields(id),
  value    TEXT NOT NULL,
  PRIMARY KEY (user_id, field_id)) WITHOUT ROWID;
```

The profile's fixed fields live on `users`; these are the ones a workspace adds
for itself, such as department, location or manager. A table of their own rather
than workspace settings, because they are a list with values attached.
*Written*: `profile_fields` by an owner or admin (`SET_PROFILE_FIELD`,
[PROTOCOL.md](./PROTOCOL.md)), at most 20, a label of 1–64 bytes; `profile_field_values` by each
person for themselves (`SET_PROFILE_FIELD_VALUE`), at most 200 bytes, a `link`
value starting `https://`, an empty value deleting the row. Deleting a field
deletes its values in the same transaction. *Read* by `PROFILE_FIELDS`, sent
after sign-in and on every change, and by `PROFILE_INFO`, which carries a
person's values.

## 3bt. Migration 0081 — out of office

```sql
ALTER TABLE users ADD COLUMN ooo_start_ms INTEGER NOT NULL DEFAULT 0;
ALTER TABLE users ADD COLUMN ooo_end_ms   INTEGER NOT NULL DEFAULT 0;
ALTER TABLE users ADD COLUMN ooo_message  TEXT    NOT NULL DEFAULT '';
```

A person's absence (REQ-122), apart from the custom status (`status_*`),
which shows beside it. *Written* by `SET_OUT_OF_OFFICE` ([PROTOCOL.md](./PROTOCOL.md) §5.21): an
end of 0 or already past writes all three back to their defaults. *Read* by
`USER_LIST` and `PROFILE_INFO`, which carry the stored values; whether it is in
force (`ooo_start_ms` ≤ now < `ooo_end_ms`) is the reader's question, so nothing
runs when it ends.

## 3bu. Migration 0082 — channel managers

```sql
ALTER TABLE channels ADD COLUMN created_by INTEGER REFERENCES users(id);
CREATE TABLE channel_managers (
  channel_id    INTEGER NOT NULL REFERENCES channels(id),
  user_id       INTEGER NOT NULL REFERENCES users(id),
  granted_by    INTEGER REFERENCES users(id),
  granted_at_ms INTEGER NOT NULL,
  PRIMARY KEY (channel_id, user_id)) WITHOUT ROWID;
```

A channel's **creator** and its **managers** (REQ-036b, ARCH-134). `created_by` is
NULL for every channel made before this migration and for every DM.
*Written*: `created_by` and the creator's own `channel_managers` row by
`CREATE_CHANNEL`; further rows by `CHANNEL_ADD_MANAGER` and removed by
`CHANNEL_REMOVE_MANAGER` ([PROTOCOL.md](./PROTOCOL.md) §5.7), each audited. A person's row goes with
their membership, in `membership_sync`, the one place a `channel_members` row is
deleted, so leaving, being removed or losing the group that put them in all end
it. At most 64 per channel. *Read* by `UPDATE_CHANNEL`'s rename, archive and
unarchive checks and by `CHANNEL_INFO`, which names the creator and the managers.
A channel purge clears the table with every one holding a `channel_id`.

## 3bv. Migration 0083 — custom emoji aliases

```sql
CREATE TABLE custom_emoji_aliases (
  alias TEXT PRIMARY KEY,
  name  TEXT NOT NULL REFERENCES custom_emoji(name) ON UPDATE CASCADE ON DELETE CASCADE);
CREATE INDEX custom_emoji_aliases_name ON custom_emoji_aliases(name);
```

A custom emoji's **old names** (REQ-072). Messages and reactions name an emoji by
its shortcode, so a rename that only changed `custom_emoji.name` would break every
use; instead the old name stays here, resolving to the same row. *Written* by
`RENAME_EMOJI` ([PROTOCOL.md](./PROTOCOL.md) §5.16g): the row's `name` changes, the cascade carries
the aliases it had along, and the old name is added. At most 8 per emoji and 256 in
a workspace. *Read* by `EMOJI_LIST`, and by `ADD_EMOJI` and `RENAME_EMOJI`, which
refuse a name an alias holds. Deleting the emoji deletes its aliases (the cascade,
and the delete itself).

## 3bw. Migration 0084 — the channel of an audit entry

```sql
ALTER TABLE audit_log ADD COLUMN channel_id INTEGER;
```

The channel an audit entry happened in (REQ-251), so an admin reading the log can
go there. *Written* with the entry: a channel's own changes (`channel.*`) and a
moderated message or member in it (`message.delete`, `message.restore`,
`message.move`, the channel the message moved to, and `channel.member.remove`).
NULL for every other entry and for every entry written before. *Read* by
`AUDIT_QUERY`, whose `AUDIT_PAGE` entries carry it ([PROTOCOL.md](./PROTOCOL.md), protocol 46).

## 3bx. Migration 0085 — to-do lists

```sql
CREATE TABLE todo_lists (
  message_id    INTEGER PRIMARY KEY REFERENCES messages(id),
  channel_id    INTEGER NOT NULL REFERENCES channels(id),
  author_id     INTEGER NOT NULL REFERENCES users(id),
  title         TEXT    NOT NULL,
  created_at_ms INTEGER NOT NULL);
CREATE TABLE todo_tasks (
  message_id    INTEGER NOT NULL REFERENCES messages(id),
  idx           INTEGER NOT NULL,
  name          TEXT    NOT NULL,
  description   TEXT    NOT NULL DEFAULT '',
  done          INTEGER NOT NULL DEFAULT 0 CHECK (done IN (0,1)),
  done_by       INTEGER REFERENCES users(id),
  done_at_ms    INTEGER,
  PRIMARY KEY (message_id, idx),
  UNIQUE (message_id, name));
```

A to-do list is a message whose body starts `/todo` and a title, each following
line a task ([PROTOCOL.md](./PROTOCOL.md) §5.16o). *Keyed on the message*, as `polls` (§3bd) is:
the list is placed, permissioned, moved and deleted as its message is. One
`todo_lists` row per list; `title` is the author's to rename, at most 250 bytes,
and starts as the body's first line. `todo_tasks` holds a row per task, numbered
from 0 in the order added: a task is named by `idx`, which never changes, since
tasks are only ever added at the end. `name` (at most 250 bytes, not blank) is
unique in its list, `description` at most 1,000 bytes; neither changes once
added. At most 200 tasks a list. `done_by` and `done_at_ms` are who marked a
task done and when, NULL while it is not done.

*Both tables reference `messages(id)` directly*, not each other, for the reason
`polls` gives: the purge of a channel (§3bb) clears each table holding a
`message_id` in creation order. `channel_id` follows a moved message (`MOVE_MESSAGE`), as `polls.channel_id`
does.

*Written* in the send's own transaction: the writer parses a `SEND` or
`SEND_REPLY` body that starts `/todo` and stores the list beside the message, or
refuses the send. Adding, marking and renaming are each one statement of their
own. Marking writes the state asked for and changes nothing when the task is
already in it, so two people marking a task at once agree. *A delete leaves the
rows*: every read joins a message that stands, so a deleted message's list is
never sent, and a restore brings it back as it was. An encrypted DM's body is not
the daemon's to read, so it never holds a list.

## 3by. Migration 0086 — exported copies of video messages

```sql
CREATE TABLE exported_video (
  attachment_id INTEGER NOT NULL REFERENCES attachments(id),
  version       TEXT NOT NULL,
  blob_key      TEXT NOT NULL,
  bytes         INTEGER NOT NULL,
  duration_ms   INTEGER NOT NULL,
  created_at_ms INTEGER NOT NULL,
  last_used_ms  INTEGER NOT NULL,
  PRIMARY KEY (attachment_id, version)) WITHOUT ROWID;
CREATE INDEX exported_video_lru ON exported_video(last_used_ms);
```

*`exported_video` is a cache*, as `rendered_audio` is: the H.264 + MP3 copies the
daemon has made of video messages (ARCH-135), keyed by the video's attachment and
`version`, which names the encoders and their settings, so a change to them makes
a new copy rather than serving an old one. *Written* when a copy is finished, and
only while its video is still there (`EXPORT_STORE`); `last_used_ms` *moved* each
time one is served (`EXPORT_TOUCH`). *Read* by `EXPORT_LOOKUP`, and by the orphan
sweep's reference check, which leaves a copy's blob alone while its row stands.
*Deleted* by the storage pass: under pressure, least recently used first and
before any attachment, and, pressure or not, as soon as its video is reclaimed.
No tombstone: a lost copy costs one transcode.

## 3bz. Migration 0087 — calls ([CALLS.md](./CALLS.md) §1, ARCH-73)

```sql
CREATE TABLE calls (
  id            INTEGER PRIMARY KEY AUTOINCREMENT,
  subject       TEXT NOT NULL,
  starter       INTEGER NOT NULL REFERENCES users(id),
  from_channel  INTEGER REFERENCES channels(id),
  started_at_ms INTEGER NOT NULL,
  ended_at_ms   INTEGER,
  end_reason    TEXT CHECK (end_reason IN ('left','ended','stopped')));
CREATE INDEX idx_calls_open ON calls(ended_at_ms) WHERE ended_at_ms IS NULL;
CREATE TABLE call_participants (
  id INTEGER PRIMARY KEY, call_id INTEGER NOT NULL REFERENCES calls(id),
  user_id INTEGER NOT NULL REFERENCES users(id),
  joined_at_ms INTEGER NOT NULL, left_at_ms INTEGER);
CREATE INDEX idx_call_parts_call ON call_participants(call_id, joined_at_ms);
CREATE INDEX idx_call_parts_user ON call_participants(user_id, call_id);
CREATE TABLE call_invitees (
  call_id INTEGER NOT NULL REFERENCES calls(id), user_id INTEGER NOT NULL REFERENCES users(id),
  invited_by INTEGER NOT NULL REFERENCES users(id), invited_at_ms INTEGER NOT NULL,
  declined_at_ms INTEGER, PRIMARY KEY (call_id, user_id)) WITHOUT ROWID;
CREATE INDEX idx_call_invitees_user ON call_invitees(user_id, call_id);
CREATE TABLE call_events (
  id INTEGER PRIMARY KEY, call_id INTEGER NOT NULL REFERENCES calls(id),
  at_ms INTEGER NOT NULL, user_id INTEGER NOT NULL REFERENCES users(id),
  kind TEXT NOT NULL CHECK (kind IN ('camera_on','camera_off','share_on','share_off',
                                     'record_on','record_off','subject')),
  detail TEXT);
CREATE INDEX idx_call_events_call ON call_events(call_id, at_ms);
CREATE TABLE call_recordings (
  id INTEGER PRIMARY KEY AUTOINCREMENT, call_id INTEGER NOT NULL REFERENCES calls(id),
  started_by INTEGER NOT NULL REFERENCES users(id), started_at_ms INTEGER NOT NULL,
  stopped_at_ms INTEGER,
  state TEXT NOT NULL DEFAULT 'recording' CHECK (state IN ('recording','processing','ready','failed')),
  spool TEXT, attachment_id INTEGER REFERENCES attachments(id), bytes INTEGER,
  duration_ms INTEGER, error TEXT);
CREATE INDEX idx_call_recs_call ON call_recordings(call_id);
CREATE INDEX idx_call_recs_state ON call_recordings(state);
CREATE TABLE call_transcripts (
  id INTEGER PRIMARY KEY, call_id INTEGER NOT NULL UNIQUE REFERENCES calls(id),
  created_at_ms INTEGER NOT NULL, language TEXT);
CREATE TABLE call_transcript_lines (
  id INTEGER PRIMARY KEY, transcript_id INTEGER NOT NULL REFERENCES call_transcripts(id),
  speaker INTEGER REFERENCES users(id), start_ms INTEGER NOT NULL, end_ms INTEGER NOT NULL,
  text TEXT NOT NULL);
CREATE INDEX idx_call_tlines ON call_transcript_lines(transcript_id, start_ms);
CREATE VIRTUAL TABLE call_transcripts_fts USING fts5(
  text, content='call_transcript_lines', content_rowid='id');
-- with an insert and a delete trigger keeping it in step, as messages_fts's do
ALTER TABLE channels ADD COLUMN call_id INTEGER REFERENCES calls(id);
CREATE UNIQUE INDEX idx_channels_call ON channels(call_id) WHERE call_id IS NOT NULL;
ALTER TABLE messages ADD COLUMN call_id INTEGER REFERENCES calls(id);
CREATE INDEX idx_messages_call ON messages(call_id) WHERE call_id IS NOT NULL;
```

*A call is a row of its own* ([CALLS.md](./CALLS.md) §1): until this migration a call lived only
in the net loop's memory. The live parts of a call — its participants'
connections, slots, tokens and device keys, its epoch — are still the loop's and
nothing else's; what is kept is what happened.

- **`calls`** — the subject, who started it, the conversation it was started from
  (`from_channel`, NULL from Calls home; the call has no other tie to it), its
  start and end, and how it ended: `left` (the last person left), `ended` (ended
  for everyone) or `stopped` (the daemon stopped with it open). Its `id` is the
  call's id everywhere, in the frames and in the HPKE info that binds each sealed
  key ([CALLS.md](./CALLS.md) §5.3), so the column is `AUTOINCREMENT`: an id is never used twice.
  *Written* when a call starts (`CALL_START`) and when it ends (`CALL_LOG` END);
  a rename changes `subject` (`CALL_LOG` SUBJECT). A writer starting over a row
  with no end closes it as `stopped`, at the last moment the call recorded — its
  latest join, leave or event, else its start — with every stay still open.
- **`call_participants`** — one row per stay: a join to its leave. A connection
  that drops keeps its seat for the rejoin grace ([PROTOCOL.md](./PROTOCOL.md) §5.17), and a rejoin
  within it is the same stay, so it writes nothing; a seat dropped past the grace
  is a leave.
- **`call_invitees`** — who was asked, by whom and when, and whether they declined.
  The starter is the first invitee, asked by themself, so *being an invitee is
  what lets a person see the call* — its page, its chat, its recording and its
  transcript — whether or not they joined; only an invitee may join.
- **`call_events`** — the timeline: a camera on or off, a share started or stopped,
  recording started or stopped, and each rename (`subject`, with the new subject
  in `detail`), each with who and when.
- **`call_recordings`** — one row per recording, made while the Recorder is in the
  call (`recording`), processed from its spool (`processing`) into one file
  (`ready`, with `attachment_id`, `bytes` and `duration_ms`) or not (`failed`,
  with `error`). The file is an attachment of the call's chat, so it is fetched
  and played as a video message is, by the call's people only. `spool` is the
  recording's directory under the data directory, kept until processing removes
  it.
- **`call_transcripts`** and **`call_transcript_lines`** — at most one transcript a
  call: lines of speaker, start and end (milliseconds from the call's start) and
  text, indexed by `call_transcripts_fts` for search. A transcribed call's lines
  are stored here whenever a run of it stops ([CALLS.md](./CALLS.md) §8.5).
- **`channels.call_id`** — the call's chat is a conversation the call owns: a
  `kind='dm'` channel with no `dm_key`, marked with its call (at most one per
  call), its members the call's invitees. Messaging, history, files and search
  reach it through membership as for any DM; every conversation list leaves it
  out.
- **`messages.call_id`** — the one message (kind `1`) a call started from a
  conversation leaves there, naming its call. A missed-call line from before this
  migration names none.

## 3ca. Migration 0088 — image previews (ARCH-137)

```sql
ALTER TABLE attachments ADD COLUMN width INTEGER;
ALTER TABLE attachments ADD COLUMN height INTEGER;
CREATE TABLE attachment_previews (
  attachment_id INTEGER NOT NULL REFERENCES attachments(id),
  rung          INTEGER NOT NULL,
  storage_key   TEXT NOT NULL,
  width         INTEGER NOT NULL,
  height        INTEGER NOT NULL,
  size          INTEGER NOT NULL,
  mime          TEXT NOT NULL,
  created_at_ms INTEGER NOT NULL,
  last_used_ms  INTEGER NOT NULL,
  PRIMARY KEY (attachment_id, rung)) WITHOUT ROWID;
CREATE INDEX attachment_previews_lru ON attachment_previews(last_used_ms);
```

- **`attachments.width`, `attachments.height`** — the original image's size in
  pixels, read from its own header when a transfer worker looked at it after
  upload. NULL for anything that is not a JPEG, PNG or WebP, for an image whose
  header did not parse, and for every attachment uploaded before this migration.
- **`attachment_previews`** — the daemon's smaller copies of an image attachment,
  one row per **rung**: `1` the inline preview a message shows in the timeline,
  `2` the expanded one the image viewer shows ([docs/details/IMAGE-PREVIEWS.md](./IMAGE-PREVIEWS.md)).
  Each is in its original's format (`mime`), and its bytes are a blob of their
  own under `storage_key` — the original's key and `-1` or `-2`, which no other
  blob's key can be. *Written* when a transfer worker has stored both rungs, and
  only while the attachment is there and not reclaimed (`PREVIEW_STORE`); an
  image that fits the inline box and is small, or is a GIF, HEIC or animated
  image, or was refused by a decode bound, gets no rows. `last_used_ms` is
  *moved* each time a rung is served (`PREVIEW_TOUCH`). *Read* by
  `PREVIEW_LOOKUP`, behind the attachment's own download gate, and by the orphan
  sweep's reference check, which leaves a preview's blob alone while its row
  stands.

*It is derived data*, as `exported_video` is: made again from the original.
*Deleted* by the storage pass: under pressure, least recently served first and
before any attachment tier; and, pressure or not, as soon as its attachment's
bytes are reclaimed or its message deleted. No tombstone: a client that finds a
rung missing (`PREVIEW_MISSING`) shows the original instead, so there is nothing
for a reader to be told.

## 3cb. Migration 0089 — which messages a rendering speaks (REQ-250)

```sql
CREATE TABLE rendered_audio_uses (
  message_id INTEGER NOT NULL REFERENCES messages(id),
  handle     BLOB NOT NULL,
  PRIMARY KEY (message_id, handle)) WITHOUT ROWID;
CREATE INDEX rendered_audio_uses_handle ON rendered_audio_uses(handle);
```

A read-aloud rendering (`rendered_audio`, §3ag) is keyed by what was said and
in whose voice, not by message, so the handle of an aged message worked out
again would miss a rendering made before a rename or a change of voice. Each
lookup of a message's speech records the pair here (`TTS_USE`, a writer job the
lookup's answer sends). *Read* by message retention: when the storage pass
removes a message by age, it deletes every rendering the message was spoken
under, every model version, and queues the bytes for reclaim. A row goes with
its message; a lost row only leaves its rendering to the cache's own
reclamation.

## 3cc. Migration 0090 — tokens for agents and bots ([MCP.md](./MCP.md) §3.1)

```sql
CREATE TABLE principal_tokens (
  id              INTEGER PRIMARY KEY,
  token_hash      BLOB NOT NULL,
  user_id         INTEGER NOT NULL REFERENCES users(id),
  name            TEXT NOT NULL,
  scopes          TEXT NOT NULL DEFAULT '',
  created_by      INTEGER NOT NULL REFERENCES users(id),
  created_at_ms   INTEGER NOT NULL,
  last_used_at_ms INTEGER NOT NULL DEFAULT 0,
  last_used_from  TEXT NOT NULL DEFAULT '');
CREATE UNIQUE INDEX principal_tokens_hash ON principal_tokens(token_hash);
CREATE INDEX principal_tokens_user ON principal_tokens(user_id);
```

The bearer tokens of the principals that are not people: an **agent**'s now
(`users.kind = 'agent'`, migration 0071), an app's **bot** later, in the one
table. The writer refuses a row for any other kind.

- `token_hash` — the **SHA-256 of the token**, never the token: 32 random bytes,
  shown once as a fixed prefix and the bytes in base64url, as a webhook token
  is (§3h). The unique index makes a request's lookup one probe.
- `user_id` — the agent (or bot) it belongs to.
- `name` — what the minter called it ("CI runner").
- `scopes` — the scope names chosen at minting, space-separated, each from the
  catalog (`libs/ocwire/src/ocw/scopes.c`, [docs/details/APPS.md](./APPS.md) §4).
- `created_by`, `created_at_ms` — who minted it, and when.
- `last_used_at_ms`, `last_used_from` — its last use and the address it came
  from, written at most once a minute per token; 0 and empty until it is used.

*Written* by minting (an agent holds at most 10). *Read* by the token list,
which never returns the hash, and by the lookup a request authenticates with,
which refuses a token whose row is gone. *Deleted* by revoking, and with every
other token of the agent when the agent is removed, in the same transaction as
its channel memberships; its messages stay under its name.

## 3cd. Migration 0091 — a person's AI-client connections ([AUTH.md](./AUTH.md) §8.13)

```sql
CREATE TABLE oauth_clients (
  id            INTEGER PRIMARY KEY,
  client_id     TEXT NOT NULL UNIQUE,
  kind          TEXT NOT NULL CHECK (kind IN ('registered','document')),
  name          TEXT NOT NULL,
  redirect_uris TEXT NOT NULL,
  created_at_ms INTEGER NOT NULL,
  created_from  TEXT NOT NULL DEFAULT '',
  fetched_at_ms INTEGER NOT NULL DEFAULT 0);
CREATE TABLE oauth_approvals (
  id              INTEGER PRIMARY KEY,
  request_hash    BLOB NOT NULL UNIQUE,
  code_hash       BLOB NOT NULL UNIQUE,
  client_id       TEXT NOT NULL,
  client_name     TEXT NOT NULL,
  redirect_uri    TEXT NOT NULL,
  code_challenge  TEXT NOT NULL,
  state           TEXT NOT NULL,
  resource        TEXT NOT NULL,
  created_at_ms   INTEGER NOT NULL,
  expires_at_ms   INTEGER NOT NULL,
  created_from    TEXT NOT NULL DEFAULT '',
  status          INTEGER NOT NULL DEFAULT 0,
  approved_by     INTEGER REFERENCES users(id),
  lifetime_days   INTEGER NOT NULL DEFAULT 0,
  auth_code_hash  BLOB,
  auth_code_until INTEGER NOT NULL DEFAULT 0);
CREATE UNIQUE INDEX oauth_approvals_auth_code ON oauth_approvals(auth_code_hash)
  WHERE auth_code_hash IS NOT NULL;
CREATE TABLE mcp_connections (
  id              INTEGER PRIMARY KEY,
  user_id         INTEGER NOT NULL REFERENCES users(id),
  client_id       TEXT NOT NULL,
  client_name     TEXT NOT NULL,
  resource        TEXT NOT NULL,
  lifetime_days   INTEGER NOT NULL DEFAULT 0,
  expires_at_ms   INTEGER NOT NULL DEFAULT 0,
  created_at_ms   INTEGER NOT NULL,
  last_used_at_ms INTEGER NOT NULL DEFAULT 0,
  last_used_from  TEXT NOT NULL DEFAULT '',
  refresh_hash    BLOB,
  revoked_at_ms   INTEGER NOT NULL DEFAULT 0);
CREATE UNIQUE INDEX mcp_connections_refresh ON mcp_connections(refresh_hash)
  WHERE refresh_hash IS NOT NULL;
CREATE INDEX mcp_connections_user ON mcp_connections(user_id);
CREATE TABLE mcp_access_tokens (
  token_hash    BLOB PRIMARY KEY,
  connection_id INTEGER NOT NULL REFERENCES mcp_connections(id),
  expires_at_ms INTEGER NOT NULL) WITHOUT ROWID;
CREATE INDEX mcp_access_tokens_connection ON mcp_access_tokens(connection_id);
ALTER TABLE messages ADD COLUMN via TEXT NOT NULL DEFAULT '';
```

The daemon as the MCP endpoint's OAuth authorization server, for a person's own
AI client ([AUTH.md](./AUTH.md) §8.13). Every secret is stored as its **SHA-256**, never
itself: the authorize page's handle, the eight-letter code, the authorization
code, the refresh token and each access token.

- **`oauth_clients`** — a client that identified itself. `kind` `'registered'`:
  by Dynamic Client Registration, its `client_id` minted here, `created_from`
  the address that registered it. `'document'`: by a Client ID Metadata
  Document, its `client_id` the document's `https` URL, fetched again once
  `fetched_at_ms` is 24 hours old. `redirect_uris` is the declared URIs, one to
  a line.
- **`oauth_approvals`** — one authorize request, from the page that showed it to
  the code exchange. `request_hash` is the page's own handle (it refreshes by
  it), `code_hash` the code the person types in their app; `client_name`,
  `redirect_uri`, `code_challenge` (PKCE `S256`), `state` and `resource` the
  checked request; `expires_at_ms` ten minutes on. `status` 0 pending, 1
  approved, 2 declined, 3 collected. On approval `approved_by` is the person,
  `lifetime_days` what they chose, `auth_code_hash` the authorization code's
  hash and `auth_code_until` 60 seconds on. A row is deleted an hour after it
  expired.
- **`mcp_connections`** — what an approval made: the person, the client and its
  name as approved, the `resource` it is bound to, `lifetime_days` chosen (0, 30,
  90 or 365; 0 never ends) and `expires_at_ms` (0 for never), the current
  refresh token's hash (`refresh_hash`, replaced on every refresh), and its last
  use and address, written at most once a minute. Revoking sets
  `revoked_at_ms` and deletes its access tokens; the row stays for the list.
- **`mcp_access_tokens`** — each access token's hash against its connection, an
  hour each; expired rows are deleted on the next refresh of their connection.
- **`messages.via`** — the client's name on a post made through a connection,
  `''` on every other.

*Read* by the token lookup at `/mcp`, which refuses a token past its expiry, a
connection revoked or past its lifetime, and a person removed. *Written* only
by the writer's OAuth jobs; removing a person revokes their connections.

## 3ce. Migration 0092 — outgoing webhooks ([WEBHOOKS.md](./WEBHOOKS.md))

```sql
CREATE TABLE outgoing_webhooks (
  id               INTEGER PRIMARY KEY,
  url              TEXT NOT NULL,
  events           TEXT NOT NULL,
  secret_sealed    BLOB NOT NULL,
  enabled          INTEGER NOT NULL DEFAULT 1,
  disabled_reason  TEXT NOT NULL DEFAULT '',
  created_by       INTEGER NOT NULL REFERENCES users(id),
  created_at_ms    INTEGER NOT NULL,
  failing_since_ms INTEGER NOT NULL DEFAULT 0);
CREATE TABLE outgoing_webhook_channels (
  webhook_id INTEGER NOT NULL REFERENCES outgoing_webhooks(id),
  channel_id INTEGER NOT NULL REFERENCES channels(id),
  PRIMARY KEY (webhook_id, channel_id)) WITHOUT ROWID;
CREATE INDEX outgoing_webhook_channels_channel ON outgoing_webhook_channels(channel_id);
CREATE TABLE webhook_deliveries (
  id          INTEGER PRIMARY KEY,
  webhook_id  INTEGER NOT NULL REFERENCES outgoing_webhooks(id),
  event_id    TEXT NOT NULL,
  payload     TEXT NOT NULL,
  attempts    INTEGER NOT NULL DEFAULT 0,
  next_at_ms  INTEGER NOT NULL,
  last_reason TEXT NOT NULL DEFAULT '');
CREATE INDEX webhook_deliveries_due ON webhook_deliveries(next_at_ms);
CREATE INDEX webhook_deliveries_webhook ON webhook_deliveries(webhook_id);
```

The addresses the workspace POSTs its events to ([docs/details/WEBHOOKS.md](./WEBHOOKS.md)).

- `url` — the https address; the writer refuses any other.
- `events` — the event types it receives, space-separated, each one of the
  allowed set ([WEBHOOKS.md](./WEBHOOKS.md) §2).
- `secret_sealed` — the **signing secret sealed under the factor key**
  (`ocd_factor_seal`, libs/openchimed/src/ocd/totp.h; the webhook's id is the associated data).
  It keys an HMAC, so it cannot be kept as a hash; it is shown once at creation,
  never listed, and opened only by the delivery worker.
- `enabled`, `disabled_reason` — whether deliveries are made; why not, when the
  writer disabled it after a day of failures ("" when a person did).
- `created_by`, `created_at_ms` — the owner or admin who made it, and when.
- `failing_since_ms` — when its deliveries began failing; 0 while they succeed.
- `outgoing_webhook_channels` — the named channels it watches, public or
  private, never a DM or group DM. None means it receives only the events of
  no channel (`user_change`, `team_join`, `channel_created`, `emoji_changed`).
- `webhook_deliveries` — one event for one webhook: `event_id` is the same on
  every attempt, `payload` the envelope as sent, `attempts` how many were made,
  `next_at_ms` when the next is due, `last_reason` the last failure's
  `X-Slack-Retry-Reason`, and `first_at_ms` (migration 0135) when it was first
  tried, 0 until the first attempt fails: retries stop 24 hours after it.

*Written* by creating, enabling, disabling and deleting a webhook (owners and
admins, audited), and by every event write, which queues a delivery for each
enabled webhook that receives it in the same transaction. *Read* by the list,
which never returns the secret, and by the delivery worker. *Deleted*: a
delivery when it succeeds or its eighth attempt fails; a webhook's rows, its
channels and its deliveries together when it is deleted.

## 3cf. Migration 0093 — a mute for a set time (REQ-137)

```sql
ALTER TABLE notification_prefs ADD COLUMN muted_until_ms INTEGER NOT NULL DEFAULT 0;
```

When a timed mute ends: `muted = 1` with `muted_until_ms` the instant, or `0`
for a mute with no end. *Written* by `SET_MUTE` ([PROTOCOL.md](./PROTOCOL.md) §5.16): muting
for `minutes` stores now plus those minutes, the instant resolved once by the
daemon and the minutes cut to a week; muting with `0` stores no end; unmuting
clears both columns. *Cleared* on the tick that fires reminders
(`OCD_JOB_EXPIRE_MUTES`), which sets `muted = 0, muted_until_ms = 0` on every
row whose instant has passed and sends each affected person their
`NOTIFY_PREFS`, so every query that reads `muted` stays as it is. *Read* by
`NOTIFY_PREFS`, which reports a passed instant as unmuted, and by the push
collector, which treats a muted row whose instant has passed as unmuted even
before the sweep has run. Every row before this reads `0`.

## 3cg. Migration 0094 — conversations left out of search (REQ-081)

```sql
CREATE TABLE search_excluded (
  user_id       INTEGER NOT NULL REFERENCES users(id),
  channel_id    INTEGER NOT NULL REFERENCES channels(id),
  created_at_ms INTEGER NOT NULL,
  PRIMARY KEY (user_id, channel_id)
);
```

A conversation a person leaves out of their own search. *Written* by
`SET_SEARCH_EXCLUDE` ([PROTOCOL.md](./PROTOCOL.md)): a row added for a conversation they can read,
at most 256 a person, or removed. *Kept* when they leave the channel, so it holds
again if they rejoin. *Read* by every search of theirs, which leaves these
conversations out unless the search names one with `in:` or is scoped to it, and
sent to them as `SEARCH_EXCLUDED`.

## 3ch. Migration 0095 — a legal hold's kept originals (REQ-252)

```sql
CREATE TABLE held_originals (
  id            INTEGER PRIMARY KEY,
  original_id   INTEGER NOT NULL,
  channel_id    INTEGER NOT NULL,
  author_id     INTEGER NOT NULL,
  body          TEXT,
  attachments   TEXT,
  created_at_ms INTEGER NOT NULL,
  edited_at_ms  INTEGER,
  action        TEXT NOT NULL CHECK (action IN ('delete','edit')),
  by_user       INTEGER NOT NULL,
  at_ms         INTEGER NOT NULL
);
CREATE INDEX idx_held_originals_message ON held_originals(original_id);
CREATE INDEX idx_held_originals_age ON held_originals(created_at_ms);
```

The message as it stood before a delete or an edit made while the legal hold
(`OPENCHIME_LEGAL_HOLD`) was on: its id (`original_id`), channel, author,
body, its files' ids then (comma-separated), its created and edited times, and
which action, by whom and when. *Written* by `DELETE` and `EDIT` while the hold
is on, before they change the message; nothing is written while it is off.
*Read* by nothing a client can ask for: it is compliance capture's (REQ-345).
The message is `original_id`, not `message_id`, so the sweeps that clear every
table naming a message by that column -- retention's and a channel purge's --
leave it. *Removed* by retention once the hold is lifted, by `created_at_ms`,
the message's own age.

## 3ci. Migration 0096 — a member's history floor

```sql
ALTER TABLE channel_members ADD COLUMN history_from_id INTEGER NOT NULL DEFAULT 0;
```

Someone added to a DM "from now" (`ADD_TO_DM`, [PROTOCOL.md](./PROTOCOL.md)) reads nothing at or
below the message that was newest when they were added: `history_from_id` is that
message's id, and `0` -- every row before this, and everyone added with the full
history -- reads all of it. *Written* by `ADD_TO_DM`. *Read* by every read path that
leaves out what a block withheld from the reader (§3br), through the one SQL fragment
`OCD_SQL_ABOVE_FLOOR` beside each: history and backfill, a message's neighbourhood,
search, threads, activity and mentions, pins, files, unread counts, push and MCP reads.

## 3cj. Migration 0097 — an image's description (REQ-395)

```sql
ALTER TABLE attachments ADD COLUMN alt_text TEXT NOT NULL DEFAULT '';
```

An image's description, for a reader who cannot see it: at most 1,000 bytes of
UTF-8, `''` for none, and `''` for every file that is not an image. *Written*
by `UPLOAD_BEGIN` and changed by `SET_ALT_TEXT`, its uploader's alone
([PROTOCOL.md](./PROTOCOL.md) §5.14g). *Read* with a message's attachments, so
it rides every attachment entry for an image. Every row before this reads `''`.

## 3ck. Migration 0098 — profile fields' dates, people and sections (REQ-240)

```sql
CREATE TABLE profile_fields (
  id            INTEGER PRIMARY KEY,
  label         TEXT NOT NULL,
  kind          TEXT NOT NULL CHECK (kind IN ('text','link','date','person')),
  position      INTEGER NOT NULL,
  created_at_ms INTEGER NOT NULL,
  section       TEXT NOT NULL DEFAULT '');
```

`profile_fields` (§3bs) is made again with two more kinds and a section, its
rows and ids kept, so `profile_field_values` still points at them; a CHECK
cannot be widened in place. `section` is the heading the profile groups the
field under, 0–32 bytes, `''` for none. *Written* by `SET_PROFILE_FIELD`
([PROTOCOL.md](./PROTOCOL.md)), which also sets the section on a rename. A
`date` value is a real day as `YYYY-MM-DD`; a `person` value is the decimal id
of someone in the workspace who is not removed, a visitor or the workspace
itself; both checked when the value is set, anything else refused with
`INVALID_PROFILE_FIELD`. A person removed later keeps the value; the profile
shows "Former member". *Read* as in §3bs, `PROFILE_FIELDS` carrying the
section. Every row before this reads `''`.

## 3cl. Migration 0099 — when a member last opened a channel (REQ-031)

```sql
ALTER TABLE channel_members ADD COLUMN last_visit_ms INTEGER NOT NULL DEFAULT 0;
```

When this member last opened this channel, `0` until the first time.
*Written* by `CHANNEL_VISITED` ([PROTOCOL.md](./PROTOCOL.md)), which a client
sends as its person opens a channel; a visit within an hour of the one stored
writes nothing, so switching back and forth does not write every time.
*Read* by `CHANNEL_LIST`, which reports it as `last_visit`, the join time when
it is `0`, beside `may_leave` (the row's `direct`), so a client can offer to
tidy up channels not opened for a month. Every row before this reads `0`.

## 3cm. Migration 0100 — a channel's bookmarks (REQ-397)

```sql
CREATE TABLE channel_bookmarks (
  id            INTEGER PRIMARY KEY,
  channel_id    INTEGER NOT NULL REFERENCES channels(id),
  title         TEXT NOT NULL,
  address       TEXT NOT NULL,
  position      INTEGER NOT NULL,
  created_by    INTEGER NOT NULL,
  created_at_ms INTEGER NOT NULL
);
CREATE INDEX channel_bookmarks_by_channel ON channel_bookmarks(channel_id, position);
```

A channel's standing links, in `position` order from 0 with no gaps: a removal
or a move renumbers the rest. *Written* by `SET_BOOKMARK`, `REMOVE_BOOKMARK` and
`MOVE_BOOKMARK` ([PROTOCOL.md](./PROTOCOL.md) §5.7b), by a manager of the
channel, an admin or an owner. *Read* by `LIST_BOOKMARKS` and sent whole after
every change. Kept by channel alone, with no `message_id`, so purging a channel
removes its bookmarks with everything else it holds.

## 3cn. Migration 0101 — an edited message's earlier versions (REQ-051)

```sql
CREATE TABLE message_versions (
  id             INTEGER PRIMARY KEY,
  message_id     INTEGER NOT NULL REFERENCES messages(id),
  body           BLOB,
  replaced_at_ms INTEGER NOT NULL);
CREATE INDEX message_versions_msg ON message_versions(message_id, id);
```

*Written* by `EDIT`, in the edit's own transaction: the body it replaces, as
stored (an encrypted DM's as its ciphertext), and when. *Read* by
`GET_MESSAGE_VERSIONS` ([PROTOCOL.md](./PROTOCOL.md)), newest first, for
anyone who may read the message, and never while it is deleted. Not in the
search index, and nothing in it notifies or counts unread. A delete that keeps
a hold (`deleted_holds`, §3aq) keeps the versions with it, so a restore brings
them back; when the hold is purged, or a delete keeps none, they are deleted.

## 3co. Migration 0102 — reminders for people and channels (REQ-283)

```sql
CREATE TABLE reminders (
  id                INTEGER PRIMARY KEY,
  creator_id        INTEGER NOT NULL REFERENCES users(id),
  target_user_id    INTEGER NOT NULL DEFAULT 0,
  target_channel_id INTEGER NOT NULL DEFAULT 0,
  text              TEXT NOT NULL,
  message_id        INTEGER NOT NULL DEFAULT 0,
  next_at_ms        INTEGER NOT NULL,
  repeat            TEXT NOT NULL DEFAULT 'none'
                    CHECK (repeat IN ('none','daily','weekdays','weekly','monthly')),
  anchor_day        INTEGER NOT NULL DEFAULT 1,
  created_at_ms     INTEGER NOT NULL);
```

A reminder for a person (`target_user_id`, the creator included) or a channel
(`target_channel_id`), never both. *Written* by `SET_REMINDER`
([PROTOCOL.md](./PROTOCOL.md)), its creator's alone; `anchor_day` is the day
of the month, in the creator's zone, a monthly one keeps. *Fired* by the
reminder sweep (`OCD_JOB_FIRE_REMINDERS`): the workspace's own sender posts it,
then a repeating one moves to its next time in the creator's zone
(`users.tz_offset_min`) and a one-off is deleted; one whose target can no
longer be reached is deleted and its creator told. *Read* by `REMINDERS`.

## 3cp. Migration 0103 — a summary of a thread (REQ-310)

```sql
ALTER TABLE summary_requests ADD COLUMN root_id INTEGER NOT NULL DEFAULT 0;
```

The thread a queued summary request is for (`SUMMARIZE`'s thread scope,
[PROTOCOL.md](./PROTOCOL.md)), 0 for a span of the conversation. The summary
the worker makes of it is a period node (`summary_nodes.kind` 3) carrying that
`root_id`; a span's period has none, and each is found only by its own kind
of request. Every row before this reads `0`.

## 3cq. Migration 0104 — files kept after a delete (REQ-052)

```sql
ALTER TABLE attachments ADD COLUMN detached_at_ms INTEGER NOT NULL DEFAULT 0;
ALTER TABLE attachments ADD COLUMN detached_by INTEGER NOT NULL DEFAULT 0;
```

When a person's `DELETE` detached the file, and who deleted it; `0` for every
other file, a retention pass's or a purge's included. *Written* by `DELETE`,
and cleared when `RESTORE` or `RESTORE_FILE` ([PROTOCOL.md](./PROTOCOL.md))
attaches it again. *Read* by the storage pass, whose orphan sweep leaves such
a file, and a video's poster with it, for `OPENCHIME_FILE_RECOVERY_DAYS` after
it was detached; and by `LIST_DELETED_FILES`. Every row before this reads `0`.

## 3cr. Migration 0105 — who may post in a channel (REQ-398)

```sql
ALTER TABLE channels ADD COLUMN post_policy INTEGER NOT NULL DEFAULT 0;
```

`0` everyone may post; `1` its managers, admins and owners alone. *Written* by
`UPDATE_CHANNEL` ops 7 and 8 ([PROTOCOL.md](./PROTOCOL.md) §5.7a). *Read* by
every post into the channel (`SEND`, `SEND_REPLY`, `MOVE_MESSAGE`), and sent
with `CHANNEL_INFO` and `CHANNEL_LIST`. Every channel before this reads `0`.

## 3cs. Migration 0106 — the workspace's linkifiers

```sql
CREATE TABLE linkifiers (
  id            INTEGER PRIMARY KEY,
  pattern       TEXT NOT NULL,
  address       TEXT NOT NULL,
  position      INTEGER NOT NULL,
  created_at_ms INTEGER NOT NULL);
```

Patterns that turn text into links ([MARKDOWN.md](./MARKDOWN.md) §4), in
`position` order. *Written* by `SET_LINKIFIER` ([PROTOCOL.md](./PROTOCOL.md)),
an owner's or admin's, at most 50, each checked as every client will apply it;
audited. *Read* at sign-in and after each change, as `LINKIFIERS`. A body is
never rewritten by them.

## 3ct. Migration 0107 — a DM closed (REQ-399)

```sql
ALTER TABLE channel_members ADD COLUMN closed INTEGER NOT NULL DEFAULT 0;
```

`1` when this member closed the DM or group DM: it is out of their sidebar.
*Written* by `SET_CLOSED`, theirs alone; *cleared* for whoever had closed it by
any new message in it, a thread reply included, and for the opener by
`OPEN_DM`/`OPEN_GROUP_DM` ([PROTOCOL.md](./PROTOCOL.md) §5.12). *Read* by
`CHANNEL_LIST`. Every row before this reads `0`.

## 3cu. Migration 0108 — a DM turned into a private channel (REQ-400)

```sql
CREATE TABLE dm_conversions (
  channel_id    INTEGER PRIMARY KEY REFERENCES channels(id),
  proposed_by   INTEGER NOT NULL,
  name          TEXT NOT NULL,
  created_at_ms INTEGER NOT NULL
);
CREATE TABLE dm_conversion_votes (
  channel_id    INTEGER NOT NULL REFERENCES channels(id),
  user_id       INTEGER NOT NULL,
  agreed_at_ms  INTEGER NOT NULL,
  PRIMARY KEY (channel_id, user_id)
);
```

One proposal waiting per DM, and who has agreed to it, the proposer first.
*Written* by `PROPOSE_DM_CONVERSION` and `ANSWER_DM_CONVERSION`; *cleared* by a
decline, a withdrawal, or the conversion itself, which in the same step makes
the row in `channels` a private channel (`kind='channel'`, its name,
`is_public=0`, `dm_key` NULL, `created_by` the proposer) and the proposer its
first manager ([PROTOCOL.md](./PROTOCOL.md) §5.12).

## 3cv. Migration 0109 — to-do (REQ-231, REQ-283)

```sql
ALTER TABLE saved_items ADD COLUMN done_at_ms INTEGER;
CREATE TABLE todo_items (
  id             INTEGER PRIMARY KEY,
  user_id        INTEGER NOT NULL REFERENCES users(id),
  text           TEXT NOT NULL,
  due_ms         INTEGER,
  remind_at_ms   INTEGER,
  reminded_at_ms INTEGER,
  done_at_ms     INTEGER,
  created_at_ms  INTEGER NOT NULL
);
CREATE INDEX idx_todo_user ON todo_items(user_id, done_at_ms);
CREATE INDEX idx_todo_remind ON todo_items(remind_at_ms) WHERE remind_at_ms IS NOT NULL AND reminded_at_ms IS NULL;
```

A saved message checked off, and a person's own to-do items. *Written* by
`SAVE_ITEM`'s ops done and not done, and by `SET_TODO`; *read* by `LIST_SAVED`,
which lists done ones for 30 days, and by the reminder tick, which fires a
reminder once (`reminded_at_ms`) and never one that is done. A to-do item's
fired reminder is a row of `LIST_ACTIVITY` ([PROTOCOL.md](./PROTOCOL.md)).

## 3cw. Migration 0110 — a text file's summary (REQ-310)

```sql
ALTER TABLE summary_requests ADD COLUMN attachment_id INTEGER NOT NULL DEFAULT 0;
```

The file a request summarizes (`SUMMARIZE` scope 5), 0 for a conversation's
span. Its summary is a `summary_nodes` row keyed `f:<attachment id>`.

## 3cx. Migration 0111 — the daily recap (REQ-310)

```sql
CREATE TABLE recap_channels (user_id INTEGER NOT NULL REFERENCES users(id),
                             channel_id INTEGER NOT NULL REFERENCES channels(id),
                             PRIMARY KEY (user_id, channel_id));
ALTER TABLE users ADD COLUMN recap_time_min INTEGER NOT NULL DEFAULT 480;
ALTER TABLE users ADD COLUMN recap_days INTEGER NOT NULL DEFAULT 62;
ALTER TABLE users ADD COLUMN recap_tz_min INTEGER NOT NULL DEFAULT 0;
ALTER TABLE users ADD COLUMN recap_last_ms INTEGER NOT NULL DEFAULT 0;
ALTER TABLE summary_requests ADD COLUMN recap_run INTEGER NOT NULL DEFAULT 0;
CREATE TABLE recap_runs (id INTEGER PRIMARY KEY AUTOINCREMENT, user_id INTEGER NOT NULL REFERENCES users(id),
                         pending INTEGER NOT NULL, created_at_ms INTEGER NOT NULL);
CREATE TABLE recap_parts (run_id INTEGER NOT NULL REFERENCES recap_runs(id), channel_id INTEGER NOT NULL,
                          ok INTEGER NOT NULL, body TEXT, PRIMARY KEY (run_id, channel_id));
```

*Written* by `RECAP_SET` (the channels, the time, the days as bits from Sunday,
the offset) and by the recap tick: `recap_last_ms` when a person's recap was due,
a `recap_runs` row with the requests it queued (`summary_requests.recap_run`),
each answer as a `recap_parts` row. *Cleared* when the run's last part is in and
the recap posted ([SUMMARIES.md](./SUMMARIES.md) §7a).

## 3cy. Migration 0112 — who may start a call from a channel (REQ-301)

```sql
ALTER TABLE channels ADD COLUMN call_policy INTEGER NOT NULL DEFAULT 0;
```

`0` everyone, `1` the channel's managers, admins and owners, `2` nobody. Every
channel before this reads `0`. *Written* by `UPDATE_CHANNEL` ops 9 to 11
([PROTOCOL.md](./PROTOCOL.md)), by a manager of the channel, an admin or an
owner. *Read* by `CALL_START` from the channel, which it refuses with
`CALLS_RESTRICTED` when the starter does not meet it, and carried on
`CHANNEL_INFO` and `CHANNEL_LIST`. A DM's is never read.

## 3cz. Migration 0113 — a person's own file folders (REQ-143)

```sql
CREATE TABLE file_folders (
  id        INTEGER PRIMARY KEY,
  user_id   INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  name      TEXT NOT NULL,
  position  INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX file_folders_user ON file_folders(user_id, position);
CREATE TABLE file_folder_items (
  folder_id     INTEGER NOT NULL REFERENCES file_folders(id) ON DELETE CASCADE,
  attachment_id INTEGER NOT NULL REFERENCES attachments(id) ON DELETE CASCADE,
  added_at_ms   INTEGER NOT NULL,
  PRIMARY KEY (folder_id, attachment_id)
) WITHOUT ROWID;
CREATE INDEX file_folder_items_attachment ON file_folder_items(attachment_id);
```

A person's folders, in their order (`position`, numbered `0..` again after each
delete or move), and the files in each; a file may be in several. *Written* by
`SET_FILE_FOLDER` and `FILE_FOLDER_ITEM` ([PROTOCOL.md](./PROTOCOL.md)), at most
50 folders a person and 500 rows a folder. *Read* by `LIST_FILE_FOLDERS` and
`LIST_FILES` by folder, which list and count only the files the person can read
now. *Deleted* with the folder, the person or the attachment.

## 3da. Migration 0114 — SCIM's id for an account (REQ-253)

```sql
ALTER TABLE users ADD COLUMN scim_external_id TEXT;
```

The identity provider's own id for an account it made or manages over SCIM
([AUTH.md](./AUTH.md) §8.14), as it sent it in `externalId`; `NULL` for every
other account. *Written* by SCIM's `POST`, `PUT` and `PATCH`; *read* by its
answers and by a `GET /Users` filtered on `externalId`. The account itself
needs no other column: it is a row like any, its `subject` `scim:<address>`
and `email` the address, until its first verified sign-in adds its identity.

## 3db. Migration 0115 — a video message's transcript (REQ-165)

```sql
ALTER TABLE attachment_media ADD COLUMN transcript_id INTEGER REFERENCES attachments(id);
CREATE INDEX attachment_media_transcript ON attachment_media(transcript_id);
```

A video message's transcript ([VIDEO-MESSAGES.md](./VIDEO-MESSAGES.md) §10b): a `text/plain` upload of its
timed lines, `NULL` for none. *Written* by `ATTACH_MEDIA_SET`, held to the
poster's rules; its words, without the times, go into `snippets_fts` under the
video's id. *Read* into a video's attachment entry. It is kept as the poster
is: readable by whoever may read the video once the video is on a message, and
collected with the video by the storage sweep, never on its own account.

## 3dc. Migration 0116 — the web widget's sessions ([WEB-WIDGET.md](./WEB-WIDGET.md))

```sql
CREATE TABLE widget_sessions (
  user_id       INTEGER PRIMARY KEY REFERENCES users(id),
  token_hash    BLOB NOT NULL UNIQUE,
  origin        TEXT NOT NULL,
  thread_root   INTEGER NOT NULL DEFAULT 0,
  created_at_ms INTEGER NOT NULL,
  seen_at_ms    INTEGER NOT NULL
);
```

One row a web visitor (`users.kind = 'visitor'`): the SHA-256 of its token, which
is shown to the visitor once and never kept; the site it came from; and the
thread its chat lives in, `0` until its first message. *Written* by the widget's
session request, which makes the visitor and the row in one transaction, and by
the visitor's first message, which sets `thread_root` in the transaction that
posts the root. *Read* when a token is presented (`seen_at_ms` is touched), when a
visitor posts — its post must be that thread's, or the root while there is none —
and when its thread is read for it.

## 3dd. Migration 0117 — how a name is said (REQ-240)

```sql
ALTER TABLE users ADD COLUMN pronunciation TEXT;
```

How the person says their name, as they write it for a reader ("DAH-na LEE"),
at most 100 bytes. *Written* by `SET_PROFILE` ([PROTOCOL.md](./PROTOCOL.md)),
an empty value clearing it to NULL. *Read* beside the name, so it rides the
roster (`USER_LIST`) as well as `PROFILE_INFO`, and by `VOICE_PREVIEW_GET` with a
`user_id`, which speaks it. Nullable: absent is "not said". Every row before
this reads NULL.

## 3de. Migration 0119 — search channels ([SEARCH-CHANNELS.md](./SEARCH-CHANNELS.md))

`channels.kind` admits `'search'`. SQLite cannot widen a CHECK in place, so the
table is rebuilt — made anew with every column, index and default it had, copied,
the old one dropped and the new one renamed — with foreign keys off for this
migration alone and every reference to `channels` checked before it commits
(`OCD_MIGRATE_REBUILD`). The three triggers on `messages` that keep the search index
read `channels`, so they are dropped first and made again as they were.

```sql
CREATE TABLE search_channels (
  channel_id    INTEGER PRIMARY KEY REFERENCES channels(id),
  query         TEXT NOT NULL,
  scope         INTEGER NOT NULL CHECK (scope IN (0,1)),
  created_by    INTEGER NOT NULL REFERENCES users(id),
  created_at_ms INTEGER NOT NULL
);
CREATE INDEX idx_search_channels_creator ON search_channels(created_by);
```

One row a search channel: its query as typed, its scope — `0` public channels
only, `1` also its creator's private channels and DMs, fixed when it is made — and
its creator. Its `channels` row is `kind = 'search'`, `is_public = 0`, and its
members are `channel_members` rows as any channel's. *Written* when one is made,
and its query by its creator. *Read* by a page or a backfill of it, and by every
message stored, which is asked of each query whose scope could hold it.
## 3df. Migration 0120 — a channel's feeds (REQ-403)

```sql
CREATE TABLE channel_feeds (
  id             INTEGER PRIMARY KEY,
  channel_id     INTEGER NOT NULL REFERENCES channels(id) ON DELETE CASCADE,
  url            TEXT NOT NULL,
  title          TEXT NOT NULL DEFAULT '',
  added_by       INTEGER REFERENCES users(id) ON DELETE SET NULL,
  added_at_ms    INTEGER NOT NULL,
  etag           TEXT NOT NULL DEFAULT '',
  last_modified  TEXT NOT NULL DEFAULT '',
  last_item_id   TEXT NOT NULL DEFAULT '',
  last_polled_ms INTEGER NOT NULL DEFAULT 0,
  last_ok_ms     INTEGER NOT NULL DEFAULT 0,
  failures       INTEGER NOT NULL DEFAULT 0,
  paused         INTEGER NOT NULL DEFAULT 0,
  UNIQUE(channel_id, url)
);
CREATE INDEX channel_feeds_due ON channel_feeds(paused, last_polled_ms);
```

The RSS and Atom feeds a channel follows, at most 10. *Written* by
`SET_CHANNEL_FEED` ([PROTOCOL.md](./PROTOCOL.md) §5.7c); by the loop's take of
the feeds due, which stamps `last_polled_ms`; and by each fetch's outcome: its
validators (`etag`, `last_modified`), the feed's `title`, the id of its newest
item (`last_item_id`, the point the next fetch posts from), `last_ok_ms`, and
`failures` in a row, ten of which set `paused`. *Read* by `LIST_CHANNEL_FEEDS`
and by the take, which passes over paused feeds and those in archived
channels. *Deleted* by `SET_CHANNEL_FEED` and with the channel.

## 3dg. Migration 0121 — who invited a person

```sql
ALTER TABLE users ADD COLUMN invited_by INTEGER;
```

The member whose invitation made this account: by the sign-up page
([AUTH.md](./AUTH.md) §8.10), or by an invitation bound to the person's address
at their first sign-in (§8.4) -- the newest such invitation's maker. `NULL`
for every other way in -- the first-run setup token, a join rule, SCIM, the
demo -- and for every account made before this. *Written* once, as the account
is made; *read* as it is announced, so the inviter is sent `INVITEE_JOINED`
([PROTOCOL.md](./PROTOCOL.md)).

## 3dh. Migration 0122 — a snippet edited

```sql
ALTER TABLE attachment_media ADD COLUMN edited_at_ms INTEGER NOT NULL DEFAULT 0;
```

When a snippet was last edited by its uploader (REQ-226), 0 for one never
edited. An edit puts a new upload on the message in the old one's place, so this
is on the new text's row. *Written* by `EDIT_SNIPPET`
([PROTOCOL.md](./PROTOCOL.md) §5.14e); *read* with the attachment, as
`edited_at_ms` on its entry, so clients show "(edited)".

## 3di. Migration 0123 — who else watches a summary

```sql
CREATE TABLE summary_watchers (
  id         INTEGER PRIMARY KEY,
  request_id INTEGER NOT NULL REFERENCES summary_requests(id) ON DELETE CASCADE,
  conn_id    INTEGER NOT NULL,
  req_id     INTEGER NOT NULL
);
CREATE INDEX idx_sum_watchers_request ON summary_watchers(request_id);
CREATE INDEX idx_sum_watchers_conn ON summary_watchers(conn_id);
```

The connections watching a request besides the one on it
(`summary_requests.conn_id`, §3ax, the last to ask): the same person asking for
the same span from another device joins the request already waiting, and all of
them are answered ([PROTOCOL.md](./PROTOCOL.md) §5.16m). When the one on the
request closes, detaches or cancels, the latest of these takes its place, so a
request with `conn_id` 0 is watched by nobody. *Written* as a span is asked for
again; *read* as the queue moves and as the summary is made; *deleted* with the
request, as each stops watching, and all at start.

## 3dj. Migration 0124 — starred and recent files (REQ-143)

```sql
ALTER TABLE file_folders ADD COLUMN kind INTEGER NOT NULL DEFAULT 0;
CREATE UNIQUE INDEX file_folders_reserved ON file_folders(user_id, kind) WHERE kind > 0;
```

`0` a folder of the person's own, `1` their **Starred**, `2` their **Recent**,
at most one of each. *Written* by `FILE_FOLDER_ITEM` when a file is first
starred or opened. In Recent `added_at_ms` is when the file was last opened,
and each opening drops the rows past the 20 newest. *Read* with the folders.

## 3dk. Migration 0125 — links as tabs, and tabs hidden (REQ-397)

```sql
ALTER TABLE channel_bookmarks ADD COLUMN as_tab INTEGER NOT NULL DEFAULT 0;
ALTER TABLE channels ADD COLUMN hidden_tabs INTEGER NOT NULL DEFAULT 0;
```

`as_tab` `1` shows a bookmark as a tab, at most five in a channel. *Written* by
`SET_BOOKMARK`; *read* with the bookmarks. `hidden_tabs` is a mask, `1` Files &
links and `2` Pins. *Written* by `UPDATE_CHANNEL` ops 12 to 15; *read* with the
channel, on `CHANNEL_INFO` and `CHANNEL_LIST` ([PROTOCOL.md](./PROTOCOL.md) §5.7b).

## 33dl. Migration 0126 — email (REQ-280, ARCH-126)

```sql
CREATE TABLE email_outbox (
  id INTEGER PRIMARY KEY, kind TEXT NOT NULL, message_id TEXT NOT NULL UNIQUE,
  user_id INTEGER REFERENCES users(id) ON DELETE CASCADE, recipient TEXT NOT NULL,
  fields TEXT NOT NULL, state INTEGER NOT NULL DEFAULT 0, attempts INTEGER NOT NULL DEFAULT 0,
  created_at_ms INTEGER NOT NULL, due_at_ms INTEGER NOT NULL, done_at_ms INTEGER NOT NULL DEFAULT 0
);
CREATE TABLE email_conversations (
  user_id INTEGER NOT NULL, channel_id INTEGER NOT NULL, mailed_at_ms INTEGER NOT NULL,
  message_id INTEGER NOT NULL, PRIMARY KEY (user_id, channel_id)
);
CREATE TABLE email_recipients (
  address TEXT PRIMARY KEY, asked_at_ms INTEGER NOT NULL DEFAULT 0,
  confirmed_at_ms INTEGER NOT NULL DEFAULT 0, stopped_at_ms INTEGER NOT NULL DEFAULT 0
);
CREATE TABLE user_devices (
  user_id INTEGER NOT NULL, label TEXT NOT NULL, last_seen_ms INTEGER NOT NULL,
  PRIMARY KEY (user_id, label)
);
ALTER TABLE users ADD COLUMN email_mentions INTEGER;
ALTER TABLE users ADD COLUMN email_delay_min INTEGER;
ALTER TABLE users ADD COLUMN email_digest INTEGER;
ALTER TABLE users ADD COLUMN email_digest_days INTEGER;
ALTER TABLE users ADD COLUMN email_digest_min INTEGER;
ALTER TABLE users ADD COLUMN email_digest_last_ms INTEGER NOT NULL DEFAULT 0;
ALTER TABLE users ADD COLUMN email_signin INTEGER;
```

- **`email_outbox`**: the messages owed ([EMAIL.md](./EMAIL.md) §4), each
  written in the transaction that owes it. `fields` is the kind's JSON members,
  never message text; `state` is 0 waiting, 1 sent, 2 refused, 3 given up after a
  day. *Read* by the outbox's worker; finished rows are *deleted* after a week by
  the maintenance pass.
- **`email_conversations`**: when a person was last mailed about a conversation,
  and the newest message counted, which holds the next mention email back.
- **`email_recipients`**: with the `smtp` provider, when an address was asked,
  agreed and stopped, 0 for never. *Written* by its first question, by the links'
  pages, and as a person saves their settings.
- **`user_devices`**: the devices an account signs in on, by what each calls
  itself, and when each last did. *Read* at a sign-in, for the new-device notice.
- **`users.email_*`**: a person's settings, NULL where they chose nothing and
  the workspace's default holds; `email_digest_days` is bits, bit 0 Sunday, and
  `email_digest_last_ms` is when their last digest was made, or due and empty.

## 33dm. Migration 0127 — email in (REQ-177, REQ-409, REQ-414)

```sql
CREATE TABLE mail_addresses (
  id INTEGER PRIMARY KEY, kind INTEGER NOT NULL, channel_id INTEGER, user_id INTEGER,
  nonce BLOB NOT NULL, token_hash BLOB NOT NULL UNIQUE, policy INTEGER NOT NULL DEFAULT 0,
  allow TEXT NOT NULL DEFAULT '', created_by INTEGER NOT NULL, created_at_ms INTEGER NOT NULL,
  retired_at_ms INTEGER NOT NULL DEFAULT 0
);
CREATE TABLE external_conversations (
  channel_id INTEGER PRIMARY KEY, address TEXT NOT NULL, started_by INTEGER NOT NULL,
  created_at_ms INTEGER NOT NULL
);
```

- **`mail_addresses`**: the addresses mail comes in at ([EMAIL.md](./EMAIL.md) §10.1).
  `kind` is 0 a channel's, 1 a person's, 2 the one a conversation outside is answered
  at; `policy` 0 anyone, 1 members, 2 the list in `allow`, 3 its own person.
  `retired_at_ms` is when it stops: 0 while it stands, a day ahead once renewed.
- **`external_conversations`**: the channels that are a conversation by email, and
  with whom.

Mail is posted by one account, `system:email`, with no sign-in and `disabled`; each
post carries the sender's name in `messages.author_name`.

## 33dn. Migration 0128 — the key exports are signed with (REQ-360)

```sql
CREATE TABLE IF NOT EXISTS ident.export_key (
  id INTEGER PRIMARY KEY CHECK (id = 1), key_pem TEXT NOT NULL, created_at_ms INTEGER NOT NULL
);
```

In the identity database (§3bc): one P-256 key, made the first time the daemon starts with
the table, that signs the workspace's exports and nothing else ([EXPORT.md](./EXPORT.md)
§2.1). A daemon that finds an identity without it, one restored from before, makes the table
and a key again; exports signed with the old one are still checked by its fingerprint.

## 33do. Migration 0129 — what an import brought (REQ-360)

```sql
CREATE TABLE imported (
  source TEXT NOT NULL, kind TEXT NOT NULL, source_id INTEGER NOT NULL, local_id INTEGER NOT NULL,
  PRIMARY KEY (source, kind, source_id)
) WITHOUT ROWID;
ALTER TABLE poll_options ADD COLUMN carried INTEGER NOT NULL DEFAULT 0;
```

- **`imported`** — each record a workspace import brought ([EXPORT.md](./EXPORT.md) §6):
  `source` is the fingerprint of the key the export is signed with, `kind` one of `user`,
  `field`, `group`, `channel`, `message`, `file` and `call`, `source_id` its id there and
  `local_id` its id here. A row stays when what it names is deleted, so importing again does
  not bring it back.
- **`poll_options.carried`** — votes an imported anonymous poll had, whose voters are not
  known. An option's count is this and its `poll_votes` rows together.

## 33dp. Migration 0130 — where a widget chat lands (REQ-418)

```sql
ALTER TABLE widget_sessions ADD COLUMN channel_id INTEGER NOT NULL DEFAULT 0;
ALTER TABLE widget_sessions ADD COLUMN email TEXT;
```

- **`widget_sessions.channel_id`** — the private channel the visitor's chat has to itself
  ([WEB-WIDGET.md](./WEB-WIDGET.md) §3), `0` for a chat that is a thread in the widget channel,
  as every one before this is. With it, `thread_root` (§3dc) is the chat's opening message, in
  no thread. *Written* as the channel is made, and again when that one was archived and the
  visitor writes on.
- **`widget_sessions.email`** — the address the visitor left to be answered at, or the one
  the site's token gave (§33dq); NULL until then. It goes with the row, which the maintenance
  pass deletes when the chat has been idle for `OPENCHIME_WIDGET_IDLE_DAYS`.

## 33dq. Migration 0131 — who a widget visitor is (REQ-419)

```sql
ALTER TABLE widget_sessions ADD COLUMN known INTEGER NOT NULL DEFAULT 0;
ALTER TABLE widget_sessions ADD COLUMN name TEXT;
```

- **`widget_sessions.known`** — who the visitor is ([WEB-WIDGET.md](./WEB-WIDGET.md) §3c): `0`
  nobody said; `1` a name it gave that nobody vouched for, which its `users.display_name`
  shows with "(unverified)" after it; `2` one the operator's webhook vouched for, shown as
  given; `3` the site's token said, its `users.subject` then `visitor:` and 32 hex digits of
  SHA-256 over the token's issuer, a newline and its subject, the same for the same person
  each time. A visitor at `3` is kept when its chat ends idle; its `thread_root` and
  `channel_id` go back to `0`.
- **`widget_sessions.name`** — the name the visitor gave, as it gave it, NULL until then.

## 33dr. Migration 0132 — the Pulse API's group switch, repeated posts and uploads (REQ-350–354)

```sql
ALTER TABLE user_groups ADD COLUMN disabled_at_ms INTEGER;
ALTER TABLE sent_messages ADD COLUMN request_digest BLOB;
CREATE TABLE api_uploads (
  attachment_id INTEGER PRIMARY KEY REFERENCES attachments(id),
  ticket_hash   BLOB NOT NULL UNIQUE,
  token_id      INTEGER NOT NULL,
  expires_at_ms INTEGER NOT NULL
);
```

- **`user_groups.disabled_at_ms`** — when `usergroups.disable` turned the group off
  ([API.md](./API.md) §8.4), NULL while it is on. A disabled group keeps its members, is
  left out of the groups the clients list, and a mention of its handle reaches nobody;
  `usergroups.enable` sets it back to NULL.
- **`sent_messages.request_digest`** — for a post made through the API under an
  `Idempotency-Key` ([API.md](./API.md) §7), the SHA-256 of what was asked (its thread and
  its text), so the same key with another request is refused as `idempotency_conflict`
  rather than answered with the first message. NULL for every other send.
- **`api_uploads`** — an upload an agent may still send ([API.md](./API.md) §9): its pending
  `attachments` row, made by `files.getUploadURLExternal` with #general as its channel until it
  is shared; the SHA-256 of the address's ticket, never the ticket; the token that asked, which
  must still exist when the bytes come; and when the address expires, ten minutes on. The row
  is deleted when the address is used, whether or not it was still good, so an address works
  once. An unshared upload that `files.delete` lets go has its `created_at_ms` set to 0, so the
  orphan sweep takes it at its next pass.

## 33ds. Migration 0133 — apps (REQ-172, REQ-173, REQ-376–381)

```sql
CREATE TABLE app_installs (
  id                INTEGER PRIMARY KEY,
  app_key           TEXT NOT NULL,
  bot_user_id       INTEGER NOT NULL REFERENCES users(id),
  type              TEXT NOT NULL CHECK (type IN ('external','in-workspace')),
  name              TEXT NOT NULL,
  version           TEXT NOT NULL,
  manifest          TEXT NOT NULL,
  scopes            TEXT NOT NULL DEFAULT '',
  package_digest    BLOB NOT NULL,
  signer            TEXT NOT NULL,
  icon              BLOB,
  signing_secret    BLOB NOT NULL,
  installed_by      INTEGER NOT NULL,
  installed_via     TEXT NOT NULL CHECK (installed_via IN ('upload','oauth')),
  installed_at_ms   INTEGER NOT NULL,
  updated_at_ms     INTEGER NOT NULL,
  uninstalled_at_ms INTEGER NOT NULL DEFAULT 0,
  runtime_enabled   INTEGER NOT NULL DEFAULT 1,
  quarantined_at_ms INTEGER NOT NULL DEFAULT 0,
  refresh_hash      BLOB,
  hook_hash         BLOB,
  events            TEXT NOT NULL DEFAULT '',
  delivery          TEXT NOT NULL DEFAULT 'http' CHECK (delivery IN ('http','socket')),
  events_url        TEXT NOT NULL DEFAULT '',
  commands_url      TEXT NOT NULL DEFAULT '',
  interactivity_url TEXT NOT NULL DEFAULT ''
);
CREATE UNIQUE INDEX app_installs_live ON app_installs(app_key) WHERE uninstalled_at_ms=0;
CREATE INDEX app_installs_bot ON app_installs(bot_user_id);
CREATE TABLE app_files (
  install_id INTEGER NOT NULL REFERENCES app_installs(id),
  name       TEXT NOT NULL,
  data       BLOB NOT NULL,
  PRIMARY KEY (install_id, name)
);
CREATE TABLE app_deliveries (
  id          INTEGER PRIMARY KEY,
  install_id  INTEGER NOT NULL REFERENCES app_installs(id),
  event_id    TEXT NOT NULL,
  payload     TEXT NOT NULL,
  attempts    INTEGER NOT NULL DEFAULT 0,
  next_at_ms  INTEGER NOT NULL,
  last_reason TEXT NOT NULL DEFAULT ''
);
CREATE INDEX app_deliveries_due ON app_deliveries(next_at_ms);
CREATE INDEX app_deliveries_install ON app_deliveries(install_id);
CREATE TABLE app_commands (
  install_id  INTEGER NOT NULL REFERENCES app_installs(id),
  kind        TEXT NOT NULL CHECK (kind IN ('command','global','message')),
  name        TEXT NOT NULL,
  callback_id TEXT NOT NULL DEFAULT '',
  description TEXT NOT NULL DEFAULT '',
  usage_hint  TEXT NOT NULL DEFAULT '',
  channel     INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX app_commands_name ON app_commands(name);
CREATE INDEX app_commands_install ON app_commands(install_id);
CREATE TABLE app_responses (
  id          INTEGER PRIMARY KEY,
  install_id  INTEGER NOT NULL REFERENCES app_installs(id),
  token_hash  BLOB NOT NULL UNIQUE,
  user_id     INTEGER NOT NULL,
  channel_id  INTEGER NOT NULL,
  thread_root INTEGER NOT NULL DEFAULT 0,
  message_id  INTEGER NOT NULL DEFAULT 0,
  uses_left   INTEGER NOT NULL,
  expires_at_ms INTEGER NOT NULL
);
CREATE INDEX app_responses_install ON app_responses(install_id);
CREATE TABLE app_views (
  id            INTEGER PRIMARY KEY,
  install_id    INTEGER NOT NULL REFERENCES app_installs(id),
  user_id       INTEGER NOT NULL,
  type          TEXT NOT NULL CHECK (type IN ('modal','home')),
  root_id       INTEGER NOT NULL DEFAULT 0,
  previous_id   INTEGER NOT NULL DEFAULT 0,
  view          TEXT NOT NULL,
  hash          TEXT NOT NULL,
  external_id   TEXT,
  updated_at_ms INTEGER NOT NULL
);
CREATE UNIQUE INDEX app_views_home ON app_views(install_id, user_id) WHERE type='home';
CREATE UNIQUE INDEX app_views_external ON app_views(install_id, external_id) WHERE external_id IS NOT NULL;
CREATE INDEX app_views_user ON app_views(user_id);
CREATE TABLE message_blocks (
  message_id INTEGER PRIMARY KEY REFERENCES messages(id),
  blocks     TEXT NOT NULL
);
CREATE TABLE app_pending (
  id             INTEGER PRIMARY KEY,
  app_key        TEXT NOT NULL UNIQUE,
  version        TEXT NOT NULL,
  package        BLOB NOT NULL,
  digest         BLOB NOT NULL,
  signer         TEXT NOT NULL,
  uploaded_by    INTEGER NOT NULL,
  uploaded_at_ms INTEGER NOT NULL
);
CREATE TABLE app_kv (
  install_id INTEGER NOT NULL REFERENCES app_installs(id),
  key        TEXT NOT NULL,
  value      TEXT NOT NULL,
  PRIMARY KEY (install_id, key)
) WITHOUT ROWID;
CREATE TABLE app_data (
  install_id    INTEGER NOT NULL REFERENCES app_installs(id),
  name          TEXT NOT NULL,
  data          BLOB NOT NULL,
  updated_at_ms INTEGER NOT NULL,
  PRIMARY KEY (install_id, name)
);
CREATE TABLE app_secrets (
  install_id INTEGER NOT NULL REFERENCES app_installs(id),
  name       TEXT NOT NULL,
  sealed     BLOB NOT NULL,
  set_by     INTEGER NOT NULL,
  set_at_ms  INTEGER NOT NULL,
  PRIMARY KEY (install_id, name)
);
CREATE TABLE app_schedules (
  install_id  INTEGER NOT NULL REFERENCES app_installs(id),
  name        TEXT NOT NULL,
  last_run_ms INTEGER NOT NULL,
  PRIMARY KEY (install_id, name)
);
CREATE TABLE app_links (
  install_id      INTEGER NOT NULL REFERENCES app_installs(id),
  user_id         INTEGER NOT NULL REFERENCES users(id),
  provider        TEXT NOT NULL,
  sealed          BLOB NOT NULL,
  connected_at_ms INTEGER NOT NULL,
  PRIMARY KEY (install_id, user_id, provider)
);
CREATE TABLE app_link_states (
  hash          BLOB PRIMARY KEY,
  install_id    INTEGER NOT NULL REFERENCES app_installs(id),
  user_id       INTEGER NOT NULL,
  provider      TEXT NOT NULL,
  expires_at_ms INTEGER NOT NULL
);
ALTER TABLE principal_tokens ADD COLUMN purpose TEXT NOT NULL DEFAULT 'api'
  CHECK (purpose IN ('api','bot','app'));
ALTER TABLE principal_tokens ADD COLUMN expires_at_ms INTEGER NOT NULL DEFAULT 0;
```

What each holds is [APPS.md](./APPS.md)'s; in short:

- **`app_installs`** — one row an install, live while `uninstalled_at_ms` is 0
  (one live install an app key). Its bot (`users.kind` `bot`), the manifest as
  approved, the scopes granted, the package's digest and signer, its signing
  secret, how it was installed, its runtime switch and quarantine, an OAuth
  install's refresh token's hash, an in-workspace app's inbound webhook
  token's hash, and where and how its events go.
- **`app_files`** — the package's files, for an in-workspace app's runtime to
  load.
- **`app_pending`** — an upload waiting for approval, the package whole.
- **`app_deliveries`** — events on their way to an app, as `webhook_deliveries`
  holds a webhook's ([WEBHOOKS.md](./WEBHOOKS.md)): retried until done, then
  deleted.
- **`app_commands`** — each install's slash commands and shortcuts, `channel` 1
  for a channel-scoped command.
- **`app_responses`** — a `response_url`: its token's SHA-256, where it posts,
  its uses left (five) and its end (30 minutes).
- **`app_views`** — modals, stacked through `root_id` and `previous_id`, and
  one Home view an install and person; `hash` for `views.update`. A modal is
  deleted when it closes, or after 24 hours.
- **`message_blocks`** — a message's Block Kit JSON.
- **`app_kv`**, **`app_data`** — an in-workspace app's store and files.
- **`app_secrets`** — its secrets, sealed with AES-GCM under the factor key,
  bound to `app-secret:<install>:<name>`.
- **`app_schedules`** — when each schedule last ran.
- **`app_links`**, **`app_link_states`** — a person's connected accounts,
  their tokens sealed; and a connection on its way, by its state's SHA-256,
  for ten minutes.
- **`principal_tokens.purpose`** — `api` (an agent's), `bot` or `app` (an
  app-level token); **`expires_at_ms`** — a rotating bot token's end, 0 for
  none.

The identity database gains **`app_key`** (the workspace's app-signing key) and
**`app_delegate_key`** (the delegate keys, with when each was added).

## 33dt. Migration 0134 — an external app's OAuth client secret (REQ-172)

```sql
ALTER TABLE app_pending ADD COLUMN client_secret_hash BLOB;
ALTER TABLE app_installs ADD COLUMN client_secret_hash BLOB;
```

- **`client_secret_hash`** — the SHA-256 of an external app's OAuth client
  secret ([APPS.md](./APPS.md) §9.2), NULL for none. Minted at the app's first
  upload, carried from `app_pending` to its install on approval and kept
  across updates; replaced whole when an owner or admin makes a new one. The
  secret itself is shown once and never kept.

## 33du. Migration 0135 — when a delivery was first tried

```sql
ALTER TABLE webhook_deliveries ADD COLUMN first_at_ms INTEGER NOT NULL DEFAULT 0;
ALTER TABLE app_deliveries ADD COLUMN first_at_ms INTEGER NOT NULL DEFAULT 0;
```

- **`first_at_ms`** — when the delivery was first tried, written at its first
  failure (0 before). Retries follow Slack's schedule and stop 24 hours after
  it ([WEBHOOKS.md](./WEBHOOKS.md) §5).

## 33dv. Migration 0136 — the icon an app posted a message under

```sql
ALTER TABLE messages ADD COLUMN author_icon TEXT;
```

- **`author_icon`** — the icon a bot holding `chat:write.customize` posted the
  message under ([APPS.md](./APPS.md) §7.3): an emoji's `:name:` or an https
  address, at most 500 bytes; NULL for none. The name it posted under is
  `author_name`, as a webhook's label is (migration 0011). Read back with the
  message, carried to clients as `author_icon` ([PROTOCOL.md](./PROTOCOL.md) §5.3), and
  exported as `posted_icon`.

## 33dw. Migration 0137 — an app acting as a person

```sql
CREATE TABLE app_user_tokens (
  id              INTEGER PRIMARY KEY,
  install_id      INTEGER NOT NULL REFERENCES app_installs(id),
  user_id         INTEGER NOT NULL REFERENCES users(id),
  token_hash      BLOB NOT NULL,
  refresh_hash    BLOB,
  scopes          TEXT NOT NULL DEFAULT '',
  created_at_ms   INTEGER NOT NULL,
  expires_at_ms   INTEGER NOT NULL DEFAULT 0,
  last_used_at_ms INTEGER NOT NULL DEFAULT 0,
  last_used_from  TEXT NOT NULL DEFAULT '',
  UNIQUE (install_id, user_id)
);
CREATE UNIQUE INDEX app_user_tokens_hash ON app_user_tokens(token_hash);
CREATE UNIQUE INDEX app_user_tokens_refresh ON app_user_tokens(refresh_hash) WHERE refresh_hash IS NOT NULL;
CREATE INDEX app_user_tokens_user ON app_user_tokens(user_id);
ALTER TABLE oauth_approvals ADD COLUMN user_scope TEXT NOT NULL DEFAULT '';
ALTER TABLE oauth_approvals ADD COLUMN user_only INTEGER NOT NULL DEFAULT 0;
```

- **`app_user_tokens`** — an app's user token for a person
  ([APPS.md](./APPS.md) §4): one per person per install, replaced whole when
  they approve it again. `token_hash` is the SHA-256 of the whole `ocpu_`
  token and `refresh_hash` of its `ocar_` refresh token when the app rotates
  its tokens (then `expires_at_ms` is its end; 0 for none). `scopes` are those
  the person granted, space-separated. `last_used_at_ms` and `last_used_from`
  are written at most once a minute. A row goes when the person or the app
  revokes it, when the app is uninstalled and when the person is deactivated,
  each audited `app.user_token.revoke`.
- **`oauth_approvals.user_scope`** — what an app's authorize request asked of
  the person approving, space-separated; `user_only` 1 when it asked only
  that, of an installed app, so any member approves it for themself and
  nothing is installed.
