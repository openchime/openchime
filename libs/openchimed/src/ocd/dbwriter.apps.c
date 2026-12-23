/* The writer's part for apps (docs/details/APPS.md): delegate keys, and, with
 * the migration, installs, bots and their tokens. */

#include "ocd/apppkg.h"
#include "ocd/dbwriter.h"
#include "ocd/dbwriter.priv.h"

#include "ocd/auth.h"
#include "ocd/jwt.h"
#include "ocd/mcp.h"
#include "ocd/oauth.h"
#include "ocd/config.h"
#include "ocw/protocol.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failf(char *err, size_t cap, const char *fmt, ...) {
    if (err && cap) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, cap, fmt, ap);
        va_end(ap);
    }
    return -1;
}

int ocd_dbw_app_delegate_add(sqlite3 *db, uint64_t actor, const char *key, uint64_t now_ms, char *err, size_t errcap) {
    char pem[OCD_EXPORTKEY_PEM], fp[OCD_EXPORTKEY_FP], detail[96];
    if (!key || ocd_apppkg_key_pem(key, pem) != 0 || ocd_exportkey_fingerprint(pem, fp) != 0)
        return failf(err, errcap, "that is not a P-256 public key, in base64 or PEM");
    if (ocd_apppkg_tables(db) != 0) return failf(err, errcap, "the identity cannot be written");
    sqlite3_stmt *st = NULL;
    int rc = -1;
    if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO ident.app_delegate_key(fingerprint, public_pem, added_by, added_at_ms) "
                               "VALUES (?1,?2,?3,?4);", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, fp, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, pem, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)actor);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)now_ms);
        if (sqlite3_step(st) == SQLITE_DONE) rc = sqlite3_changes(db) ? 0 : 1;
    }
    sqlite3_finalize(st);
    if (rc < 0) return failf(err, errcap, "the identity cannot be written");
    if (rc == 0) {
        snprintf(detail, sizeof detail, "fingerprint=%s trusted_from=next_start", fp);
        ocd_dbw_audit_actor(db, OCD_AUDIT_SECURITY, "app.delegate_key.add", actor, 0, NULL, 1, detail);
    }
    return rc;
}

int ocd_dbw_app_delegate_remove(sqlite3 *db, uint64_t actor, const char *fp) {
    sqlite3_stmt *st = NULL;
    int gone = 0;
    if (ocd_apppkg_tables(db) == 0 &&
        sqlite3_prepare_v2(db, "DELETE FROM ident.app_delegate_key WHERE fingerprint=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, fp, -1, SQLITE_STATIC);
        gone = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) > 0;
    }
    sqlite3_finalize(st);
    if (!gone) return -1;
    char detail[96];
    snprintf(detail, sizeof detail, "fingerprint=%s untrusted_from=next_start", fp);
    ocd_dbw_audit_actor(db, OCD_AUDIT_SECURITY, "app.delegate_key.remove", actor, 0, NULL, 1, detail);
    return 0;
}

int ocd_dbw_app_delegate_list(sqlite3 *db, ocd_apppkg_delegate *out, int cap) {
    sqlite3_stmt *st = NULL;
    int n = 0;
    if (ocd_apppkg_tables(db) != 0 ||
        sqlite3_prepare_v2(db, "SELECT fingerprint, added_at_ms FROM ident.app_delegate_key ORDER BY added_at_ms, fingerprint;",
                           -1, &st, NULL) != SQLITE_OK)
        return 0;
    while (n < cap && sqlite3_step(st) == SQLITE_ROW) {
        snprintf(out[n].fingerprint, sizeof out[n].fingerprint, "%s", (const char *)sqlite3_column_text(st, 0));
        out[n].added_ms = (uint64_t)sqlite3_column_int64(st, 1);
        out[n].trusted = ocd_apppkg_trusted_fp(out[n].fingerprint);
        n++;
    }
    sqlite3_finalize(st);
    return n;
}

/* ---- Installs ---------------------------------------------------------- */

static ocd_dbres *app_res(const ocd_job *j, int type) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->conn_id = j->conn_id;
    r->type = type;
    return r;
}

/* A refusal, with what to tell the owner or admin. */
static ocd_dbres *app_refuse(const ocd_job *j, uint16_t code, const char *why) {
    ocd_dbres *r = app_res(j, OCD_RES_APP_ERR);
    if (!r) return NULL;
    r->err_code = code;
    r->app_err = strdup(why ? why : "");
    return r;
}

ocd_dbres *ocd_dbw_app_refuse_res(const ocd_job *j, uint16_t code, const char *why) { return app_refuse(j, code, why); }

static char *col_dup(sqlite3_stmt *st, int i) {
    const char *t = (const char *)sqlite3_column_text(st, i);
    return strdup(t ? t : "");
}

/* A version's parts, for "later than". 0, or -1 when it is not MAJOR.MINOR.PATCH. */
static int version_parts(const char *v, unsigned long out[3]) {
    char *e = NULL;
    for (int k = 0; k < 3; k++) {
        out[k] = strtoul(v, &e, 10);
        if (e == v || (k < 2 && *e != '.') || (k == 2 && *e)) return -1;
        v = e + 1;
    }
    return 0;
}

static int version_later(const char *a, const char *b) {
    unsigned long x[3], y[3];
    if (version_parts(a, x) || version_parts(b, y)) return 0;
    for (int k = 0; k < 3; k++) if (x[k] != y[k]) return x[k] > y[k];
    return 0;
}

/* The live install of `app_key`: its id, bot and version (heap); 0 when none. */
static uint64_t live_install(sqlite3 *db, const char *app_key, uint64_t *bot, char **version) {
    sqlite3_stmt *st = NULL;
    uint64_t id = 0;
    if (sqlite3_prepare_v2(db, "SELECT id, bot_user_id, version FROM app_installs WHERE app_key=?1 AND uninstalled_at_ms=0;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, app_key, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) {
            id = (uint64_t)sqlite3_column_int64(st, 0);
            if (bot) *bot = (uint64_t)sqlite3_column_int64(st, 1);
            if (version) *version = col_dup(st, 2);
        }
    }
    sqlite3_finalize(st);
    return id;
}

/* Every live install and every upload waiting, into `r` as OCD_RES_APPS:
 * the uploads first, newest first, then the installs by name. */
static void app_rows(sqlite3 *db, ocd_dbres *r) {
    r->type = OCD_RES_APPS;
    static const char *const Q[2] = {
        "SELECT p.id, 1, i.id IS NOT NULL, 0, p.app_key, '', p.version, '', p.signer, COALESCE(i.version,''), "
        "       COALESCE(i.bot_user_id,0), p.uploaded_by, p.uploaded_at_ms, 0, p.package, 0 "
        "FROM app_pending p LEFT JOIN app_installs i ON i.app_key=p.app_key AND i.uninstalled_at_ms=0 "
        "ORDER BY p.uploaded_at_ms DESC, p.id DESC;",
        "SELECT id, 0, 0, runtime_enabled, app_key, name, version, manifest, signer, '', bot_user_id, installed_by, "
        "       installed_at_ms, quarantined_at_ms, NULL, hook_hash IS NOT NULL "
        "FROM app_installs WHERE uninstalled_at_ms=0 ORDER BY name COLLATE NOCASE, id;" };
    for (int q = 0; q < 2; q++) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, Q[q], -1, &st, NULL) != SQLITE_OK) { sqlite3_finalize(st); continue; }
        while (sqlite3_step(st) == SQLITE_ROW) {
            ocd_app_row *g = realloc(r->apps, (r->n_apps + 1) * sizeof *g);
            if (!g) break;
            r->apps = g;
            ocd_app_row *a = &r->apps[r->n_apps++];
            memset(a, 0, sizeof *a);
            a->id = (uint64_t)sqlite3_column_int64(st, 0);
            a->pending = (uint8_t)sqlite3_column_int(st, 1);
            a->update = (uint8_t)sqlite3_column_int(st, 2);
            a->runtime_on = (uint8_t)sqlite3_column_int(st, 3);
            a->app_key = col_dup(st, 4);
            a->name = col_dup(st, 5);
            a->version = col_dup(st, 6);
            a->manifest = col_dup(st, 7);
            a->signer = col_dup(st, 8);
            a->installed_version = col_dup(st, 9);
            a->bot_user_id = (uint64_t)sqlite3_column_int64(st, 10);
            a->by = (uint64_t)sqlite3_column_int64(st, 11);
            a->at_ms = (uint64_t)sqlite3_column_int64(st, 12);
            a->quarantined_at_ms = (uint64_t)sqlite3_column_int64(st, 13);
            if (!a->pending) {
                a->secrets_set = ocd_dbw_app_secrets_set(db, a->id);
                a->hook_set = (uint8_t)sqlite3_column_int(st, 15);
            }
            if (a->pending) {   /* an upload's name and manifest are its package's */
                ocd_apppkg p;
                if (ocd_apppkg_read_mem(sqlite3_column_blob(st, 14), (size_t)sqlite3_column_bytes(st, 14), &p, NULL, 0) == 0) {
                    const ocd_apppkg_file *mf = ocd_apppkg_find(&p, OCD_APPPKG_MANIFEST);
                    free(a->name); free(a->manifest);
                    a->name = strdup(p.m.name);
                    a->manifest = mf ? strndup((const char *)mf->data, mf->len) : strdup("");
                    ocd_apppkg_free(&p);
                }
            }
        }
        sqlite3_finalize(st);
    }
}

/* Mint a token for `bot` of `purpose` ("bot" or "app") with `scopes`: the
 * token's text, shown once (heap), or NULL. */
static char *mint(sqlite3 *db, uint64_t bot, uint64_t actor, const char *purpose, const char *name, const char *scopes,
                  uint64_t expires_ms) {
    uint8_t token[OCW_SESSION_TOKEN_LEN], hash[OCD_SHA256_LEN];
    if (ocd_rand_bytes(token, sizeof token) != 0 || ocd_sha256(token, sizeof token, hash) != 0) return NULL;
    sqlite3_stmt *st = NULL;
    int rc = SQLITE_ERROR;
    if (sqlite3_prepare_v2(db, "INSERT INTO principal_tokens(token_hash, user_id, name, scopes, created_by, created_at_ms, purpose,"
                               " expires_at_ms) VALUES(?1,?2,?3,?4,?5,?6,?7,?8);", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_blob (st, 1, hash, sizeof hash, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)bot);
        sqlite3_bind_text (st, 3, name, -1, SQLITE_STATIC);
        sqlite3_bind_text (st, 4, scopes, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 5, (sqlite3_int64)actor);
        sqlite3_bind_int64(st, 6, (sqlite3_int64)dbw_now_ms());
        sqlite3_bind_text (st, 7, purpose, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 8, (sqlite3_int64)expires_ms);
        rc = sqlite3_step(st);
    }
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) return NULL;
    char *out = malloc(sizeof OCW_PRINCIPAL_TOKEN_PREFIX + 2 * OCW_SESSION_TOKEN_LEN);
    if (!out) return NULL;
    memcpy(out, OCW_PRINCIPAL_TOKEN_PREFIX, sizeof OCW_PRINCIPAL_TOKEN_PREFIX - 1);
    size_t n = ocd_base64url_encode(token, sizeof token, out + sizeof OCW_PRINCIPAL_TOKEN_PREFIX - 1);
    out[sizeof OCW_PRINCIPAL_TOKEN_PREFIX - 1 + n] = '\0';
    return out;
}

static void exec1(sqlite3 *db, const char *sql, uint64_t a) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)a);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
}

/* What install `install` hears, from its manifest: its events, and how and
 * where they reach it (APPS.md §5); its commands and shortcuts (§6). 0, or -1. */
static int keep_hearing(sqlite3 *db, uint64_t install, const ocw_manifest *m) {
    char events[OCW_APP_MAX_EVENTS * 32] = "";
    size_t at = 0;
    for (int i = 0; i < m->n_events && at < sizeof events; i++)
        at += (size_t)snprintf(events + at, sizeof events - at, "%s%s", i ? " " : "", m->events[i]);
    sqlite3_stmt *st = NULL;
    int ok = sqlite3_prepare_v2(db, "UPDATE app_installs SET events=?2, delivery=?3, events_url=?4, commands_url=?5,"
                                    " interactivity_url=?6 WHERE id=?1;", -1, &st, NULL) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)install);
        sqlite3_bind_text (st, 2, events, -1, SQLITE_STATIC);
        sqlite3_bind_text (st, 3, m->delivery == OCW_DELIVERY_SOCKET ? "socket" : "http", -1, SQLITE_STATIC);
        sqlite3_bind_text (st, 4, m->url_events ? m->url_events : "", -1, SQLITE_STATIC);
        sqlite3_bind_text (st, 5, m->url_commands ? m->url_commands : "", -1, SQLITE_STATIC);
        sqlite3_bind_text (st, 6, m->url_interactivity ? m->url_interactivity : "", -1, SQLITE_STATIC);
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st);
    exec1(db, "DELETE FROM app_commands WHERE install_id=?1;", install);
    for (int i = 0; ok && i < m->n_commands + m->n_shortcuts; i++) {
        st = NULL;
        ok = sqlite3_prepare_v2(db, "INSERT INTO app_commands(install_id, kind, name, callback_id, description, usage_hint, channel)"
                                    " VALUES(?1,?2,?3,?4,?5,?6,?7);", -1, &st, NULL) == SQLITE_OK;
        if (ok) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)install);
            if (i < m->n_commands) {
                const ocw_app_command *c = &m->commands[i];
                sqlite3_bind_text(st, 2, "command", -1, SQLITE_STATIC);
                sqlite3_bind_text(st, 3, c->name, -1, SQLITE_STATIC);
                sqlite3_bind_text(st, 4, "", -1, SQLITE_STATIC);
                sqlite3_bind_text(st, 5, c->description ? c->description : "", -1, SQLITE_STATIC);
                sqlite3_bind_text(st, 6, c->usage_hint ? c->usage_hint : "", -1, SQLITE_STATIC);
                sqlite3_bind_int (st, 7, c->channel ? 1 : 0);
            } else {
                const ocw_app_shortcut *s = &m->shortcuts[i - m->n_commands];
                sqlite3_bind_text(st, 2, s->message ? "message" : "global", -1, SQLITE_STATIC);
                sqlite3_bind_text(st, 3, s->name, -1, SQLITE_STATIC);
                sqlite3_bind_text(st, 4, s->callback_id, -1, SQLITE_STATIC);
                sqlite3_bind_text(st, 5, s->description ? s->description : "", -1, SQLITE_STATIC);
                sqlite3_bind_text(st, 6, "", -1, SQLITE_STATIC);
                sqlite3_bind_int (st, 7, 0);
            }
            ok = sqlite3_step(st) == SQLITE_DONE;
        }
        sqlite3_finalize(st);
    }
    return ok ? 0 : -1;
}

/* The package's files, kept for the install to run from. */
static int keep_files(sqlite3 *db, uint64_t install, const ocd_apppkg *p) {
    exec1(db, "DELETE FROM app_files WHERE install_id=?1;", install);
    for (int i = 0; i < p->n_files; i++) {
        sqlite3_stmt *st = NULL;
        int ok = sqlite3_prepare_v2(db, "INSERT INTO app_files(install_id, name, data) VALUES(?1,?2,?3);", -1, &st, NULL) == SQLITE_OK;
        if (ok) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)install);
            sqlite3_bind_text(st, 2, p->files[i].name, -1, SQLITE_STATIC);
            sqlite3_bind_blob(st, 3, p->files[i].data, (int)p->files[i].len, SQLITE_STATIC);
            ok = sqlite3_step(st) == SQLITE_DONE;
        }
        sqlite3_finalize(st);
        if (!ok) return -1;
    }
    return 0;
}

/* --- An external app's OAuth client secret (docs/details/APPS.md §9.2) ------
 *
 * Per app key: minted at the app's first upload, its SHA-256 kept with the
 * upload and carried to the install on approval, kept across updates, and
 * made anew by an owner or admin. The secret itself is shown once. */

/* A new secret: 32 random bytes as hex into `hex`, its hash into `h`. 0, or -1. */
static int client_secret_new(char hex[65], uint8_t h[32]) {
    uint8_t raw[32];
    if (ocd_rand_bytes(raw, sizeof raw) != 0) return -1;
    for (int k = 0; k < 32; k++) snprintf(hex + 2 * k, 3, "%02x", raw[k]);
    memset(raw, 0, sizeof raw);
    return ocd_oauth_hash(hex, 64, h);
}

/* Whether `app_key` already has a client secret, waiting or installed. */
static int client_secret_held(sqlite3 *db, const char *app_key) {
    sqlite3_stmt *st = NULL;
    int held = 0;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM app_pending WHERE app_key=?1 AND client_secret_hash IS NOT NULL"
                               " UNION ALL SELECT 1 FROM app_installs WHERE app_key=?1 AND uninstalled_at_ms=0"
                               " AND client_secret_hash IS NOT NULL;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, app_key, -1, SQLITE_STATIC);
        held = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    return held;
}

/* Whether `secret` is `app_key`'s client secret: its live install's, or,
 * before one, its waiting upload's. Compared in constant time. */
int ocd_dbw_app_client_secret_ok(sqlite3 *db, const char *app_key, const char *secret) {
    if (!app_key || !secret || !secret[0]) return 0;
    uint8_t h[32];
    if (ocd_oauth_hash(secret, strlen(secret), h) != 0) return 0;
    sqlite3_stmt *st = NULL;
    int ok = 0;
    if (sqlite3_prepare_v2(db, "SELECT client_secret_hash FROM app_installs WHERE app_key=?1 AND uninstalled_at_ms=0"
                               " AND client_secret_hash IS NOT NULL UNION ALL SELECT client_secret_hash FROM app_pending"
                               " WHERE app_key=?1 AND client_secret_hash IS NOT NULL LIMIT 1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, app_key, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_bytes(st, 0) == 32)
            ok = ocd_ct_eq(sqlite3_column_blob(st, 0), h, 32);
    }
    sqlite3_finalize(st);
    return ok;
}

/* Whether `app_key` has a client secret at all (its install's or upload's). */
int ocd_dbw_app_has_client_secret(sqlite3 *db, const char *app_key) { return app_key && client_secret_held(db, app_key); }

static ocd_dbres *app_upload(sqlite3 *db, const ocd_job *j) {
    ocd_apppkg p;
    char why[OCW_MANIFEST_ERR_MAX + 96], detail[200];
    if (!j->app_pkg || ocd_apppkg_read_upload(j->app_pkg, j->app_pkg_len, &p, why, sizeof why) != 0) {
        ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "app.upload", j->user_id, 0, NULL, 0, "refused=invalid");
        return app_refuse(j, OCW_ERR_APP_REFUSED, why);
    }
    int trust = ocd_apppkg_trusted(&p);
    if (!p.is_signed || trust == OCD_APPPKG_UNTRUSTED) {
        snprintf(why, sizeof why, p.is_signed ? "it is signed by %s, a key this workspace does not trust"
                                              : "it is not signed: sign it on the workspace's host with `openchimed --sign-app`, "
                                                "or with a delegate key this workspace trusts", p.fingerprint);
        snprintf(detail, sizeof detail, "app=%s refused=%s", p.m.id, p.is_signed ? "untrusted" : "unsigned");
        ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "app.upload", j->user_id, 0, p.m.id, 0, detail);
        ocd_apppkg_free(&p);
        return app_refuse(j, OCW_ERR_APP_REFUSED, why);
    }
    char *installed = NULL;
    if (live_install(db, p.m.id, NULL, &installed) && !version_later(p.m.version, installed)) {
        snprintf(why, sizeof why, "%s %s is installed; an update must be a later version than that, not %s", p.m.id, installed,
                 p.m.version);
        free(installed);
        ocd_apppkg_free(&p);
        return app_refuse(j, OCW_ERR_APP_REFUSED, why);
    }
    free(installed);
    sqlite3_stmt *st = NULL;
    int ok = sqlite3_prepare_v2(db, "INSERT INTO app_pending(app_key, version, package, digest, signer, uploaded_by, uploaded_at_ms)"
                                    " VALUES(?1,?2,?3,?4,?5,?6,?7) ON CONFLICT(app_key) DO UPDATE SET version=?2, package=?3,"
                                    " digest=?4, signer=?5, uploaded_by=?6, uploaded_at_ms=?7;", -1, &st, NULL) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_text (st, 1, p.m.id, -1, SQLITE_STATIC);
        sqlite3_bind_text (st, 2, p.m.version, -1, SQLITE_STATIC);
        sqlite3_bind_blob (st, 3, j->app_pkg, (int)j->app_pkg_len, SQLITE_STATIC);
        sqlite3_bind_blob (st, 4, p.digest, sizeof p.digest, SQLITE_STATIC);
        sqlite3_bind_text (st, 5, p.fingerprint, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 6, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 7, (sqlite3_int64)dbw_now_ms());
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st);
    snprintf(detail, sizeof detail, "app=%s version=%s signer=%s%s", p.m.id, p.m.version, p.fingerprint,
             trust == OCD_APPPKG_DELEGATE ? " delegate" : "");
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "app.upload", j->user_id, 0, p.m.id, ok, detail);
    /* An external app's first upload gets its OAuth client secret, shown to
     * the uploader once; a later upload keeps the one it has. */
    char csec[65] = "";
    uint64_t pending = 0;
    if (ok && p.m.type == OCW_APP_EXTERNAL && !client_secret_held(db, p.m.id)) {
        uint8_t h[32];
        st = NULL;
        ok = client_secret_new(csec, h) == 0 &&
             sqlite3_prepare_v2(db, "UPDATE app_pending SET client_secret_hash=?2 WHERE app_key=?1;", -1, &st, NULL) == SQLITE_OK;
        if (ok) {
            sqlite3_bind_text(st, 1, p.m.id, -1, SQLITE_STATIC);
            sqlite3_bind_blob(st, 2, h, sizeof h, SQLITE_STATIC);
            ok = sqlite3_step(st) == SQLITE_DONE;
        }
        sqlite3_finalize(st);
    }
    if (ok && csec[0]) {
        st = NULL;
        if (sqlite3_prepare_v2(db, "SELECT id FROM app_pending WHERE app_key=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, p.m.id, -1, SQLITE_STATIC);
            if (sqlite3_step(st) == SQLITE_ROW) pending = (uint64_t)sqlite3_column_int64(st, 0);
        }
        sqlite3_finalize(st);
    }
    ocd_apppkg_free(&p);
    if (!ok) return app_refuse(j, OCW_ERR_INTERNAL, "the upload could not be kept");
    ocd_dbres *r = app_res(j, OCD_RES_APPS);
    if (r && csec[0]) { r->app_client_secret = strdup(csec); r->app_install_id = pending; }
    memset(csec, 0, sizeof csec);
    if (r) app_rows(db, r);
    return r;
}

/* An owner or admin makes app_install_id's client secret anew: the old one
 * stops at once, the new one is shown once, and it is audited. */
static ocd_dbres *app_client_secret_rotate(sqlite3 *db, const ocd_job *j) {
    sqlite3_stmt *st = NULL;
    char *key = NULL, *type = NULL;
    if (sqlite3_prepare_v2(db, "SELECT app_key, type FROM app_installs WHERE id=?1 AND uninstalled_at_ms=0;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_install_id);
        if (sqlite3_step(st) == SQLITE_ROW) { key = col_dup(st, 0); type = col_dup(st, 1); }
    }
    sqlite3_finalize(st);
    if (!key || !type || strcmp(type, "external") != 0) {
        free(key); free(type);
        return app_refuse(j, OCW_ERR_APP_REFUSED, "only an installed external app has a client secret");
    }
    free(type);
    char csec[65];
    uint8_t h[32];
    int ok = client_secret_new(csec, h) == 0;
    st = NULL;
    ok = ok && sqlite3_prepare_v2(db, "UPDATE app_installs SET client_secret_hash=?2 WHERE id=?1;", -1, &st, NULL) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_install_id);
        sqlite3_bind_blob(st, 2, h, sizeof h, SQLITE_STATIC);
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st);
    char detail[120];
    snprintf(detail, sizeof detail, "app=%s", key);
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "app.client_secret.rotate", j->user_id, 0, key, ok, detail);
    free(key);
    if (!ok) { memset(csec, 0, sizeof csec); return app_refuse(j, OCW_ERR_INTERNAL, NULL); }
    ocd_dbres *r = app_res(j, OCD_RES_APPS);
    if (r) { r->app_client_secret = strdup(csec); r->app_install_id = j->app_install_id; app_rows(db, r); }
    memset(csec, 0, sizeof csec);
    return r;
}

/* Upload `pending_id` approved: installed, its bot made and its secrets
 * minted; or, of an app installed now, applied in place. `via_oauth`: the
 * install is by OAuth, and its bot's token is minted when the service
 * exchanges the code, never here. */
static ocd_dbres *app_approve_ex(sqlite3 *db, const ocd_job *j, uint64_t pending_id, int via_oauth) {
    sqlite3_stmt *st = NULL;
    uint8_t *pkg = NULL;
    size_t plen = 0;
    if (sqlite3_prepare_v2(db, "SELECT package FROM app_pending WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)pending_id);
        if (sqlite3_step(st) == SQLITE_ROW && (plen = (size_t)sqlite3_column_bytes(st, 0)) > 0 && (pkg = malloc(plen)))
            memcpy(pkg, sqlite3_column_blob(st, 0), plen);
    }
    sqlite3_finalize(st);
    if (!pkg) return app_refuse(j, OCW_ERR_APP_REFUSED, "that upload is no longer waiting");
    ocd_apppkg p;
    char why[OCW_MANIFEST_ERR_MAX + 96], detail[200];
    int rc = ocd_apppkg_read_mem(pkg, plen, &p, why, sizeof why);
    free(pkg);
    /* Trust is asked again: a delegate removed and the daemon restarted since. */
    if (rc != 0 || ocd_apppkg_trusted(&p) == OCD_APPPKG_UNTRUSTED) {
        if (rc == 0) ocd_apppkg_free(&p);
        return app_refuse(j, OCW_ERR_APP_REFUSED, rc != 0 ? why : "it is signed by a key this workspace no longer trusts");
    }
    const ocd_apppkg_file *mf = ocd_apppkg_find(&p, OCD_APPPKG_MANIFEST);
    const ocd_apppkg_file *icon = p.m.icon ? ocd_apppkg_find(&p, p.m.icon) : NULL;
    ocd_dbres *r = app_res(j, OCD_RES_APPS);
    if (!r) { ocd_apppkg_free(&p); return NULL; }
    uint64_t now = dbw_now_ms(), bot = 0;
    char *installed = NULL;
    uint64_t install = live_install(db, p.m.id, &bot, &installed);
    int socket = p.m.delivery == OCW_DELIVERY_SOCKET;
    sqlite3_exec(db, "SAVEPOINT app_approve;", NULL, NULL, NULL);
    int ok = 1;
    if (install) {
        if (!version_later(p.m.version, installed)) ok = 0;   /* another update came first */
        st = NULL;
        ok = ok && sqlite3_prepare_v2(db, "UPDATE app_installs SET type=?2, name=?3, version=?4, manifest=?5, scopes=?6,"
                                          " package_digest=?7, signer=?8, icon=?9, updated_at_ms=?10 WHERE id=?1;", -1, &st,
                                      NULL) == SQLITE_OK;
        if (ok) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)install);
            sqlite3_bind_text (st, 2, p.m.type == OCW_APP_EXTERNAL ? "external" : "in-workspace", -1, SQLITE_STATIC);
            sqlite3_bind_text (st, 3, p.m.name, -1, SQLITE_STATIC);
            sqlite3_bind_text (st, 4, p.m.version, -1, SQLITE_STATIC);
            sqlite3_bind_text (st, 5, (const char *)mf->data, (int)mf->len, SQLITE_STATIC);
            sqlite3_bind_text (st, 6, p.m.scopes, -1, SQLITE_STATIC);
            sqlite3_bind_blob (st, 7, p.digest, sizeof p.digest, SQLITE_STATIC);
            sqlite3_bind_text (st, 8, p.fingerprint, -1, SQLITE_STATIC);
            if (icon) sqlite3_bind_blob(st, 9, icon->data, (int)icon->len, SQLITE_STATIC); else sqlite3_bind_null(st, 9);
            sqlite3_bind_int64(st, 10, (sqlite3_int64)now);
            ok = sqlite3_step(st) == SQLITE_DONE;
        }
        sqlite3_finalize(st);
        /* The bot's name and its token's scopes follow the manifest; an
         * app-level token exists while it is delivered over a socket. */
        st = NULL;
        if (ok && sqlite3_prepare_v2(db, "UPDATE users SET display_name=?2 WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)bot);
            sqlite3_bind_text(st, 2, p.m.name, -1, SQLITE_STATIC);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
        st = NULL;
        if (ok && sqlite3_prepare_v2(db, "UPDATE principal_tokens SET scopes=?2 WHERE user_id=?1 AND purpose='bot';", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)bot);
            sqlite3_bind_text(st, 2, p.m.scopes, -1, SQLITE_STATIC);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
        int had_socket = 0;
        st = NULL;
        if (sqlite3_prepare_v2(db, "SELECT 1 FROM principal_tokens WHERE user_id=?1 AND purpose='app';", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)bot);
            had_socket = sqlite3_step(st) == SQLITE_ROW;
        }
        sqlite3_finalize(st);
        if (ok && socket && !had_socket) ok = (r->app_level_token = mint(db, bot, j->user_id, "app", "app-level", "", 0)) != NULL;
        if (ok && !socket && had_socket) {
            exec1(db, "DELETE FROM principal_tokens WHERE user_id=?1 AND purpose='app';", bot);
            r->app_sockets_end = 1;
        }
    } else {
        /* A new install: its bot, a `users` row of kind 'bot' that signs in
         * nowhere and takes no seat. */
        char subject[80];
        uint8_t rnd[8];
        ok = ocd_rand_bytes(rnd, sizeof rnd) == 0;
        int at = snprintf(subject, sizeof subject, "bot:%s:", p.m.id);
        for (size_t k = 0; k < sizeof rnd; k++) at += snprintf(subject + at, sizeof subject - (size_t)at, "%02x", rnd[k]);
        st = NULL;
        ok = ok && sqlite3_prepare_v2(db, "INSERT INTO users(subject, display_name, role, kind, created_at_ms) VALUES(?1,?2,'member','bot',?3);",
                                      -1, &st, NULL) == SQLITE_OK;
        if (ok) {
            sqlite3_bind_text (st, 1, subject, -1, SQLITE_STATIC);
            sqlite3_bind_text (st, 2, p.m.name, -1, SQLITE_STATIC);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)now);
            ok = sqlite3_step(st) == SQLITE_DONE;
        }
        sqlite3_finalize(st);
        bot = ok ? (uint64_t)sqlite3_last_insert_rowid(db) : 0;
        uint8_t secret[32];
        ok = ok && ocd_rand_bytes(secret, sizeof secret) == 0;
        st = NULL;
        ok = ok && sqlite3_prepare_v2(db, "INSERT INTO app_installs(app_key, bot_user_id, type, name, version, manifest, scopes,"
                                          " package_digest, signer, icon, signing_secret, installed_by, installed_via,"
                                          " installed_at_ms, updated_at_ms) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?14);",
                                      -1, &st, NULL) == SQLITE_OK;
        if (ok) {
            sqlite3_bind_text (st, 1, p.m.id, -1, SQLITE_STATIC);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)bot);
            sqlite3_bind_text (st, 3, p.m.type == OCW_APP_EXTERNAL ? "external" : "in-workspace", -1, SQLITE_STATIC);
            sqlite3_bind_text (st, 4, p.m.name, -1, SQLITE_STATIC);
            sqlite3_bind_text (st, 5, p.m.version, -1, SQLITE_STATIC);
            sqlite3_bind_text (st, 6, (const char *)mf->data, (int)mf->len, SQLITE_STATIC);
            sqlite3_bind_text (st, 7, p.m.scopes, -1, SQLITE_STATIC);
            sqlite3_bind_blob (st, 8, p.digest, sizeof p.digest, SQLITE_STATIC);
            sqlite3_bind_text (st, 9, p.fingerprint, -1, SQLITE_STATIC);
            if (icon) sqlite3_bind_blob(st, 10, icon->data, (int)icon->len, SQLITE_STATIC); else sqlite3_bind_null(st, 10);
            sqlite3_bind_blob (st, 11, secret, sizeof secret, SQLITE_STATIC);
            sqlite3_bind_int64(st, 12, (sqlite3_int64)j->user_id);
            sqlite3_bind_text (st, 13, via_oauth ? "oauth" : "upload", -1, SQLITE_STATIC);
            sqlite3_bind_int64(st, 14, (sqlite3_int64)now);
            ok = sqlite3_step(st) == SQLITE_DONE;
        }
        sqlite3_finalize(st);
        install = ok ? (uint64_t)sqlite3_last_insert_rowid(db) : 0;
        if (ok && p.m.type == OCW_APP_EXTERNAL) {
            char hex[65];
            for (int k = 0; k < 32; k++) snprintf(hex + 2 * k, 3, "%02x", secret[k]);
            r->app_signing_secret = strdup(hex);
            if (!via_oauth) ok = (r->app_bot_token = mint(db, bot, j->user_id, "bot", "bot", p.m.scopes, 0)) != NULL;
            if (ok && socket) ok = (r->app_level_token = mint(db, bot, j->user_id, "app", "app-level", "", 0)) != NULL;
        } else if (ok) {
            /* An in-workspace app's calls are made for it: its token is held
             * by the daemon and never shown. */
            char *t = mint(db, bot, j->user_id, "bot", "bot", p.m.scopes, 0);
            ok = t != NULL;
            free(t);
        }
        memset(secret, 0, sizeof secret);
    }
    ok = ok && keep_files(db, install, &p) == 0 && keep_hearing(db, install, &p.m) == 0;
    /* The upload's client secret goes with it to the install; an update's
     * install keeps its own unless it had none. */
    if (ok) {
        st = NULL;
        if (sqlite3_prepare_v2(db, "UPDATE app_installs SET client_secret_hash=(SELECT client_secret_hash FROM app_pending"
                                   " WHERE id=?2) WHERE id=?1 AND client_secret_hash IS NULL;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)install);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)pending_id);
            ok = sqlite3_step(st) == SQLITE_DONE;
        } else ok = 0;
        sqlite3_finalize(st);
    }
    if (ok) exec1(db, "DELETE FROM app_pending WHERE id=?1;", pending_id);
    if (!ok) {
        sqlite3_exec(db, "ROLLBACK TO app_approve; RELEASE app_approve;", NULL, NULL, NULL);
        free(installed);
        ocd_apppkg_free(&p);
        ocd_dbres_free(r);
        return app_refuse(j, OCW_ERR_APP_REFUSED, "it could not be installed");
    }
    snprintf(detail, sizeof detail, "app=%s version=%s%s%s scopes=%s", p.m.id, p.m.version, installed ? " from=" : "",
             installed ? installed : "", p.m.scopes);
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, installed ? "app.update" : "app.install", j->user_id, bot, p.m.id, 1, detail);
    sqlite3_exec(db, "RELEASE app_approve;", NULL, NULL, NULL);
    r->app_install_id = install;
    app_rows(db, r);
    ocd_dbw_user_rows(db, bot, r);     /* the bot, for every roster */
    /* Its icon, for the loop to store as the bot's picture (APP_ICON). */
    const ocd_apppkg_file *ic = p.m.icon ? ocd_apppkg_find(&p, p.m.icon) : NULL;
    if (ic && ic->len && (r->app_icon = malloc(ic->len)) != NULL) {
        memcpy(r->app_icon, ic->data, ic->len);
        r->app_icon_len = ic->len;
        r->app_bot_id = bot;
    }
    free(installed);
    ocd_apppkg_free(&p);
    return r;
}

static ocd_dbres *app_approve(sqlite3 *db, const ocd_job *j) { return app_approve_ex(db, j, j->app_pending_id, 0); }

static ocd_dbres *app_decline(sqlite3 *db, const ocd_job *j) {
    sqlite3_stmt *st = NULL;
    char *key = NULL;
    if (sqlite3_prepare_v2(db, "DELETE FROM app_pending WHERE id=?1 RETURNING app_key;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_pending_id);
        if (sqlite3_step(st) == SQLITE_ROW) key = col_dup(st, 0);
        while (sqlite3_step(st) == SQLITE_ROW) {}
    }
    sqlite3_finalize(st);
    if (!key) return app_refuse(j, OCW_ERR_APP_REFUSED, "that upload is no longer waiting");
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "app.decline", j->user_id, 0, key, 1, NULL);
    free(key);
    ocd_dbres *r = app_res(j, OCD_RES_APPS);
    if (r) app_rows(db, r);
    return r;
}

/* Every install's own data, for an uninstall: the tables later parts keep
 * per install, emptied (APPS.md §9.4). */
static const char *const APP_DATA_TABLES[] = { "app_files", "app_deliveries", "app_commands", "app_responses", "app_views",
                                                "app_kv", "app_data", "app_secrets", "app_schedules", "app_links",
                                                "app_link_states", NULL };

ocd_dbres *ocd_dbw_app_uninstall(sqlite3 *db, const ocd_job *j, ocd_dbres *r) {
    sqlite3_stmt *st = NULL;
    uint64_t bot = 0;
    char *key = NULL;
    if (sqlite3_prepare_v2(db, "SELECT bot_user_id, app_key FROM app_installs WHERE id=?1 AND uninstalled_at_ms=0;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_install_id);
        if (sqlite3_step(st) == SQLITE_ROW) { bot = (uint64_t)sqlite3_column_int64(st, 0); key = col_dup(st, 1); }
    }
    sqlite3_finalize(st);
    if (!bot) return NULL;
    sqlite3_exec(db, "SAVEPOINT app_uninstall;", NULL, NULL, NULL);
    exec1(db, "DELETE FROM principal_tokens WHERE user_id=?1;", bot);
    ocd_dbw_user_tokens_revoke(db, j->app_install_id, 0, j->user_id, "uninstall");
    uint64_t chans[512];
    size_t nch = 0;
    st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT channel_id FROM channel_members WHERE user_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)bot);
        while (nch < sizeof chans / sizeof chans[0] && sqlite3_step(st) == SQLITE_ROW) chans[nch++] = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    exec1(db, "DELETE FROM channel_members WHERE user_id=?1;", bot);
    for (size_t i = 0; i < nch; i++) ocd_dbw_note_change(db, r, chans[i], bot, 0);
    for (int t = 0; APP_DATA_TABLES[t]; t++) {
        char sql[96];
        snprintf(sql, sizeof sql, "DELETE FROM %s WHERE install_id=?1;", APP_DATA_TABLES[t]);
        exec1(db, sql, j->app_install_id);
    }
    exec1(db, "UPDATE users SET disabled=1 WHERE id=?1;", bot);
    st = NULL;
    if (sqlite3_prepare_v2(db, "UPDATE app_installs SET uninstalled_at_ms=?2, signing_secret=zeroblob(32) WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_install_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)dbw_now_ms());
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "app.uninstall", j->user_id, bot, key, 1, NULL);
    sqlite3_exec(db, "RELEASE app_uninstall;", NULL, NULL, NULL);
    free(key);
    r->app_install_id = j->app_install_id;
    r->app_sockets_end = 1;
    r->user_id = bot;
    ocd_dbw_fill_briefs(db, r);
    ocd_dbw_user_rows(db, bot, r);     /* the bot, off, for every roster */
    return r;
}

static ocd_dbres *app_uninstall(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = app_res(j, OCD_RES_APPS);
    if (!r) return NULL;
    if (!ocd_dbw_app_uninstall(db, j, r)) { ocd_dbres_free(r); return app_refuse(j, OCW_ERR_APP_REFUSED, "that app is not installed"); }
    app_rows(db, r);
    return r;
}

static ocd_dbres *app_runtime(sqlite3 *db, const ocd_job *j) {
    sqlite3_stmt *st = NULL;
    int done = 0;
    if (sqlite3_prepare_v2(db, "UPDATE app_installs SET runtime_enabled=?2, quarantined_at_ms=CASE WHEN ?2 THEN 0 ELSE quarantined_at_ms END"
                               " WHERE id=?1 AND uninstalled_at_ms=0 AND type='in-workspace';", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_install_id);
        sqlite3_bind_int(st, 2, j->app_on ? 1 : 0);
        done = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) > 0;
    }
    sqlite3_finalize(st);
    if (!done) return app_refuse(j, OCW_ERR_APP_REFUSED, "that is no in-workspace app installed here");
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, j->app_on ? "app.runtime.on" : "app.runtime.off", j->user_id, 0, NULL, 1, NULL);
    ocd_dbres *r = app_res(j, OCD_RES_APPS);
    if (r) { r->app_install_id = j->app_install_id; app_rows(db, r); }
    return r;
}

static ocd_dbres *delegate_rows(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = app_res(j, OCD_RES_APP_DELEGATES);
    if (!r) return NULL;
    ocd_apppkg_delegate d[64];
    int n = ocd_dbw_app_delegate_list(db, d, 64);
    if (n > 0 && (r->app_delegates = malloc((size_t)n * sizeof *d))) {
        memcpy(r->app_delegates, d, (size_t)n * sizeof *d);
        r->n_app_delegates = (size_t)n;
    }
    return r;
}

/* --- Installs by OAuth (docs/details/APPS.md §9.2) --------------------------
 *
 * An external app's service sends an owner or admin to
 * /oauth/v2/authorize. The request waits in oauth_approvals, naming the app,
 * as a person's AI client's does (AUTH.md §8.13): the page shows a code, the
 * owner or admin enters it in Admin > Apps and approves what the app's words
 * say, the page returns to the app's redirect with an authorization code,
 * and the service exchanges it at oauth.v2.access, with its PKCE verifier,
 * once and within a minute, for the bot's token. */

static void bind_hash(sqlite3_stmt *st, int i, const char *secret) {
    uint8_t h[32];
    if (!secret || ocd_oauth_hash(secret, strlen(secret), h) != 0) memset(h, 0, sizeof h);
    sqlite3_bind_blob(st, i, h, sizeof h, SQLITE_TRANSIENT);
}

/* The page's refusal: its sentence. */
static ocd_dbres *page_refuse(const ocd_job *j, const char *sentence) {
    ocd_dbres *r = app_res(j, OCD_RES_OAUTH_ERR);
    if (r) r->oa_error = strdup(sentence);
    return r;
}

/* The manifest an install of `app_key` by OAuth is held to: an upload's
 * waiting (*pending its id), else the live install's (*install). Its text
 * and version, heap, when asked. 0, or -1. */
static int oauth_manifest(sqlite3 *db, const char *app_key, ocw_manifest *m, uint64_t *pending, uint64_t *install,
                          char **text, char **version) {
    *pending = *install = 0;
    memset(m, 0, sizeof *m);
    sqlite3_stmt *st = NULL;
    uint8_t *pkg = NULL;
    size_t plen = 0;
    char *js = NULL, err[OCW_MANIFEST_ERR_MAX + 96];
    size_t jlen = 0;
    if (sqlite3_prepare_v2(db, "SELECT id, package FROM app_pending WHERE app_key=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, app_key, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW && (plen = (size_t)sqlite3_column_bytes(st, 1)) > 0 && (pkg = malloc(plen))) {
            memcpy(pkg, sqlite3_column_blob(st, 1), plen);
            *pending = (uint64_t)sqlite3_column_int64(st, 0);
        }
    }
    sqlite3_finalize(st);
    if (pkg) {
        ocd_apppkg p;
        int rc = ocd_apppkg_read_mem(pkg, plen, &p, err, sizeof err);
        free(pkg);
        if (rc != 0) return -1;
        const ocd_apppkg_file *mf = ocd_apppkg_find(&p, OCD_APPPKG_MANIFEST);
        if (mf && (js = malloc(mf->len + 1))) { memcpy(js, mf->data, mf->len); js[mf->len] = '\0'; jlen = mf->len; }
        ocd_apppkg_free(&p);
    } else {
        st = NULL;
        if (sqlite3_prepare_v2(db, "SELECT id, manifest FROM app_installs WHERE app_key=?1 AND uninstalled_at_ms=0;", -1, &st,
                               NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, app_key, -1, SQLITE_STATIC);
            if (sqlite3_step(st) == SQLITE_ROW) {
                *install = (uint64_t)sqlite3_column_int64(st, 0);
                js = col_dup(st, 1);
                jlen = js ? strlen(js) : 0;
            }
        }
        sqlite3_finalize(st);
    }
    if (!js || ocw_manifest_parse(js, jlen, m, err, sizeof err) != 0) { free(js); *pending = *install = 0; return -1; }
    if (version) *version = strdup(m->version ? m->version : "");
    if (text) *text = js; else free(js);
    return 0;
}

/* Whether every scope in `asked` (space-separated) is among `held`'s. */
static int scopes_within(const char *asked, const char *held) {
    for (const char *a = asked; *a;) {
        while (*a == ' ') a++;
        size_t n = strcspn(a, " ");
        if (!n) break;
        int found = 0;
        for (const char *h = held ? held : ""; *h && !found;) {
            while (*h == ' ') h++;
            size_t k = strcspn(h, " ");
            found = k == n && memcmp(h, a, n) == 0;
            h += k;
        }
        if (!found) return 0;
        a += n;
    }
    return 1;
}

ocd_dbres *ocd_dbw_app_oauth_begin(sqlite3 *db, const ocd_job *j) {
    if (!j->oa_client_id || !j->oa_redirect || !j->oa_challenge || !j->oa_state)
        return page_refuse(j, "The request is incomplete.");
    /* Without PKCE, only an app that has a client secret to exchange with. */
    if (!j->oa_challenge[0] && !client_secret_held(db, j->oa_client_id))
        return page_refuse(j, "The app did not send a PKCE S256 challenge.");
    uint64_t now = dbw_now_ms(), pending = 0, install = 0;
    ocw_manifest m;
    if (oauth_manifest(db, j->oa_client_id, &m, &pending, &install, NULL, NULL) != 0)
        return page_refuse(j, "This workspace has no app by that id to install: an owner or admin uploads its package first.");
    const char *why = NULL;
    int listed = 0;
    /* No address given: the first its manifest names. */
    const char *redirect = j->oa_redirect[0] ? j->oa_redirect : m.n_redirects ? m.redirects[0] : "";
    for (int k = 0; k < m.n_redirects; k++) listed |= strcmp(m.redirects[k], redirect) == 0;
    if (m.type != OCW_APP_EXTERNAL) why = "Only an external app is installed this way.";
    else if (!listed) why = "The app asked to return somewhere its manifest does not name.";
    else if (j->oa_resource && !scopes_within(j->oa_resource, m.scopes)) why = "The app asked for scopes its manifest does not name.";
    else if (j->oa_user_scope && !scopes_within(j->oa_user_scope, m.user_scopes))
        why = "The app asked to act as you in ways its manifest does not name.";
    if (why) { ocw_manifest_free(&m); return page_refuse(j, why); }
    /* Only a person's scopes, of an app installed here already: the person
     * approving grants them for themself, and needs to be no owner or admin. */
    int user_only = (!j->oa_resource || !j->oa_resource[0]) && j->oa_user_scope && j->oa_user_scope[0] && install && !pending;
    char request[OCD_OAUTH_TOKEN_MAX], code[OCD_OAUTH_CODE_LEN + 1];
    int ok = 0;
    for (int tries = 0; tries < 4 && !ok; tries++) {
        if (ocd_oauth_mint(OCD_OAUTH_REQUEST_PREFIX, request, sizeof request) != 0 || ocd_oauth_approval_code(code) != 0) break;
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db,
                "INSERT INTO oauth_approvals(request_hash, code_hash, client_id, client_name, redirect_uri, code_challenge,"
                " state, resource, created_at_ms, expires_at_ms, created_from, app_key, user_scope, user_only)"
                " VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?3, ?12, ?13);", -1, &st, NULL) == SQLITE_OK) {
            bind_hash(st, 1, request);
            bind_hash(st, 2, code);
            sqlite3_bind_text(st, 3, j->oa_client_id, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 4, m.name, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 5, redirect, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 6, j->oa_challenge, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 7, j->oa_state, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 8, j->oa_resource ? j->oa_resource : "", -1, SQLITE_STATIC);
            sqlite3_bind_int64(st, 9, (sqlite3_int64)now);
            sqlite3_bind_int64(st, 10, (sqlite3_int64)(now + OCD_OAUTH_PENDING_TTL_MS));
            sqlite3_bind_text(st, 11, j->token_from ? j->token_from : "", -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 12, j->oa_user_scope ? j->oa_user_scope : "", -1, SQLITE_STATIC);
            sqlite3_bind_int(st, 13, user_only);
            ok = sqlite3_step(st) == SQLITE_DONE;
        }
        sqlite3_finalize(st);
    }
    ocd_dbres *r = ok ? app_res(j, OCD_RES_OAUTH_PAGE) : page_refuse(j, "The workspace could not take the request just now.");
    if (ok && r) {
        r->oa_page = user_only ? OCD_OAUTH_PAGE_APP_AS_YOU : OCD_OAUTH_PAGE_APP_PENDING;
        r->oa_name = strdup(m.name);
        r->oa_request = strdup(request);
        r->oa_code = strdup(code);
    }
    ocw_manifest_free(&m);
    return r;
}

/* The app's install request an owner's or admin's typed code names, waiting
 * and in time: its row's id, app and where it returns. 0, or -1. */
static int oauth_waiting(sqlite3 *db, const char *typed, char code[OCD_OAUTH_CODE_LEN + 1], uint64_t *id, char **app_key,
                         char **redirect, int *user_only) {
    if (!typed || ocd_oauth_code_normalize(typed, code) != 0) return -1;
    sqlite3_stmt *st = NULL;
    int found = 0;
    if (sqlite3_prepare_v2(db, "SELECT id, app_key, redirect_uri, user_only FROM oauth_approvals WHERE code_hash=?1 AND status=0"
                               " AND expires_at_ms > ?2 AND app_key<>'';", -1, &st, NULL) == SQLITE_OK) {
        bind_hash(st, 1, code);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)dbw_now_ms());
        if (sqlite3_step(st) == SQLITE_ROW) {
            *id = (uint64_t)sqlite3_column_int64(st, 0);
            *app_key = col_dup(st, 1);
            if (redirect) *redirect = col_dup(st, 2);
            if (user_only) *user_only = sqlite3_column_int(st, 3);
            found = 1;
        }
    }
    sqlite3_finalize(st);
    return found ? 0 : -1;
}

static ocd_dbres *app_code_find(sqlite3 *db, const ocd_job *j) {
    char code[OCD_OAUTH_CODE_LEN + 1], *key = NULL, *redirect = NULL, *text = NULL, *version = NULL;
    uint64_t id = 0, pending = 0, install = 0;
    ocw_manifest m;
    if (oauth_waiting(db, j->app_text, code, &id, &key, &redirect, NULL) != 0)
        return app_refuse(j, OCW_ERR_APP_REFUSED, "no app is waiting for that code: it may have expired");
    if (oauth_manifest(db, key, &m, &pending, &install, &text, &version) != 0) {
        free(key); free(redirect);
        return app_refuse(j, OCW_ERR_APP_REFUSED, "that app's package is no longer here");
    }
    ocd_dbres *r = app_res(j, OCD_RES_APP_CODE);
    ocd_app_row *a = r ? calloc(1, sizeof *a) : NULL;
    if (!a) { ocd_dbres_free(r); r = NULL; }
    else {
        a->id = pending ? pending : install;
        a->pending = pending != 0;
        a->app_key = key; key = NULL;
        a->name = strdup(m.name);
        a->version = version; version = NULL;
        a->manifest = text; text = NULL;
        a->signer = strdup("");
        r->apps = a;
        r->n_apps = 1;
        r->app_code = strdup(code);
        r->app_redirect = redirect; redirect = NULL;
        /* Only a person's scopes: what the one approving grants, as themself. */
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, "SELECT user_scope FROM oauth_approvals WHERE id=?1 AND user_only=1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
            if (sqlite3_step(st) == SQLITE_ROW) r->app_user_scope = col_dup(st, 0);
        }
        sqlite3_finalize(st);
    }
    ocw_manifest_free(&m);
    free(key); free(redirect); free(text); free(version);
    return r;
}

static ocd_dbres *app_code_decide(sqlite3 *db, const ocd_job *j) {
    char code[OCD_OAUTH_CODE_LEN + 1], *key = NULL;
    uint64_t id = 0, pending = 0, install = 0;
    int user_only = 0;
    if (oauth_waiting(db, j->app_text, code, &id, &key, NULL, &user_only) != 0)
        return app_refuse(j, OCW_ERR_APP_REFUSED, "no app is waiting for that code: it may have expired");
    ocd_dbres *r = NULL;
    if (j->app_on) {
        ocw_manifest m;
        if (oauth_manifest(db, key, &m, &pending, &install, NULL, NULL) != 0) {
            free(key);
            return app_refuse(j, OCW_ERR_APP_REFUSED, "that app's package is no longer here");
        }
        ocw_manifest_free(&m);
        /* A person's scopes alone install nothing, whatever was uploaded since:
         * they are for the install there is. */
        if (user_only) {
            uint64_t bot = 0;
            pending = 0;
            install = live_install(db, key, &bot, NULL);
            if (!install) { free(key); return app_refuse(j, OCW_ERR_APP_REFUSED, "that app is not installed"); }
        }
        if (pending) {
            r = app_approve_ex(db, j, pending, 1);
            if (!r || r->type != OCD_RES_APPS) { free(key); return r; }
            install = r->app_install_id;
        }
    }
    sqlite3_stmt *st = NULL;
    int ok = 0;
    if (sqlite3_prepare_v2(db, "UPDATE oauth_approvals SET status=?2, approved_by=?3, install_id=?4 WHERE id=?1 AND status=0;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        sqlite3_bind_int(st, 2, j->app_on ? 1 : 2);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)j->user_id);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)install);
        ok = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1;
    }
    sqlite3_finalize(st);
    if (!ok) { free(key); ocd_dbres_free(r); return app_refuse(j, OCW_ERR_APP_REFUSED, "that request is over"); }
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, j->app_on ? "app.oauth_approve" : "app.oauth_decline", j->user_id, 0, key, 1,
                        user_only ? "as=self" : NULL);
    free(key);
    if (!r && (r = app_res(j, OCD_RES_APPS))) {
        r->app_install_id = install;
        /* A member sees no installs: only that it is done. */
        if (!user_only || ocd_dbw_actor_manages(db, j->user_id)) app_rows(db, r);
    }
    return r;
}

/* oauth.v2.access's refusal: Slack's error code. */
static ocd_dbres *access_refuse(const ocd_job *j, const char *error) {
    ocd_dbres *r = app_res(j, OCD_RES_APP_OAUTH);
    if (r) r->app_err = strdup(error);
    return r;
}

/* --- User tokens (docs/details/APPS.md §4, API.md §2) ------------------------
 *
 * An app acting as the person who approved it: one token per person per
 * install, `ocpu_` and 32 random bytes, kept only as its SHA-256; minted at
 * oauth.v2.access for the scopes the person approved, again on a rotation,
 * and gone when revoked, when the app is uninstalled or when the person is
 * deactivated. Every mint and every revocation is audited. */

int ocd_dbw_user_tokens_revoke(sqlite3 *db, uint64_t install, uint64_t user, uint64_t actor, const char *reason) {
    if (!install && !user) return 0;
    typedef struct { uint64_t id, user; char *key; } row;
    row rows[64];
    int n = 0, total = 0;
    for (;;) {
        sqlite3_stmt *st = NULL;
        n = 0;
        if (sqlite3_prepare_v2(db, "SELECT t.id, t.user_id, COALESCE(i.app_key, '') FROM app_user_tokens t LEFT JOIN app_installs i ON i.id=t.install_id"
                                   " WHERE (?1=0 OR t.install_id=?1) AND (?2=0 OR t.user_id=?2) ORDER BY t.id LIMIT 64;",
                               -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)install);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)user);
            while (n < 64 && sqlite3_step(st) == SQLITE_ROW) {
                rows[n].id = (uint64_t)sqlite3_column_int64(st, 0);
                rows[n].user = (uint64_t)sqlite3_column_int64(st, 1);
                rows[n].key = col_dup(st, 2);
                n++;
            }
        }
        sqlite3_finalize(st);
        if (!n) break;
        char detail[64];
        snprintf(detail, sizeof detail, "reason=%s", reason ? reason : "revoked");
        for (int k = 0; k < n; k++) {
            exec1(db, "DELETE FROM app_user_tokens WHERE id=?1;", rows[k].id);
            ocd_dbw_audit_actor(db, OCD_AUDIT_SECURITY, "app.user_token.revoke", actor ? actor : rows[k].user, rows[k].user,
                                rows[k].key, 1, detail);
            free(rows[k].key);
        }
        total += n;
        if (n < 64) break;
    }
    return total;
}

/* A user token for `user` on install `install` with `scopes`, minted afresh
 * (any they had for it gone), its life and refresh token as the app's token
 * rotation has them: the token (heap), or NULL. `refresh` "" without one. */
static char *user_token_mint(sqlite3 *db, uint64_t install, uint64_t user, const char *scopes, int rotation,
                             char refresh[OCD_OAUTH_TOKEN_MAX]) {
    char token[OCD_OAUTH_TOKEN_MAX];
    refresh[0] = '\0';
    if (ocd_oauth_mint(OCD_APP_USER_PREFIX, token, sizeof token) != 0 ||
        (rotation && ocd_oauth_mint(OCD_APP_REFRESH_PREFIX, refresh, OCD_OAUTH_TOKEN_MAX) != 0))
        return NULL;
    uint64_t now = dbw_now_ms();
    sqlite3_stmt *st = NULL;
    int ok = 0;
    if (sqlite3_prepare_v2(db,
            "INSERT INTO app_user_tokens(install_id, user_id, token_hash, refresh_hash, scopes, created_at_ms, expires_at_ms)"
            " VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7) ON CONFLICT(install_id, user_id) DO UPDATE SET token_hash=excluded.token_hash,"
            " refresh_hash=excluded.refresh_hash, scopes=excluded.scopes, created_at_ms=excluded.created_at_ms,"
            " expires_at_ms=excluded.expires_at_ms, last_used_at_ms=0, last_used_from='';", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)install);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)user);
        bind_hash(st, 3, token);
        if (refresh[0]) bind_hash(st, 4, refresh); else sqlite3_bind_null(st, 4);
        sqlite3_bind_text(st, 5, scopes, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 6, (sqlite3_int64)now);
        sqlite3_bind_int64(st, 7, (sqlite3_int64)(rotation ? now + (uint64_t)OCD_APP_TOKEN_TTL_S * 1000u : 0));
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st);
    if (!ok) { memset(token, 0, sizeof token); memset(refresh, 0, OCD_OAUTH_TOKEN_MAX); refresh[0] = '\0'; return NULL; }
    char *key = NULL, detail[200];
    st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT app_key FROM app_installs WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)install);
        if (sqlite3_step(st) == SQLITE_ROW) key = col_dup(st, 0);
    }
    sqlite3_finalize(st);
    snprintf(detail, sizeof detail, "scopes=%.150s%s", scopes, rotation ? " rotation=on" : "");
    ocd_dbw_audit_actor(db, OCD_AUDIT_SECURITY, "app.user_token.mint", user, user, key, 1, detail);
    free(key);
    char *out = strdup(token);
    memset(token, 0, sizeof token);
    return out;
}

/* `scopes` (space-separated) comma-separated, as the chat platform answers
 * them and as Bolt's installer splits them. */
static void put_scopes(ocd_mcp_buf *b, const char *scopes) {
    size_t sl = strlen(scopes);
    char *commas = malloc(sl + 1);
    if (!commas) { b->failed = 1; return; }
    for (size_t k = 0; k <= sl; k++) commas[k] = scopes[k] == ' ' ? ',' : scopes[k];
    ocd_mcp_put_str(b, commas, sl);
    free(commas);
}

/* `"authed_user":{...}`: who approved, and with a user token its scopes,
 * token and type (and with a rotation its refresh token and life). */
static void put_authed_user(ocd_mcp_buf *b, uint64_t user, const char *token, const char *scopes, const char *refresh) {
    ocd_mcp_putf(b, ",\"authed_user\":{\"id\":\"U%llu\"", (unsigned long long)user);
    if (token) {
        ocd_mcp_put(b, ",\"scope\":");
        put_scopes(b, scopes);
        ocd_mcp_put(b, ",\"access_token\":");
        ocd_mcp_put_str(b, token, strlen(token));
        ocd_mcp_put(b, ",\"token_type\":\"user\"");
        if (refresh && refresh[0]) {
            ocd_mcp_put(b, ",\"refresh_token\":");
            ocd_mcp_put_str(b, refresh, strlen(refresh));
            ocd_mcp_putf(b, ",\"expires_in\":%u", OCD_APP_TOKEN_TTL_S);
        }
    }
    ocd_mcp_put(b, "}");
}

/* The workspace, as oauth.v2.access names it: `"team":{...}` and the rest. */
static void put_team(sqlite3 *db, ocd_mcp_buf *b) {
    char team[80];
    ocd_dbw_team_id(db, team, sizeof team);
    const char *ws = ocd_config_get()->workspace_name;
    ocd_mcp_put(b, ",\"team\":{\"name\":");
    ocd_mcp_put_str(b, ws ? ws : "", ws ? strlen(ws) : 0);
    ocd_mcp_put(b, ",\"id\":");
    ocd_mcp_put_str(b, team, strlen(team));
    ocd_mcp_put(b, "},\"enterprise\":null,\"is_enterprise_install\":false");
}

/* oauth.v2.access's answer for install `install`: the bot's token minted
 * afresh (any it had before gone) unless `user_only`, its life with a
 * rotation and its refresh token; and with `user_scope`, a user token for
 * `authed`, the person who approved. Into r->app_json. 0, or -1. */
static int access_issue(sqlite3 *db, uint64_t install, const char *asked, const char *user_scope, int user_only,
                        uint64_t authed, ocd_dbres *r) {
    sqlite3_stmt *st = NULL;
    uint64_t bot = 0, by = 0;
    char *key = NULL, *js = NULL;
    if (sqlite3_prepare_v2(db, "SELECT bot_user_id, app_key, manifest, installed_by FROM app_installs WHERE id=?1"
                               " AND uninstalled_at_ms=0;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)install);
        if (sqlite3_step(st) == SQLITE_ROW) {
            bot = (uint64_t)sqlite3_column_int64(st, 0);
            key = col_dup(st, 1);
            js = col_dup(st, 2);
            by = (uint64_t)sqlite3_column_int64(st, 3);
        }
    }
    sqlite3_finalize(st);
    ocw_manifest m;
    char err[OCW_MANIFEST_ERR_MAX];
    if (!bot || !js || ocw_manifest_parse(js, strlen(js), &m, err, sizeof err) != 0) { free(key); free(js); return -1; }
    free(js);
    uint64_t who = authed ? authed : by;
    const char *scopes = asked && *asked ? asked : m.scopes;
    int with_user = user_scope && *user_scope && authed;
    if (user_only && !with_user) { free(key); ocw_manifest_free(&m); return -1; }
    uint64_t now = dbw_now_ms();
    uint64_t expires = m.token_rotation ? now + (uint64_t)OCD_APP_TOKEN_TTL_S * 1000u : 0;
    char refresh[OCD_OAUTH_TOKEN_MAX] = "", urefresh[OCD_OAUTH_TOKEN_MAX] = "";
    char *token = NULL, *utoken = NULL;
    sqlite3_exec(db, "SAVEPOINT app_access;", NULL, NULL, NULL);
    int ok = 1;
    if (!user_only) {
        exec1(db, "DELETE FROM principal_tokens WHERE user_id=?1 AND purpose='bot';", bot);
        token = mint(db, bot, who, "bot", "bot", scopes, expires);
        ok = token != NULL;
        if (ok && m.token_rotation) ok = ocd_oauth_mint(OCD_APP_REFRESH_PREFIX, refresh, sizeof refresh) == 0;
        st = NULL;
        if (ok && sqlite3_prepare_v2(db, "UPDATE app_installs SET refresh_hash=?2 WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)install);
            if (refresh[0]) bind_hash(st, 2, refresh); else sqlite3_bind_null(st, 2);
            ok = sqlite3_step(st) == SQLITE_DONE;
        } else ok = 0;
        sqlite3_finalize(st);
    }
    if (ok && with_user) ok = (utoken = user_token_mint(db, install, authed, user_scope, m.token_rotation, urefresh)) != NULL;
    if (!ok) {
        sqlite3_exec(db, "ROLLBACK TO app_access; RELEASE app_access;", NULL, NULL, NULL);
        free(token); free(utoken); free(key); ocw_manifest_free(&m);
        return -1;
    }
    sqlite3_exec(db, "RELEASE app_access;", NULL, NULL, NULL);
    ocd_mcp_buf b = { 0 };
    ocd_mcp_put(&b, "{\"ok\":true");
    if (token) {
        ocd_mcp_put(&b, ",\"access_token\":");
        ocd_mcp_put_str(&b, token, strlen(token));
        ocd_mcp_put(&b, ",\"token_type\":\"bot\",\"scope\":");
        put_scopes(&b, scopes);
        ocd_mcp_putf(&b, ",\"bot_user_id\":\"U%llu\"", (unsigned long long)bot);
    }
    /* The app's id, A and its install's number, as every event and bots.info
     * names it (the client id is the manifest's id, as the convention keeps
     * the two apart). */
    ocd_mcp_putf(&b, ",\"app_id\":\"A%llu\"", (unsigned long long)install);
    put_team(db, &b);
    put_authed_user(&b, who, utoken, user_scope, urefresh);
    if (refresh[0]) {
        ocd_mcp_put(&b, ",\"refresh_token\":");
        ocd_mcp_put_str(&b, refresh, strlen(refresh));
        ocd_mcp_putf(&b, ",\"expires_in\":%u", OCD_APP_TOKEN_TTL_S);
    }
    ocd_mcp_put(&b, "}");
    if (token) { memset(token, 0, strlen(token)); free(token); }
    if (utoken) { memset(utoken, 0, strlen(utoken)); free(utoken); }
    memset(refresh, 0, sizeof refresh);
    memset(urefresh, 0, sizeof urefresh);
    if (!user_only) {
        char detail[160];
        snprintf(detail, sizeof detail, "app=%s scopes=%.100s%s", key, scopes, m.token_rotation ? " rotation=on" : "");
        ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "app.oauth_token", who, bot, key, 1, detail);
    }
    free(key);
    ocw_manifest_free(&m);
    if (b.failed || !b.p) { ocd_mcp_buf_free(&b); return -1; }
    r->app_json = b.p;
    return 0;
}

/* A user token's rotation: the refresh token `refresh` of app `app_key`'s,
 * spent, and a new pair given. 0 with r->app_json, 1 when it names none, -1. */
static int access_user_refresh(sqlite3 *db, const char *app_key, const char *refresh, ocd_dbres *r) {
    sqlite3_stmt *st = NULL;
    uint64_t install = 0, user = 0;
    char *scopes = NULL;
    if (sqlite3_prepare_v2(db, "SELECT t.install_id, t.user_id, t.scopes FROM app_user_tokens t JOIN app_installs i ON"
                               " i.id=t.install_id JOIN users u ON u.id=t.user_id WHERE t.refresh_hash=?1 AND i.app_key=?2"
                               " AND i.uninstalled_at_ms=0 AND u.disabled=0;", -1, &st, NULL) == SQLITE_OK) {
        bind_hash(st, 1, refresh);
        sqlite3_bind_text(st, 2, app_key, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) {
            install = (uint64_t)sqlite3_column_int64(st, 0);
            user = (uint64_t)sqlite3_column_int64(st, 1);
            scopes = col_dup(st, 2);
        }
    }
    sqlite3_finalize(st);
    if (!install || !scopes) { free(scopes); return 1; }
    int rc = access_issue(db, install, NULL, scopes, 1, user, r);
    free(scopes);
    return rc;
}

static ocd_dbres *app_oauth_access(sqlite3 *db, const ocd_job *j) {
    if (!j->oa_client_id || !j->oa_client_id[0]) return access_refuse(j, "invalid_client_id");
    sqlite3_stmt *st = NULL;
    uint64_t install = 0, authed = 0;
    char *scopes = NULL, *user_scope = NULL;
    int user_only = 0;
    ocd_dbres *r = NULL;
    /* A client secret, sent as the chat-platform convention sends it (Bolt's
     * installer does): checked against the app's; a wrong one ends here. */
    if (j->oa_client_secret && !ocd_dbw_app_client_secret_ok(db, j->oa_client_id, j->oa_client_secret))
        return access_refuse(j, "bad_client_secret");
    if (j->oa_refresh) {
        /* A rotation: the refresh token is spent, a new pair given. */
        if (sqlite3_prepare_v2(db, "SELECT id FROM app_installs WHERE refresh_hash=?1 AND app_key=?2 AND uninstalled_at_ms=0;",
                               -1, &st, NULL) == SQLITE_OK) {
            bind_hash(st, 1, j->oa_refresh);
            sqlite3_bind_text(st, 2, j->oa_client_id, -1, SQLITE_STATIC);
            if (sqlite3_step(st) == SQLITE_ROW) install = (uint64_t)sqlite3_column_int64(st, 0);
        }
        sqlite3_finalize(st);
        if (!install) {
            /* Or a person's: their user token's. */
            r = app_res(j, OCD_RES_APP_OAUTH);
            int rc = r ? access_user_refresh(db, j->oa_client_id, j->oa_refresh, r) : -1;
            if (rc == 0) return r;
            ocd_dbres_free(r);
            return access_refuse(j, rc == 1 ? "invalid_refresh_token" : "internal_error");
        }
    } else {
        /* The code, and a verifier or the client secret to show who exchanges it. */
        if (!j->oa_code || (!j->oa_verifier && !j->oa_client_secret)) return access_refuse(j, "invalid_arguments");
        uint64_t id = 0, until = 0;
        char *key = NULL, *redirect = NULL, *challenge = NULL;
        if (sqlite3_prepare_v2(db, "SELECT id, auth_code_until, app_key, redirect_uri, code_challenge, resource, approved_by,"
                                   " install_id, user_scope, user_only FROM oauth_approvals WHERE auth_code_hash=?1 AND status=3"
                                   " AND app_key<>'';",
                               -1, &st, NULL) == SQLITE_OK) {
            bind_hash(st, 1, j->oa_code);
            if (sqlite3_step(st) == SQLITE_ROW) {
                id = (uint64_t)sqlite3_column_int64(st, 0);
                until = (uint64_t)sqlite3_column_int64(st, 1);
                key = col_dup(st, 2); redirect = col_dup(st, 3); challenge = col_dup(st, 4); scopes = col_dup(st, 5);
                authed = (uint64_t)sqlite3_column_int64(st, 6);
                install = (uint64_t)sqlite3_column_int64(st, 7);
                user_scope = col_dup(st, 8);
                user_only = sqlite3_column_int(st, 9);
            }
        }
        sqlite3_finalize(st);
        if (!id) return access_refuse(j, "invalid_code");
        /* Single use: whatever happens next, this code is spent. */
        exec1(db, "UPDATE oauth_approvals SET auth_code_hash=NULL WHERE id=?1;", id);
        const char *e = NULL;
        if (dbw_now_ms() > until) e = "code_expired";
        else if (strcmp(key, j->oa_client_id) != 0) e = "invalid_client_id";
        /* Given, the address must be the one the code was made for; left out,
         * as the convention allows, it is that one. */
        else if (j->oa_redirect && strcmp(redirect, j->oa_redirect) != 0) e = "bad_redirect_uri";
        /* A challenge made is always met; none made was allowed only to an
         * app with a client secret, which was sent and checked above. */
        else if (challenge[0] ? !j->oa_verifier || !ocd_oauth_pkce_ok(j->oa_verifier, challenge) : !j->oa_client_secret)
            e = challenge[0] ? "invalid_code_verifier" : "invalid_arguments";
        free(key); free(redirect); free(challenge);
        if (e) { free(scopes); free(user_scope); return access_refuse(j, e); }
    }
    r = app_res(j, OCD_RES_APP_OAUTH);
    if (r && access_issue(db, install, scopes, user_scope, user_only, authed, r) != 0) {
        ocd_dbres_free(r);
        r = access_refuse(j, "internal_error");
    }
    free(scopes);
    free(user_scope);
    return r;
}

/* The apps acting as `user`: each install's name, the scopes they approved,
 * when, and when it was last used. */
static ocd_dbres *grant_rows(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = app_res(j, OCD_RES_APP_GRANTS);
    if (!r) return NULL;
    r->user_id = j->user_id;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT t.install_id, t.created_at_ms, t.last_used_at_ms, i.name, t.scopes FROM app_user_tokens t"
                               " JOIN app_installs i ON i.id=t.install_id WHERE t.user_id=?1 AND i.uninstalled_at_ms=0"
                               " ORDER BY i.name COLLATE NOCASE, t.install_id LIMIT ?2;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->user_id);
        sqlite3_bind_int(st, 2, OCW_APP_GRANTS_MAX);
        while (sqlite3_step(st) == SQLITE_ROW) {
            ocd_app_grant_row *g = realloc(r->app_grants, (r->n_app_grants + 1) * sizeof *g);
            if (!g) break;
            r->app_grants = g;
            ocd_app_grant_row *e = &g[r->n_app_grants++];
            memset(e, 0, sizeof *e);
            e->install_id = (uint64_t)sqlite3_column_int64(st, 0);
            e->granted_ms = (uint64_t)sqlite3_column_int64(st, 1);
            e->used_ms = (uint64_t)sqlite3_column_int64(st, 2);
            snprintf(e->app_name, sizeof e->app_name, "%s", (const char *)sqlite3_column_text(st, 3));
            snprintf(e->scopes, sizeof e->scopes, "%s", (const char *)sqlite3_column_text(st, 4));
        }
    }
    sqlite3_finalize(st);
    return r;
}

/* An app's icon, stored by the loop: an attachment of its bot's, in the
 * workspace's first channel as every attachment is in one, and its picture.
 * An avatar is read by everyone, and kept from the orphan sweep; the one it
 * replaces is not, and goes. Only a bot that is an app's takes one. */
static ocd_dbres *app_icon(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = app_res(j, OCD_RES_APPS);
    if (!r) return NULL;
    uint64_t bot = j->target_user_id;
    sqlite3_stmt *st = NULL;
    int ok = j->app_text && sqlite3_prepare_v2(db,
        "INSERT INTO attachments(channel_id, uploader_id, storage_key, filename, mime, size, sha256, created_at_ms)"
        " SELECT (SELECT MIN(id) FROM channels), u.id, ?2, 'icon.png', 'image/png', ?3, ?4, ?5 FROM users u"
        " JOIN app_installs a ON a.bot_user_id=u.id WHERE u.id=?1 AND u.kind='bot';", -1, &st, NULL) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)bot);
        sqlite3_bind_text(st, 2, j->app_text, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)j->app_pkg_len);
        sqlite3_bind_blob(st, 4, j->app_sha, (int)sizeof j->app_sha, SQLITE_STATIC);
        sqlite3_bind_int64(st, 5, (sqlite3_int64)dbw_now_ms());
        ok = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1;
    }
    sqlite3_finalize(st);
    if (!ok) { r->type = OCD_RES_OK; return r; }   /* no such bot any more: nothing to say */
    uint64_t aid = (uint64_t)sqlite3_last_insert_rowid(db);
    if (sqlite3_prepare_v2(db, "UPDATE users SET avatar_attachment_id=?2 WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)bot);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)aid);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    r->conn_id = 0;
    ocd_dbw_user_rows(db, bot, r);     /* its picture, for every roster */
    return r;
}

void ocd_dbw_app_home_opened(sqlite3 *db, uint64_t bot, uint64_t uid, const char *tab) {
    size_t n = 0;
    uint64_t *ids = ocd_dbw_owh_wanted(db, 0, "app_home_opened", &n), mine = 0;
    sqlite3_stmt *st = NULL;
    uint64_t install = 0, dm = 0;
    if (sqlite3_prepare_v2(db, "SELECT id FROM app_installs WHERE bot_user_id=?1 AND uninstalled_at_ms=0;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)bot);
        if (sqlite3_step(st) == SQLITE_ROW) install = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    for (size_t i = 0; install && i < n; i++)
        if (ids[i] == (install | OCD_OWH_APP)) mine = ids[i];
    free(ids);
    if (!mine) return;
    /* The DM of the two, when there is one: what its Messages tab shows. */
    char key[48];
    snprintf(key, sizeof key, "%llu,%llu", (unsigned long long)(uid < bot ? uid : bot), (unsigned long long)(uid < bot ? bot : uid));
    if (sqlite3_prepare_v2(db, "SELECT id FROM channels WHERE kind='dm' AND dm_key=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, key, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) dm = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    char ts[OCD_WEBAPI_TS_MAX];
    ocd_webapi_ts(ts, dbw_now_ms(), 0);
    owh_sb b = { 0 };
    ocd_dbw_sb_fmt(&b, "{\"type\":\"app_home_opened\",\"user\":\"U%llu\"", (unsigned long long)uid);
    if (dm) ocd_dbw_sb_fmt(&b, ",\"channel\":\"D%llu\"", (unsigned long long)dm);
    ocd_dbw_sb_str(&b, ",\"tab\":");
    ocd_dbw_sb_jstr(&b, tab && strcmp(tab, "messages") == 0 ? "messages" : "home");
    ocd_dbw_sb_fmt(&b, ",\"event_ts\":\"%s\"}", ts);
    if (!b.bad) ocd_dbw_owh_queue(db, &mine, 1, b.p);
    free(b.p);
}

ocd_dbres *ocd_dbw_process_app(sqlite3 *db, const ocd_job *j) {
    if (j->type == OCD_JOB_APP_OAUTH_ACCESS) return app_oauth_access(db, j);   /* a service, signed in as nobody */
    if (j->type == OCD_JOB_APP_ICON) return app_icon(db, j);                    /* the loop's, after an approval */
    if (j->type == OCD_JOB_APP_SOCK_TAKE) return ocd_dbw_process_app_sock_take(db, j);   /* the loop's */
    if (j->type == OCD_JOB_APP_COMMANDS_LIST) return ocd_dbw_app_commands_list(db, j);   /* anyone's */
    if (j->type == OCD_JOB_APP_RUN) return ocd_dbw_app_run(db, j);
    if (j->type == OCD_JOB_APP_RESPOND) return ocd_dbw_app_respond(db, j);
    if (j->type == OCD_JOB_APP_ACTION || j->type == OCD_JOB_APP_OPTIONS) return ocd_dbw_app_action(db, j);
    if (j->type == OCD_JOB_APP_VIEW_SUBMIT) return ocd_dbw_app_view_submit(db, j);
    if (j->type == OCD_JOB_APP_VIEW_ANSWER) return ocd_dbw_app_view_answer(db, j);
    if (j->type == OCD_JOB_APP_HOME) return ocd_dbw_app_home(db, j);
    if (j->type == OCD_JOB_APP_HOME_OPENED) {                                   /* anyone's, of any app */
        ocd_dbres *r = app_res(j, OCD_RES_OK);
        int own = ocd_dbw_owh_txn_begin(db);
        ocd_dbw_app_home_opened(db, j->target_user_id, j->user_id, j->app_text);
        ocd_dbw_owh_txn_end(db, own);
        return r;
    }
    if (j->type == OCD_JOB_APP_GRANTS) return grant_rows(db, j);                  /* a person's own */
    if (j->type == OCD_JOB_APP_GRANT_REVOKE) {
        if (j->app_install_id) ocd_dbw_user_tokens_revoke(db, j->app_install_id, j->user_id, j->user_id, "revoked");
        return grant_rows(db, j);
    }
    /* A request asking only a person's scopes, of an app installed here: any
     * person approves it for themself (APPS.md §9.2). */
    if ((j->type == OCD_JOB_APP_CODE_FIND || j->type == OCD_JOB_APP_CODE_DECIDE) && ocd_dbw_user_kind_is(db, j->user_id, "human") &&
        !ocd_dbw_user_disabled(db, j->user_id)) {
        char code[OCD_OAUTH_CODE_LEN + 1], *key = NULL;
        uint64_t id = 0;
        int user_only = 0;
        int waiting = oauth_waiting(db, j->app_text, code, &id, &key, NULL, &user_only) == 0;
        free(key);
        if (waiting && user_only) return j->type == OCD_JOB_APP_CODE_FIND ? app_code_find(db, j) : app_code_decide(db, j);
    }
    if (!ocd_dbw_actor_manages(db, j->user_id)) return app_refuse(j, OCW_ERR_FORBIDDEN, "only an owner or admin manages apps");
    char err[160];
    switch (j->type) {
    case OCD_JOB_APP_UPLOAD:    return app_upload(db, j);
    case OCD_JOB_APP_APPROVE:   return app_approve(db, j);
    case OCD_JOB_APP_DECLINE:   return app_decline(db, j);
    case OCD_JOB_APP_UNINSTALL: return app_uninstall(db, j);
    case OCD_JOB_APP_RUNTIME:   return app_runtime(db, j);
    case OCD_JOB_APP_CODE_FIND: return app_code_find(db, j);
    case OCD_JOB_APP_CODE_DECIDE: return app_code_decide(db, j);
    case OCD_JOB_APP_CLIENT_SECRET_ROTATE: return app_client_secret_rotate(db, j);
    case OCD_JOB_APP_LIST: {
        ocd_dbres *r = app_res(j, OCD_RES_APPS);
        if (r) app_rows(db, r);
        return r;
    }
    case OCD_JOB_APP_DELEGATE_ADD:
        if (ocd_dbw_app_delegate_add(db, j->user_id, j->app_text, dbw_now_ms(), err, sizeof err) < 0) return app_refuse(j, OCW_ERR_APP_REFUSED, err);
        return delegate_rows(db, j);
    case OCD_JOB_APP_DELEGATE_REMOVE:
        if (!j->app_text || ocd_dbw_app_delegate_remove(db, j->user_id, j->app_text) != 0)
            return app_refuse(j, OCW_ERR_APP_REFUSED, "there is no delegate key with that fingerprint");
        return delegate_rows(db, j);
    case OCD_JOB_APP_DELEGATE_LIST: return delegate_rows(db, j);
    default: return app_refuse(j, OCW_ERR_INTERNAL, NULL);
    }
}

ocd_dbres *ocd_dbw_app_list_res(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = app_res(j, OCD_RES_APPS);
    if (r) app_rows(db, r);
    return r;
}
