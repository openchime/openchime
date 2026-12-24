/*
 * OpenChime schema migrations (ARCH-27).
 *
 * Sequential migrations are embedded in the daemon binary as an ordered array,
 * applied automatically against a `schema_version` table on startup — each in
 * its own transaction — before the daemon serves traffic. No separate
 * migration tool or manual operator step. See docs/details/SCHEMA.md for the schema
 * itself.
 */

#ifndef OCD_MIGRATE_H
#define OCD_MIGRATE_H

#include <sqlite3.h>

typedef struct {
    int         version; /* strictly increasing, starting at 1 */
    const char *sql;     /* one or more statements defining this step */
} ocd_migration;

/* The daemon's embedded, ascending migration set. */
extern const ocd_migration ocd_migrations[];
extern const int ocd_migrations_count;

/* Highest applied migration version, or 0 if the database has none. */
int ocd_schema_version(sqlite3 *db);

/* Register the SQL functions the daemon's queries and the schema call, on `db`:
 * oc_unspoiled(body), the body with what its spoilers hide removed, which the
 * full-text index's triggers index (SCHEMA.md §3d); oc_excerpt(text, bytes) and
 * oc_has_spoiler(text), which every excerpt is built with (MARKDOWN.md §1d).
 * Every connection that writes `messages` or reads an excerpt needs them, or it
 * fails with "no such function"; the daemon registers them on each of its
 * connections, a test on its own, and ocd_migrate on the connection it is given. */
void ocd_migrate_functions(sqlite3 *db);

/* Apply every migration in `set` (ascending `version`, `n` entries) whose
 * version exceeds the current schema version, each inside its own transaction.
 * Returns SQLITE_OK on success. On failure returns the SQLite error code, sets
 * *errmsg (caller frees with sqlite3_free) if non-NULL, and leaves the database
 * at the last successfully-applied version — the partially-applied migration is
 * rolled back, so a restart resumes cleanly from that point. Attaches an
 * in-memory `ident` (ocd_migrate_attach_identity) if none is attached yet, and
 * registers ocd_migrate_functions. */
int ocd_migrate(sqlite3 *db, const ocd_migration *set, int n, char **errmsg);

/* A migration that rebuilds a table -- makes it anew, copies it, drops the old
 * one and renames the new -- begins with this and the table's name on its
 * line: foreign keys are off while it runs, and every reference to that table
 * is checked before it commits. */
#define OCD_MIGRATE_REBUILD "-- rebuilds "

/* Returned by ocd_migrate_default for a database whose schema version is above
 * the newest migration this daemon has: written by a newer daemon, so refused
 * rather than run on. Not an SQLite result code. */
#define OCD_MIGRATE_TOO_NEW 1000

/* Attach the box's identity database (`path`, ARCH-66b) as schema `ident`.
 * NULL or "" attaches one in memory, for a database with no identity file of
 * its own (the tests). */
int ocd_migrate_attach_identity(sqlite3 *db, const char *path, char **errmsg);

/* The export key's table, in the identity (migration 0128, exportkey.h). */
#define OCD_EXPORT_KEY_TABLE \
    "CREATE TABLE IF NOT EXISTS ident.export_key (" \
    "  id            INTEGER PRIMARY KEY CHECK (id = 1)," \
    "  key_pem       TEXT NOT NULL," \
    "  created_at_ms INTEGER NOT NULL" \
    ");"

/* Apply the daemon's embedded ocd_migrations, after refusing a database newer
 * than them (OCD_MIGRATE_TOO_NEW). */
int ocd_migrate_default(sqlite3 *db, char **errmsg);

#endif /* OCD_MIGRATE_H */
