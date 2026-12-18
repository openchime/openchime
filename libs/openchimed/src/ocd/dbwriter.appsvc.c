/* The writer: an in-workspace app's platform services (docs/details/APPS.md
 * §10.4) -- its key-value store and its files, each under a quota; its
 * secrets, sealed under the factor key, set by owners and admins and never
 * shown again; when each schedule last ran, so a run missed while the daemon
 * was down runs once at start; the inbound webhook address it is given
 * (§11); and each person's connection to a provider its manifest names, the
 * tokens sealed. Also what the runtime loads (RT_LIST) and an app stopped
 * after its overruns (QUARANTINE).
 *
 * Every op names its install, which the loop knows from the runtime, never
 * from the app: an app reaches only its own. */

#include "ocd/dbwriter.priv.h"
#include "ocd/auth.h"           /* ocd_rand_bytes, ocd_sha256 */
#include "ocd/totp.h"           /* ocd_factor_seal_bytes */
#include "ocw/manifest.h"
#include "oct/json.h"

#include <ctype.h>
#include <mbedtls/base64.h>
#include <time.h>

static const char *col(sqlite3_stmt *st, int i) {
    const char *t = (const char *)sqlite3_column_text(st, i);
    return t ? t : "";
}

static ocd_dbres *svc_res(const ocd_job *j, int type) {
    ocd_dbres *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->type = type;
    r->conn_id = j->conn_id;
    r->app_on = j->app_on;
    r->app_install_id = j->app_install_id;
    return r;
}

/* The answer: `b` as built, or an error when it could not be. */
static ocd_dbres *svc_json(const ocd_job *j, owh_sb *b) {
    ocd_dbres *r = svc_res(j, OCD_RES_APP_SVC);
    if (!r) { free(b->p); return NULL; }
    if (b->bad || !b->p) { free(b->p); r->app_json = strdup("{\"ok\":false,\"error\":\"internal_error\"}"); }
    else r->app_json = b->p;
    return r;
}

static ocd_dbres *svc_err(const ocd_job *j, const char *error) {
    owh_sb b = { 0 };
    ocd_dbw_sb_str(&b, "{\"ok\":false,\"error\":");
    ocd_dbw_sb_jstr(&b, error);
    ocd_dbw_sb_str(&b, "}");
    return svc_json(j, &b);
}

static ocd_dbres *svc_ok(const ocd_job *j) {
    owh_sb b = { 0 };
    ocd_dbw_sb_str(&b, "{\"ok\":true}");
    return svc_json(j, &b);
}

static int exec_id(sqlite3 *db, const char *sql, uint64_t id) {
    sqlite3_stmt *st = NULL;
    int ok = sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK;
    if (ok) { sqlite3_bind_int64(st, 1, (sqlite3_int64)id); ok = sqlite3_step(st) == SQLITE_DONE; }
    sqlite3_finalize(st);
    return ok ? 0 : -1;
}

/* Install `install`'s manifest, parsed, if it is a live in-workspace app. 0, or -1. */
static int manifest_of(sqlite3 *db, uint64_t install, ocw_manifest *m, uint64_t *bot) {
    sqlite3_stmt *st = NULL;
    int rc = -1;
    if (sqlite3_prepare_v2(db, "SELECT manifest, bot_user_id FROM app_installs"
                               " WHERE id=?1 AND uninstalled_at_ms=0 AND type='in-workspace';", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)install);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const char *js = col(st, 0);
            if (bot) *bot = (uint64_t)sqlite3_column_int64(st, 1);
            rc = ocw_manifest_parse(js, strlen(js), m, NULL, 0) == 0 ? 0 : -1;
        }
    }
    sqlite3_finalize(st);
    return rc;
}

static int declares_secret(const ocw_manifest *m, const char *name) {
    for (int i = 0; name && i < m->n_secrets; i++) if (!strcmp(m->secrets[i].name, name)) return 1;
    return 0;
}

static const ocw_app_provider *provider_of(const ocw_manifest *m, const char *id) {
    for (int i = 0; id && i < m->n_providers; i++) if (!strcmp(m->providers[i].id, id)) return &m->providers[i];
    return NULL;
}

/* What a secret is sealed to: its install and its name, so a sealed value
 * moved to another install or name does not open. */
static size_t secret_ad(char *ad, size_t cap, uint64_t install, const char *name) {
    int n = snprintf(ad, cap, "app-secret:%llu:%s", (unsigned long long)install, name);
    return n > 0 && (size_t)n < cap ? (size_t)n : cap - 1;
}

static size_t link_ad(char *ad, size_t cap, uint64_t install, uint64_t user, const char *provider) {
    int n = snprintf(ad, cap, "app-link:%llu:%llu:%s", (unsigned long long)install, (unsigned long long)user, provider);
    return n > 0 && (size_t)n < cap ? (size_t)n : cap - 1;
}

/* Secret `name` of `install`, opened: heap, or NULL when it has no value or
 * does not open. */
static char *secret_open(ocd_dbwriter *w, uint64_t install, const char *name) {
    if (!w->have_factor_key) return NULL;
    sqlite3_stmt *st = NULL;
    char *out = NULL;
    if (sqlite3_prepare_v2(w->db, "SELECT sealed FROM app_secrets WHERE install_id=?1 AND name=?2;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)install);
        sqlite3_bind_text(st, 2, name, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) {
            int n = sqlite3_column_bytes(st, 0);
            if (n >= (int)OCD_SEAL_OVERHEAD && (out = calloc(1, (size_t)n - OCD_SEAL_OVERHEAD + 1))) {
                char ad[200];
                size_t adl = secret_ad(ad, sizeof ad, install, name);
                if (ocd_factor_open_bytes(w->factor_key, ad, adl, sqlite3_column_blob(st, 0), (size_t)n, (uint8_t *)out) != 0) {
                    free(out);
                    out = NULL;
                }
            }
        }
    }
    sqlite3_finalize(st);
    return out;
}

char *ocd_dbw_app_secrets_set(sqlite3 *db, uint64_t install) {
    owh_sb b = { 0 };
    sqlite3_stmt *st = NULL;
    ocd_dbw_sb_add(&b, "", 0);
    if (sqlite3_prepare_v2(db, "SELECT name FROM app_secrets WHERE install_id=?1 ORDER BY name;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)install);
        for (int k = 0; sqlite3_step(st) == SQLITE_ROW; k++) {
            if (k) ocd_dbw_sb_str(&b, " ");
            ocd_dbw_sb_str(&b, col(st, 0));
        }
    }
    sqlite3_finalize(st);
    if (b.bad) { free(b.p); return strdup(""); }
    return b.p ? b.p : strdup("");
}

/* A provider's client id and secret: the install's secrets named
 * `<PROVIDER>_CLIENT_ID` and `<PROVIDER>_CLIENT_SECRET`, the provider's id
 * in capitals with anything else an underscore. */
static void client_names(const char *provider, char id[96], char secret[96]) {
    char up[64];
    size_t i = 0;
    for (; provider[i] && i < sizeof up - 1; i++)
        up[i] = isalnum((unsigned char)provider[i]) ? (char)toupper((unsigned char)provider[i]) : '_';
    up[i] = '\0';
    snprintf(id, 96, "%s_CLIENT_ID", up);
    snprintf(secret, 96, "%s_CLIENT_SECRET", up);
}

/* ---- the key-value store ---------------------------------------------------- */

static ocd_dbres *kv(sqlite3 *db, const ocd_job *j) {
    const char *key = j->app_text ? j->app_text : "";
    size_t klen = strlen(key);
    owh_sb b = { 0 };
    sqlite3_stmt *st = NULL;
    if (j->app_on != OCD_APPSVC_KV_LIST && (klen == 0 || klen > OCD_APP_KV_KEY_MAX)) return svc_err(j, "invalid_key");
    switch (j->app_on) {
    case OCD_APPSVC_KV_GET:
        ocd_dbw_sb_str(&b, "{\"ok\":true,\"value\":");
        if (sqlite3_prepare_v2(db, "SELECT value FROM app_kv WHERE install_id=?1 AND key=?2;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_install_id);
            sqlite3_bind_text(st, 2, key, -1, SQLITE_STATIC);
            if (sqlite3_step(st) == SQLITE_ROW) ocd_dbw_sb_jstr(&b, col(st, 0));
            else ocd_dbw_sb_str(&b, "null");
        }
        sqlite3_finalize(st);
        ocd_dbw_sb_str(&b, "}");
        return svc_json(j, &b);
    case OCD_APPSVC_KV_SET: {
        size_t vlen = j->app_pkg_len;
        if (vlen > OCD_APP_KV_VALUE_MAX || memchr(j->app_pkg, '\0', vlen)) return svc_err(j, "invalid_value");
        sqlite3_int64 used = 0;
        if (sqlite3_prepare_v2(db, "SELECT COALESCE(SUM(length(CAST(key AS BLOB)) + length(CAST(value AS BLOB))),0) FROM app_kv"
                                   " WHERE install_id=?1 AND key<>?2;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_install_id);
            sqlite3_bind_text(st, 2, key, -1, SQLITE_STATIC);
            if (sqlite3_step(st) == SQLITE_ROW) used = sqlite3_column_int64(st, 0);
        }
        sqlite3_finalize(st);
        st = NULL;
        if ((uint64_t)used + klen + vlen > OCD_APP_KV_TOTAL_MAX) return svc_err(j, "quota_exceeded");
        int ok = sqlite3_prepare_v2(db, "INSERT INTO app_kv(install_id, key, value) VALUES(?1,?2,?3)"
                                        " ON CONFLICT(install_id, key) DO UPDATE SET value=excluded.value;", -1, &st, NULL) == SQLITE_OK;
        if (ok) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_install_id);
            sqlite3_bind_text(st, 2, key, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 3, vlen ? (const char *)j->app_pkg : "", (int)vlen, SQLITE_STATIC);
            ok = sqlite3_step(st) == SQLITE_DONE;
        }
        sqlite3_finalize(st);
        return ok ? svc_ok(j) : svc_err(j, "internal_error");
    }
    case OCD_APPSVC_KV_DELETE:
        if (sqlite3_prepare_v2(db, "DELETE FROM app_kv WHERE install_id=?1 AND key=?2;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_install_id);
            sqlite3_bind_text(st, 2, key, -1, SQLITE_STATIC);
            (void)sqlite3_step(st);
        }
        sqlite3_finalize(st);
        return svc_ok(j);
    default: {   /* KV_LIST: keys beginning with the prefix, in order */
        if (klen > OCD_APP_KV_KEY_MAX) return svc_err(j, "invalid_key");
        ocd_dbw_sb_str(&b, "{\"ok\":true,\"keys\":[");
        if (sqlite3_prepare_v2(db, "SELECT key FROM app_kv WHERE install_id=?1 AND substr(key,1,length(?2))=?2 ORDER BY key LIMIT ?3;",
                               -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_install_id);
            sqlite3_bind_text(st, 2, key, -1, SQLITE_STATIC);
            sqlite3_bind_int(st, 3, OCD_APP_LIST_MAX);
            for (int k = 0; sqlite3_step(st) == SQLITE_ROW; k++) {
                if (k) ocd_dbw_sb_str(&b, ",");
                ocd_dbw_sb_jstr(&b, col(st, 0));
            }
        }
        sqlite3_finalize(st);
        ocd_dbw_sb_str(&b, "]}");
        return svc_json(j, &b);
    }
    }
}

/* ---- files -------------------------------------------------------------------- */

static int file_name_ok(const char *n) {
    size_t len = n ? strlen(n) : 0;
    if (!len || len > OCD_APP_FILE_NAME_MAX) return 0;
    for (size_t i = 0; i < len; i++) if ((unsigned char)n[i] < 0x20) return 0;
    return 1;
}

static ocd_dbres *files(sqlite3 *db, const ocd_job *j) {
    const char *name = j->app_text ? j->app_text : "";
    owh_sb b = { 0 };
    sqlite3_stmt *st = NULL;
    if (j->app_on != OCD_APPSVC_FILE_LIST && !file_name_ok(name)) return svc_err(j, "invalid_name");
    switch (j->app_on) {
    case OCD_APPSVC_FILE_PUT: {
        if (j->app_pkg_len > OCD_APP_FILE_MAX) return svc_err(j, "file_too_large");
        sqlite3_int64 used = 0;
        if (sqlite3_prepare_v2(db, "SELECT COALESCE(SUM(length(data)),0) FROM app_data WHERE install_id=?1 AND name<>?2;",
                               -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_install_id);
            sqlite3_bind_text(st, 2, name, -1, SQLITE_STATIC);
            if (sqlite3_step(st) == SQLITE_ROW) used = sqlite3_column_int64(st, 0);
        }
        sqlite3_finalize(st);
        st = NULL;
        if ((uint64_t)used + j->app_pkg_len > OCD_APP_FILES_MAX) return svc_err(j, "quota_exceeded");
        int ok = sqlite3_prepare_v2(db, "INSERT INTO app_data(install_id, name, data, updated_at_ms) VALUES(?1,?2,?3,?4)"
                                        " ON CONFLICT(install_id, name) DO UPDATE SET data=excluded.data, updated_at_ms=excluded.updated_at_ms;",
                                    -1, &st, NULL) == SQLITE_OK;
        if (ok) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_install_id);
            sqlite3_bind_text(st, 2, name, -1, SQLITE_STATIC);
            sqlite3_bind_blob(st, 3, j->app_pkg_len ? j->app_pkg : (const uint8_t *)"", (int)j->app_pkg_len, SQLITE_STATIC);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)dbw_now_ms());
            ok = sqlite3_step(st) == SQLITE_DONE;
        }
        sqlite3_finalize(st);
        return ok ? svc_ok(j) : svc_err(j, "internal_error");
    }
    case OCD_APPSVC_FILE_GET: {
        ocd_dbres *r = NULL;
        if (sqlite3_prepare_v2(db, "SELECT data FROM app_data WHERE install_id=?1 AND name=?2;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_install_id);
            sqlite3_bind_text(st, 2, name, -1, SQLITE_STATIC);
            if (sqlite3_step(st) == SQLITE_ROW) {
                size_t n = (size_t)sqlite3_column_bytes(st, 0), olen = 0;
                size_t cap = 4 * ((n + 2) / 3) + 1;
                char *enc = malloc(cap);
                if (enc && mbedtls_base64_encode((unsigned char *)enc, cap, &olen, sqlite3_column_blob(st, 0), n) == 0) {
                    ocd_dbw_sb_fmt(&b, "{\"ok\":true,\"size\":%zu,\"data\":\"", n);
                    ocd_dbw_sb_add(&b, enc, olen);
                    ocd_dbw_sb_str(&b, "\"}");
                    r = svc_json(j, &b);
                }
                free(enc);
                if (!r) r = svc_err(j, "internal_error");
            }
        }
        sqlite3_finalize(st);
        return r ? r : svc_err(j, "file_not_found");
    }
    case OCD_APPSVC_FILE_DELETE:
        if (sqlite3_prepare_v2(db, "DELETE FROM app_data WHERE install_id=?1 AND name=?2;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_install_id);
            sqlite3_bind_text(st, 2, name, -1, SQLITE_STATIC);
            (void)sqlite3_step(st);
        }
        sqlite3_finalize(st);
        return svc_ok(j);
    default:   /* FILE_LIST */
        ocd_dbw_sb_str(&b, "{\"ok\":true,\"files\":[");
        if (sqlite3_prepare_v2(db, "SELECT name, length(data), updated_at_ms FROM app_data WHERE install_id=?1 ORDER BY name LIMIT ?2;",
                               -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_install_id);
            sqlite3_bind_int(st, 2, OCD_APP_LIST_MAX);
            for (int k = 0; sqlite3_step(st) == SQLITE_ROW; k++) {
                ocd_dbw_sb_str(&b, k ? ",{\"name\":" : "{\"name\":");
                ocd_dbw_sb_jstr(&b, col(st, 0));
                ocd_dbw_sb_fmt(&b, ",\"size\":%lld,\"updated\":%lld}", (long long)sqlite3_column_int64(st, 1),
                               (long long)(sqlite3_column_int64(st, 2) / 1000));
            }
        }
        sqlite3_finalize(st);
        ocd_dbw_sb_str(&b, "]}");
        return svc_json(j, &b);
    }
}

/* ---- secrets ------------------------------------------------------------------ */

static ocd_dbres *secret_get(ocd_dbwriter *w, const ocd_job *j) {
    ocw_manifest m;
    if (manifest_of(w->db, j->app_install_id, &m, NULL) != 0) return svc_err(j, "app_not_found");
    int declared = declares_secret(&m, j->app_text);
    ocw_manifest_free(&m);
    if (!declared) return svc_err(j, "unknown_secret");
    char *v = secret_open(w, j->app_install_id, j->app_text);
    if (!v) return svc_err(j, "secret_not_set");
    owh_sb b = { 0 };
    ocd_dbw_sb_str(&b, "{\"ok\":true,\"value\":");
    ocd_dbw_sb_jstr(&b, v);
    ocd_dbw_sb_str(&b, "}");
    memset(v, 0, strlen(v));
    free(v);
    return svc_json(j, &b);
}

/* An owner's or admin's: a secret's value set, or with an empty one removed. */
static ocd_dbres *secret_set(ocd_dbwriter *w, const ocd_job *j) {
    sqlite3 *db = w->db;
    ocw_manifest m;
    if (manifest_of(db, j->app_install_id, &m, NULL) != 0)
        return ocd_dbw_app_refuse_res(j, OCW_ERR_APP_REFUSED, "That app does not run here.");
    /* One it declares, or a provider's client id or secret: those the daemon
     * alone reads (§10.4), never the app. */
    int declared = declares_secret(&m, j->app_text);
    for (int i = 0; !declared && j->app_text && i < m.n_providers; i++) {
        char nid[96], nsec[96];
        client_names(m.providers[i].id, nid, nsec);
        declared = !strcmp(j->app_text, nid) || !strcmp(j->app_text, nsec);
    }
    ocw_manifest_free(&m);
    if (!declared) return ocd_dbw_app_refuse_res(j, OCW_ERR_APP_REFUSED, "The app does not ask for that secret.");
    if (j->app_pkg_len > OCD_APP_SECRET_MAX || memchr(j->app_pkg, '\0', j->app_pkg_len))
        return ocd_dbw_app_refuse_res(j, OCW_ERR_APP_REFUSED, "A secret is at most 4096 characters.");
    if (!w->have_factor_key) return ocd_dbw_app_refuse_res(j, OCW_ERR_APP_REFUSED, "Secrets cannot be kept: the factor key is missing.");
    sqlite3_stmt *st = NULL;
    int ok = 0;
    if (!j->app_pkg_len) {
        if (sqlite3_prepare_v2(db, "DELETE FROM app_secrets WHERE install_id=?1 AND name=?2;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_install_id);
            sqlite3_bind_text(st, 2, j->app_text, -1, SQLITE_STATIC);
            ok = sqlite3_step(st) == SQLITE_DONE;
        }
    } else {
        uint8_t *sealed = malloc(j->app_pkg_len + OCD_SEAL_OVERHEAD);
        char ad[200];
        size_t adl = secret_ad(ad, sizeof ad, j->app_install_id, j->app_text);
        if (sealed && ocd_factor_seal_bytes(w->factor_key, ad, adl, j->app_pkg, j->app_pkg_len, sealed) == 0 &&
            sqlite3_prepare_v2(db, "INSERT INTO app_secrets(install_id, name, sealed, set_by, set_at_ms) VALUES(?1,?2,?3,?4,?5)"
                                   " ON CONFLICT(install_id, name) DO UPDATE SET sealed=excluded.sealed, set_by=excluded.set_by,"
                                   " set_at_ms=excluded.set_at_ms;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_install_id);
            sqlite3_bind_text(st, 2, j->app_text, -1, SQLITE_STATIC);
            sqlite3_bind_blob(st, 3, sealed, (int)(j->app_pkg_len + OCD_SEAL_OVERHEAD), SQLITE_STATIC);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)j->user_id);
            sqlite3_bind_int64(st, 5, (sqlite3_int64)dbw_now_ms());
            ok = sqlite3_step(st) == SQLITE_DONE;
        }
        free(sealed);
    }
    sqlite3_finalize(st);
    if (!ok) return ocd_dbw_app_refuse_res(j, OCW_ERR_INTERNAL, NULL);
    /* The name, never the value. */
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, j->app_pkg_len ? "app.secret.set" : "app.secret.remove", j->user_id,
                        j->app_install_id, j->app_text, 1, NULL);
    return ocd_dbw_app_list_res(db, j);
}

/* ---- the inbound webhook address (§11) ------------------------------------------ */

static ocd_dbres *hook_rotate(sqlite3 *db, const ocd_job *j) {
    ocw_manifest m;
    if (manifest_of(db, j->app_install_id, &m, NULL) != 0)
        return ocd_dbw_app_refuse_res(j, OCW_ERR_APP_REFUSED, "That app does not run here.");
    int wants = m.inbound_webhook;
    ocw_manifest_free(&m);
    if (!wants) return ocd_dbw_app_refuse_res(j, OCW_ERR_APP_REFUSED, "The app does not take inbound webhooks.");
    uint8_t raw[24], hash[OCD_SHA256_LEN];
    char tok[2 * sizeof raw + 1];
    if (ocd_rand_bytes(raw, sizeof raw) != 0) return ocd_dbw_app_refuse_res(j, OCW_ERR_INTERNAL, NULL);
    for (size_t i = 0; i < sizeof raw; i++) snprintf(tok + 2 * i, 3, "%02x", raw[i]);
    ocd_sha256(tok, strlen(tok), hash);
    sqlite3_stmt *st = NULL;
    int ok = sqlite3_prepare_v2(db, "UPDATE app_installs SET hook_hash=?2 WHERE id=?1;", -1, &st, NULL) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_install_id);
        sqlite3_bind_blob(st, 2, hash, sizeof hash, SQLITE_STATIC);
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st);
    if (!ok) return ocd_dbw_app_refuse_res(j, OCW_ERR_INTERNAL, NULL);
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "app.hook.rotate", j->user_id, j->app_install_id, NULL, 1, NULL);
    ocd_dbres *r = svc_res(j, OCD_RES_APP_HOOK);
    if (!r) return NULL;
    char url[512];
    snprintf(url, sizeof url, "%s%s%s", j->wa_base ? j->wa_base : "", OCD_APP_HOOK_PREFIX, tok);
    r->app_redirect = strdup(url);
    memset(tok, 0, sizeof tok);
    return r;
}

static ocd_dbres *hook_find(sqlite3 *db, const ocd_job *j) {
    const char *tok = j->app_text ? j->app_text : "";
    uint8_t hash[OCD_SHA256_LEN];
    ocd_sha256(tok, strlen(tok), hash);
    sqlite3_stmt *st = NULL;
    uint64_t install = 0;
    if (sqlite3_prepare_v2(db, "SELECT id FROM app_installs WHERE hook_hash=?1 AND uninstalled_at_ms=0 AND type='in-workspace';",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_blob(st, 1, hash, sizeof hash, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) install = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    ocd_dbres *r = svc_res(j, OCD_RES_APP_SVC);
    if (r) {
        r->app_install_id = install;
        r->app_json = strdup(install ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"not_found\"}");
    }
    return r;
}

/* ---- a person's connection to a provider ------------------------------------- */

static void state_hash(const char *state, uint8_t out[OCD_SHA256_LEN]) { ocd_sha256(state, strlen(state), out); }

static ocd_dbres *link_url(sqlite3 *db, const ocd_job *j) {
    ocw_manifest m;
    if (manifest_of(db, j->app_install_id, &m, NULL) != 0) return svc_err(j, "app_not_found");
    int known = provider_of(&m, j->app_text) != NULL;
    ocw_manifest_free(&m);
    if (!known) return svc_err(j, "unknown_provider");
    sqlite3_stmt *st = NULL;
    int person = 0;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM users WHERE id=?1 AND kind='human' AND disabled=0;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->target_user_id);
        person = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    if (!person) return svc_err(j, "user_not_found");
    uint8_t raw[24], hash[OCD_SHA256_LEN];
    char state[2 * sizeof raw + 1];
    if (ocd_rand_bytes(raw, sizeof raw) != 0) return svc_err(j, "internal_error");
    for (size_t i = 0; i < sizeof raw; i++) snprintf(state + 2 * i, 3, "%02x", raw[i]);
    state_hash(state, hash);
    uint64_t now = dbw_now_ms();
    exec_id(db, "DELETE FROM app_link_states WHERE expires_at_ms < ?1;", now);
    st = NULL;
    int ok = sqlite3_prepare_v2(db, "INSERT INTO app_link_states(hash, install_id, user_id, provider, expires_at_ms) VALUES(?1,?2,?3,?4,?5);",
                                -1, &st, NULL) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_blob(st, 1, hash, sizeof hash, SQLITE_STATIC);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->app_install_id);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)j->target_user_id);
        sqlite3_bind_text(st, 4, j->app_text, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 5, (sqlite3_int64)(now + OCD_APP_LINK_STATE_MS));
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st);
    if (!ok) return svc_err(j, "internal_error");
    owh_sb b = { 0 };
    ocd_dbw_sb_str(&b, "{\"ok\":true,\"url\":\"");
    ocd_dbw_sb_str(&b, j->wa_base ? j->wa_base : "");
    ocd_dbw_sb_str(&b, OCD_APP_CONNECT_PREFIX);
    ocd_dbw_sb_str(&b, state);
    ocd_dbw_sb_str(&b, "\"}");
    return svc_json(j, &b);
}

/* What the provider's pages and its token address need, for install
 * `install`'s provider `pid`: into `b` after `{"ok":true`. 0, or -1 with why. */
static int provider_json(ocd_dbwriter *w, uint64_t install, const char *pid, owh_sb *b, const char **why) {
    ocw_manifest m;
    if (manifest_of(w->db, install, &m, NULL) != 0) { *why = "app_not_found"; return -1; }
    const ocw_app_provider *p = provider_of(&m, pid);
    if (!p) { ocw_manifest_free(&m); *why = "unknown_provider"; return -1; }
    char nid[96], nsec[96];
    client_names(pid, nid, nsec);
    char *cid = secret_open(w, install, nid), *csec = secret_open(w, install, nsec);
    int rc = 0;
    if (!cid || !csec) { *why = "provider_not_configured"; rc = -1; }
    else {
        ocd_dbw_sb_str(b, ",\"provider\":"); ocd_dbw_sb_jstr(b, p->id);
        ocd_dbw_sb_str(b, ",\"provider_name\":"); ocd_dbw_sb_jstr(b, p->name);
        ocd_dbw_sb_str(b, ",\"authorize_url\":"); ocd_dbw_sb_jstr(b, p->authorize_url);
        ocd_dbw_sb_str(b, ",\"token_url\":"); ocd_dbw_sb_jstr(b, p->token_url);
        ocd_dbw_sb_str(b, ",\"scopes\":"); ocd_dbw_sb_jstr(b, p->scopes ? p->scopes : "");
        ocd_dbw_sb_str(b, ",\"client_id\":"); ocd_dbw_sb_jstr(b, cid);
        ocd_dbw_sb_str(b, ",\"client_secret\":"); ocd_dbw_sb_jstr(b, csec);
        ocd_dbw_sb_str(b, ",\"app_name\":"); ocd_dbw_sb_jstr(b, m.name);
    }
    if (cid) { memset(cid, 0, strlen(cid)); free(cid); }
    if (csec) { memset(csec, 0, strlen(csec)); free(csec); }
    ocw_manifest_free(&m);
    return rc;
}

/* STATE_PEEK at the start (the state kept), STATE_TAKE on the return (spent). */
static ocd_dbres *state_use(ocd_dbwriter *w, const ocd_job *j) {
    uint8_t hash[OCD_SHA256_LEN];
    state_hash(j->app_text ? j->app_text : "", hash);
    sqlite3_stmt *st = NULL;
    uint64_t install = 0, user = 0;
    char provider[64] = "";
    if (sqlite3_prepare_v2(w->db, "SELECT install_id, user_id, provider FROM app_link_states WHERE hash=?1 AND expires_at_ms>=?2;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_blob(st, 1, hash, sizeof hash, SQLITE_STATIC);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)dbw_now_ms());
        if (sqlite3_step(st) == SQLITE_ROW) {
            install = (uint64_t)sqlite3_column_int64(st, 0);
            user = (uint64_t)sqlite3_column_int64(st, 1);
            snprintf(provider, sizeof provider, "%s", col(st, 2));
        }
    }
    sqlite3_finalize(st);
    if (j->app_on == OCD_APPSVC_STATE_TAKE) {
        st = NULL;
        if (sqlite3_prepare_v2(w->db, "DELETE FROM app_link_states WHERE hash=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_blob(st, 1, hash, sizeof hash, SQLITE_STATIC);
            (void)sqlite3_step(st);
        }
        sqlite3_finalize(st);
    }
    if (!install) return svc_err(j, "expired");
    owh_sb b = { 0 };
    const char *why = NULL;
    ocd_dbw_sb_fmt(&b, "{\"ok\":true,\"install\":%llu,\"user\":%llu", (unsigned long long)install, (unsigned long long)user);
    if (provider_json(w, install, provider, &b, &why) != 0) { free(b.p); return svc_err(j, why); }
    ocd_dbw_sb_str(&b, "}");
    ocd_dbres *r = svc_json(j, &b);
    if (r) { r->app_install_id = install; r->user_id = user; }
    return r;
}

/* The tokens a person's connection holds, opened, with what refreshing them
 * needs: for the runtime's worker, never the app. */
static ocd_dbres *link_get(ocd_dbwriter *w, const ocd_job *j) {
    if (!w->have_factor_key) return svc_err(j, "not_connected");
    sqlite3_stmt *st = NULL;
    char *tokens = NULL;
    if (sqlite3_prepare_v2(w->db, "SELECT sealed FROM app_links WHERE install_id=?1 AND user_id=?2 AND provider=?3;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_install_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->target_user_id);
        sqlite3_bind_text(st, 3, j->app_text ? j->app_text : "", -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) {
            int n = sqlite3_column_bytes(st, 0);
            if (n > (int)OCD_SEAL_OVERHEAD && (tokens = calloc(1, (size_t)n - OCD_SEAL_OVERHEAD + 1))) {
                char ad[200];
                size_t adl = link_ad(ad, sizeof ad, j->app_install_id, j->target_user_id, j->app_text);
                if (ocd_factor_open_bytes(w->factor_key, ad, adl, sqlite3_column_blob(st, 0), (size_t)n, (uint8_t *)tokens) != 0) {
                    free(tokens);
                    tokens = NULL;
                }
            }
        }
    }
    sqlite3_finalize(st);
    if (!tokens) return svc_err(j, "not_connected");
    owh_sb b = { 0 };
    const char *why = NULL;
    ocd_dbw_sb_str(&b, "{\"ok\":true,\"tokens\":");
    ocd_dbw_sb_str(&b, tokens);   /* JSON the worker stored */
    memset(tokens, 0, strlen(tokens));
    free(tokens);
    if (provider_json(w, j->app_install_id, j->app_text, &b, &why) != 0) { free(b.p); return svc_err(j, why); }
    ocd_dbw_sb_str(&b, "}");
    return svc_json(j, &b);
}

static ocd_dbres *link_store(ocd_dbwriter *w, const ocd_job *j) {
    if (!w->have_factor_key) return svc_err(j, "internal_error");
    size_t n = j->app_pkg_len;
    uint8_t *sealed = n ? malloc(n + OCD_SEAL_OVERHEAD) : NULL;
    char ad[200];
    size_t adl = link_ad(ad, sizeof ad, j->app_install_id, j->target_user_id, j->app_text ? j->app_text : "");
    if (!sealed || ocd_factor_seal_bytes(w->factor_key, ad, adl, j->app_pkg, n, sealed) != 0) { free(sealed); return svc_err(j, "internal_error"); }
    sqlite3_stmt *st = NULL;
    int existed = 0, ok = 0;
    if (sqlite3_prepare_v2(w->db, "SELECT 1 FROM app_links WHERE install_id=?1 AND user_id=?2 AND provider=?3;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_install_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->target_user_id);
        sqlite3_bind_text(st, 3, j->app_text, -1, SQLITE_STATIC);
        existed = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    st = NULL;
    if (sqlite3_prepare_v2(w->db, existed
            ? "UPDATE app_links SET sealed=?4 WHERE install_id=?1 AND user_id=?2 AND provider=?3;"
            : "INSERT INTO app_links(install_id, user_id, provider, sealed, connected_at_ms) VALUES(?1,?2,?3,?4,?5);",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_install_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->target_user_id);
        sqlite3_bind_text(st, 3, j->app_text, -1, SQLITE_STATIC);
        sqlite3_bind_blob(st, 4, sealed, (int)(n + OCD_SEAL_OVERHEAD), SQLITE_STATIC);
        if (!existed) sqlite3_bind_int64(st, 5, (sqlite3_int64)dbw_now_ms());
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st);
    free(sealed);
    if (!ok) return svc_err(j, "internal_error");
    if (!existed)
        ocd_dbw_audit_actor(w->db, OCD_AUDIT_SECURITY, "app.link.connect", j->target_user_id, j->app_install_id, j->app_text, 1, NULL);
    return svc_ok(j);
}

static ocd_dbres *links_list(sqlite3 *db, const ocd_job *j, int all) {
    ocd_dbres *r = svc_res(j, OCD_RES_APP_LINKS);
    if (!r) return NULL;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT l.install_id, l.user_id, l.connected_at_ms, l.provider, i.name, COALESCE(u.display_name,'')"
                               " FROM app_links l JOIN app_installs i ON i.id=l.install_id LEFT JOIN users u ON u.id=l.user_id"
                               " WHERE i.uninstalled_at_ms=0 AND (?1 OR l.user_id=?2)"
                               " ORDER BY i.name COLLATE NOCASE, l.provider, u.display_name COLLATE NOCASE LIMIT 512;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int(st, 1, all);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)j->user_id);
        while (sqlite3_step(st) == SQLITE_ROW) {
            ocd_app_link_row *g = realloc(r->app_links, (r->n_app_links + 1) * sizeof *g);
            if (!g) break;
            r->app_links = g;
            ocd_app_link_row *l = &r->app_links[r->n_app_links++];
            memset(l, 0, sizeof *l);
            l->install_id = (uint64_t)sqlite3_column_int64(st, 0);
            l->user_id = (uint64_t)sqlite3_column_int64(st, 1);
            l->at_ms = (uint64_t)sqlite3_column_int64(st, 2);
            snprintf(l->provider, sizeof l->provider, "%s", col(st, 3));
            snprintf(l->app_name, sizeof l->app_name, "%s", col(st, 4));
            snprintf(l->user_name, sizeof l->user_name, "%s", col(st, 5));
        }
    }
    sqlite3_finalize(st);
    r->app_on = (uint8_t)all;
    return r;
}

static ocd_dbres *link_revoke(sqlite3 *db, const ocd_job *j) {
    uint64_t who = j->target_user_id ? j->target_user_id : j->user_id;
    int admin = ocd_dbw_actor_manages(db, j->user_id);
    if (who != j->user_id && !admin) return ocd_dbw_app_refuse_res(j, OCW_ERR_FORBIDDEN, "Only an owner or admin ends someone else's connection.");
    sqlite3_stmt *st = NULL;
    int gone = 0;
    if (sqlite3_prepare_v2(db, "DELETE FROM app_links WHERE install_id=?1 AND user_id=?2 AND provider=?3;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_install_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)who);
        sqlite3_bind_text(st, 3, j->app_text ? j->app_text : "", -1, SQLITE_STATIC);
        gone = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) > 0;
    }
    sqlite3_finalize(st);
    if (gone)
        ocd_dbw_audit_actor(db, who == j->user_id ? OCD_AUDIT_SECURITY : OCD_AUDIT_ADMIN, "app.link.revoke", j->user_id,
                            j->app_install_id, j->app_text, 1, NULL);
    return links_list(db, j, admin && j->app_on);
}

/* ---- the runtime's apps, its schedules, its quarantine ----------------------- */

static ocd_dbres *rt_list(sqlite3 *db, const ocd_job *j) {
    ocd_dbres *r = svc_res(j, OCD_RES_APP_SVC);
    if (!r) return NULL;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT i.id, i.bot_user_id, i.runtime_enabled, i.quarantined_at_ms>0, i.name, i.scopes, i.manifest, hex(i.package_digest),"
            "       (SELECT t.id FROM principal_tokens t WHERE t.user_id=i.bot_user_id AND t.purpose='bot' ORDER BY t.id LIMIT 1)"
            " FROM app_installs i WHERE i.uninstalled_at_ms=0 AND i.type='in-workspace' ORDER BY i.id;", -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            ocd_apprt_row *g = realloc(r->rt_rows, (r->n_rt_rows + 1) * sizeof *g);
            if (!g) break;
            r->rt_rows = g;
            ocd_apprt_row *a = &r->rt_rows[r->n_rt_rows];
            memset(a, 0, sizeof *a);
            a->install = (uint64_t)sqlite3_column_int64(st, 0);
            a->bot_user_id = (uint64_t)sqlite3_column_int64(st, 1);
            a->runtime_on = (uint8_t)sqlite3_column_int(st, 2);
            a->quarantined = (uint8_t)sqlite3_column_int(st, 3);
            a->name = strdup(col(st, 4));
            a->scopes = strdup(col(st, 5));
            a->manifest = strdup(col(st, 6));
            snprintf(a->digest, sizeof a->digest, "%s", col(st, 7));
            a->token_id = (uint64_t)sqlite3_column_int64(st, 8);
            ocw_manifest m;
            if (ocw_manifest_parse(a->manifest, strlen(a->manifest), &m, NULL, 0) == 0) {
                a->entry = strdup(m.entry ? m.entry : "");
                ocw_manifest_free(&m);
            }
            sqlite3_stmt *f = NULL;
            if (a->entry && sqlite3_prepare_v2(db, "SELECT data FROM app_files WHERE install_id=?1 AND name=?2;", -1, &f, NULL) == SQLITE_OK) {
                sqlite3_bind_int64(f, 1, (sqlite3_int64)a->install);
                sqlite3_bind_text(f, 2, a->entry, -1, SQLITE_STATIC);
                if (sqlite3_step(f) == SQLITE_ROW) {
                    size_t n = (size_t)sqlite3_column_bytes(f, 0);
                    if ((a->source = malloc(n + 1))) {
                        memcpy(a->source, sqlite3_column_blob(f, 0), n);
                        a->source[n] = '\0';
                        a->source_len = n;
                    }
                }
            }
            sqlite3_finalize(f);
            r->n_rt_rows++;
        }
    }
    sqlite3_finalize(st);
    return r;
}

/* ---- calendar expressions ------------------------------------------------------- */

/* Whether `v` is in one field of an expression: `*`, a number, a range, a
 * list, any of them with a step. The expression was checked at install
 * (ocw_cron_valid). */
static int cron_field(const char *f, size_t n, int v, int lo, int hi) {
    char buf[64];
    if (n >= sizeof buf) return 0;
    memcpy(buf, f, n);
    buf[n] = '\0';
    for (char *save = NULL, *part = strtok_r(buf, ",", &save); part; part = strtok_r(NULL, ",", &save)) {
        int step = 1, a = lo, b = hi;
        char *slash = strchr(part, '/');
        if (slash) { *slash = '\0'; step = atoi(slash + 1); if (step < 1) step = 1; }
        if (strcmp(part, "*") != 0) {
            char *dash = strchr(part, '-');
            a = atoi(part);
            b = dash ? atoi(dash + 1) : slash ? hi : a;
        }
        if (v >= a && v <= b && (v - a) % step == 0) return 1;
    }
    return 0;
}

/* Whether the minute `t` (local time) matches `expr`: minute hour day month
 * weekday, with day and weekday either matching when both are restricted,
 * as cron has it; weekday 7 is Sunday too. */
static int cron_match(const char *expr, const struct tm *t) {
    const char *f[5];
    size_t n[5];
    const char *p = expr;
    for (int i = 0; i < 5; i++) {
        while (*p == ' ') p++;
        f[i] = p;
        n[i] = strcspn(p, " ");
        if (!n[i]) return 0;
        p += n[i];
    }
    if (!cron_field(f[0], n[0], t->tm_min, 0, 59) || !cron_field(f[1], n[1], t->tm_hour, 0, 23) ||
        !cron_field(f[3], n[3], t->tm_mon + 1, 1, 12)) return 0;
    int dom_any = n[2] == 1 && f[2][0] == '*', dow_any = n[4] == 1 && f[4][0] == '*';
    int dom = cron_field(f[2], n[2], t->tm_mday, 1, 31);
    int dow = cron_field(f[4], n[4], t->tm_wday, 0, 7) || (t->tm_wday == 0 && cron_field(f[4], n[4], 7, 0, 7));
    if (dom_any || dow_any) return dom && dow;
    return dom || dow;
}

int ocd_app_cron_due(const char *expr, uint64_t last_ms, uint64_t now_ms) {
    if (!expr || now_ms <= last_ms) return 0;
    /* Each minute after the last run, up to now: a year back at most. */
    uint64_t from = (last_ms / 60000 + 1) * 60000;
    if (now_ms - from > 366ull * 24 * 3600 * 1000) from = (now_ms / 60000 - 366ull * 24 * 60) * 60000;
    for (uint64_t m = from; m <= now_ms; m += 60000) {
        time_t s = (time_t)(m / 1000);
        struct tm tm;
        if (!localtime_r(&s, &tm)) return 0;
        if (cron_match(expr, &tm)) return 1;
    }
    return 0;
}

/* The schedules due now, each marked run; one seen the first time starts
 * from now. [{"install":N,"name":"..."}, ...] */
static ocd_dbres *sched_due(sqlite3 *db, const ocd_job *j) {
    uint64_t now = dbw_now_ms();
    owh_sb b = { 0 };
    ocd_dbw_sb_str(&b, "[");
    int k = 0;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT id, manifest FROM app_installs WHERE uninstalled_at_ms=0 AND type='in-workspace'"
                               " AND runtime_enabled=1 AND quarantined_at_ms=0 ORDER BY id;", -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            uint64_t install = (uint64_t)sqlite3_column_int64(st, 0);
            const char *js = col(st, 1);
            ocw_manifest m;
            if (ocw_manifest_parse(js, strlen(js), &m, NULL, 0) != 0) continue;
            for (int i = 0; i < m.n_schedules; i++) {
                const ocw_app_schedule *s = &m.schedules[i];
                sqlite3_stmt *q = NULL;
                uint64_t last = 0;
                int seen = 0;
                if (sqlite3_prepare_v2(db, "SELECT last_run_ms FROM app_schedules WHERE install_id=?1 AND name=?2;", -1, &q, NULL) == SQLITE_OK) {
                    sqlite3_bind_int64(q, 1, (sqlite3_int64)install);
                    sqlite3_bind_text(q, 2, s->name, -1, SQLITE_STATIC);
                    if (sqlite3_step(q) == SQLITE_ROW) { last = (uint64_t)sqlite3_column_int64(q, 0); seen = 1; }
                }
                sqlite3_finalize(q);
                int due = seen && (s->every_s ? now >= last + (uint64_t)s->every_s * 1000 : ocd_app_cron_due(s->cron, last, now));
                if (!seen || due) {
                    q = NULL;
                    if (sqlite3_prepare_v2(db, "INSERT INTO app_schedules(install_id, name, last_run_ms) VALUES(?1,?2,?3)"
                                               " ON CONFLICT(install_id, name) DO UPDATE SET last_run_ms=excluded.last_run_ms;",
                                           -1, &q, NULL) == SQLITE_OK) {
                        sqlite3_bind_int64(q, 1, (sqlite3_int64)install);
                        sqlite3_bind_text(q, 2, s->name, -1, SQLITE_STATIC);
                        sqlite3_bind_int64(q, 3, (sqlite3_int64)now);
                        (void)sqlite3_step(q);
                    }
                    sqlite3_finalize(q);
                }
                if (due) {
                    ocd_dbw_sb_fmt(&b, "%s{\"install\":%llu,\"name\":", k++ ? "," : "", (unsigned long long)install);
                    ocd_dbw_sb_jstr(&b, s->name);
                    ocd_dbw_sb_str(&b, "}");
                }
            }
            ocw_manifest_free(&m);
        }
    }
    sqlite3_finalize(st);
    ocd_dbw_sb_str(&b, "]");
    return svc_json(j, &b);
}

/* Stopped after its overruns (APPS.md §10.2): off until an owner or admin
 * turns it on again, audited; the answer names who to tell. */
static ocd_dbres *quarantine(sqlite3 *db, const ocd_job *j) {
    uint64_t now = dbw_now_ms();
    sqlite3_stmt *st = NULL;
    int ok = sqlite3_prepare_v2(db, "UPDATE app_installs SET quarantined_at_ms=?2, runtime_enabled=0"
                                    " WHERE id=?1 AND uninstalled_at_ms=0 AND type='in-workspace' AND quarantined_at_ms=0;",
                                -1, &st, NULL) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_install_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)now);
        ok = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) > 0;
    }
    sqlite3_finalize(st);
    if (!ok) return svc_err(j, "not_found");
    ocd_dbw_audit_actor(db, OCD_AUDIT_ADMIN, "app.quarantined", 0, j->app_install_id, j->app_text, 1, NULL);
    owh_sb b = { 0 };
    st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT bot_user_id, name FROM app_installs WHERE id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)j->app_install_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            ocd_dbw_sb_fmt(&b, "{\"ok\":true,\"bot\":%lld,\"name\":", (long long)sqlite3_column_int64(st, 0));
            ocd_dbw_sb_jstr(&b, col(st, 1));
        }
    }
    sqlite3_finalize(st);
    if (!b.p) return svc_err(j, "not_found");
    ocd_dbw_sb_str(&b, ",\"admins\":[");
    st = NULL;
    int k = 0;
    if (sqlite3_prepare_v2(db, "SELECT id FROM users WHERE role IN ('owner','admin') AND kind='human' AND disabled=0 ORDER BY id LIMIT 64;",
                           -1, &st, NULL) == SQLITE_OK)
        while (sqlite3_step(st) == SQLITE_ROW) ocd_dbw_sb_fmt(&b, "%s%lld", k++ ? "," : "", (long long)sqlite3_column_int64(st, 0));
    sqlite3_finalize(st);
    ocd_dbw_sb_str(&b, "]}");
    return svc_json(j, &b);
}

/* ---- the entry ---------------------------------------------------------------- */

ocd_dbres *ocd_dbw_process_appsvc(ocd_dbwriter *w, const ocd_job *j) {
    sqlite3 *db = w->db;
    switch (j->type) {
    case OCD_JOB_APP_SECRET_SET:
    case OCD_JOB_APP_HOOK_ROTATE:
        if (!ocd_dbw_actor_manages(db, j->user_id))
            return ocd_dbw_app_refuse_res(j, OCW_ERR_FORBIDDEN, "only an owner or admin manages apps");
        return j->type == OCD_JOB_APP_SECRET_SET ? secret_set(w, j) : hook_rotate(db, j);
    case OCD_JOB_APP_LINKS:
        return links_list(db, j, j->app_on && ocd_dbw_actor_manages(db, j->user_id));
    case OCD_JOB_APP_LINK_REVOKE:
        return link_revoke(db, j);
    default:
        break;
    }
    switch (j->app_on) {
    case OCD_APPSVC_KV_GET: case OCD_APPSVC_KV_SET: case OCD_APPSVC_KV_DELETE: case OCD_APPSVC_KV_LIST:
        return kv(db, j);
    case OCD_APPSVC_FILE_PUT: case OCD_APPSVC_FILE_GET: case OCD_APPSVC_FILE_DELETE: case OCD_APPSVC_FILE_LIST:
        return files(db, j);
    case OCD_APPSVC_SECRET_GET:  return secret_get(w, j);
    case OCD_APPSVC_LINK_URL:    return link_url(db, j);
    case OCD_APPSVC_LINK_GET:    return link_get(w, j);
    case OCD_APPSVC_LINK_STORE:  return link_store(w, j);
    case OCD_APPSVC_STATE_PEEK:
    case OCD_APPSVC_STATE_TAKE:  return state_use(w, j);
    case OCD_APPSVC_HOOK_FIND:   return hook_find(db, j);
    case OCD_APPSVC_RT_LIST:     return rt_list(db, j);
    case OCD_APPSVC_SCHED_DUE:   return sched_due(db, j);
    case OCD_APPSVC_QUARANTINE:  return quarantine(db, j);
    default:                     return svc_err(j, "unknown_method");
    }
}
