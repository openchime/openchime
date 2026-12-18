/* The configuration loader (libs/openchimed/src/ocd/config.c) against the registry
 * (libs/openchimed/src/ocd/config.table.c): strict parsing, ranges, unknown and removed names,
 * the cross-row rules, the storage policy it derives, the mode and the development rows, the
 * EnvironmentFile, and the registry's own consistency (every default parses). */
#include "ocd/config.h"
#include "ocd/config.priv.h"
#include "ocw/protocol.h"
#include "check.h"
#include "testenv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Load with `name=value` set, into `err`. Returns the loader's status. */
static int load_with(const char *name, const char *value, char *err, size_t cap) {
    setenv(name, value, 1);
    err[0] = '\0';
    int rc = ocd_config_load(err, cap);
    unsetenv(name);
    return rc;
}

/* Refused, for `kind`, naming `name` -- and `other`, where the refusal is
 * about a second variable (NULL: none checked). What is checked is the
 * loader's fault (config.h), never the sentence, which is the operator's. */
static void refuses_as(const char *name, const char *value, ocd_cfg_fault_kind kind, const char *other) {
    char err[512];
    int rc = load_with(name, value, err, sizeof err);
    const ocd_cfg_fault *f = ocd_config_fault();
    CHECK(rc != 0);
    if (rc == 0) printf("    %s=%s was accepted\n", name, value);
    CHECK(f->kind == kind && strcmp(f->name, name) == 0);
    if (other) CHECK(strcmp(f->other, other) == 0);
    if (rc != 0 && (f->kind != kind || strcmp(f->name, name) != 0))
        printf("    %s=%s: fault %d on %s, wanted %d (%s)\n", name, value, (int)f->kind, f->name, (int)kind, err);
    CHECK(err[0] != '\0' && strstr(err, name) != NULL);   /* the operator's line names the variable */
}

/* A name that is no longer read, its line naming what replaced it where a
 * variable did (`instead`, NULL: none). */
static void refuses_removed(const char *name, const char *value, const char *instead) {
    char err[512];
    refuses_as(name, value, OCD_CFGF_REMOVED, NULL);
    load_with(name, value, err, sizeof err);
    if (instead) CHECK(strstr(err, instead) != NULL);
}

/* The value itself refused. */
static void refuses(const char *name, const char *value) { refuses_as(name, value, OCD_CFGF_BAD_VALUE, NULL); }

static void accepts(const char *name, const char *value) {
    char err[512];
    int rc = load_with(name, value, err, sizeof err);
    CHECK(rc == 0 && ocd_config_fault()->kind == OCD_CFGF_OK);
    if (rc != 0) printf("    %s=%s was refused: %s\n", name, value, err);
}

static void test_numbers(void) {
    refuses("OPENCHIME_PORT", "abc");
    refuses("OPENCHIME_PORT", "12x");
    refuses("OPENCHIME_PORT", " 8443");
    refuses("OPENCHIME_PORT", "-1");
    refuses("OPENCHIME_PORT", "70000");
    refuses("OPENCHIME_PORT", "0");
    accepts("OPENCHIME_PORT", "8443");
    accepts("OPENCHIME_PORT", "");                 /* empty is unset: the default */
    CHECK(ocd_config_get()->proto_port == 8443);
    /* The health port: 0 is no listener, not an ephemeral one. */
    accepts("OPENCHIME_HEALTH_PORT", "0");
    CHECK(ocd_config_get()->health_port == 0);
    refuses("OPENCHIME_HEALTH_PORT", "65536");
    refuses("OPENCHIME_DEV_CALL_MAX", "1");
    refuses("OPENCHIME_DEV_FILE_PAGE", "0");
}

/* OPENCHIME_SIDEBAR_FOLDER_<n> (REQ-234): kept by its number; no name, a name
 * over 32 bytes, no channels or more than 64 refused; a number past 16 is not a
 * setting at all. */
static void test_sidebar_folders(void) {
    accepts("OPENCHIME_SIDEBAR_FOLDER_3", "Engineering: #builds #deploys");
    CHECK(!strcmp(ocd_config_get()->sidebar_folder[2], "Engineering: #builds #deploys") && !ocd_config_get()->sidebar_folder[0][0]);
    refuses("OPENCHIME_SIDEBAR_FOLDER_1", ": #builds");
    refuses("OPENCHIME_SIDEBAR_FOLDER_1", "Engineering #builds");
    refuses("OPENCHIME_SIDEBAR_FOLDER_1", "Engineering:");
    refuses("OPENCHIME_SIDEBAR_FOLDER_1", "A folder whose name runs past thirty-two bytes: #a");
    char many[1200];
    size_t at = (size_t)snprintf(many, sizeof many, "Big:");
    for (int i = 0; i < 65; i++) at += (size_t)snprintf(many + at, sizeof many - at, " #c%d", i);
    refuses("OPENCHIME_SIDEBAR_FOLDER_1", many);              /* 65 */
    at = (size_t)snprintf(many, sizeof many, "Big:");
    for (int i = 0; i < 64; i++) at += (size_t)snprintf(many + at, sizeof many - at, " #c%d", i);
    accepts("OPENCHIME_SIDEBAR_FOLDER_16", many);              /* 64 */
    refuses_as("OPENCHIME_SIDEBAR_FOLDER_17", "Seventeen: #a", OCD_CFGF_UNKNOWN, NULL);   /* sixteen at most */
}

static void test_bools_and_enums(void) {
    accepts("OPENCHIME_TTS", "0");       CHECK(ocd_config_get()->tts.enabled == 0);
    accepts("OPENCHIME_TTS", "off");     CHECK(ocd_config_get()->tts.enabled == 0);
    accepts("OPENCHIME_TTS", "false");   CHECK(ocd_config_get()->tts.enabled == 0);
    accepts("OPENCHIME_STT", "yes");     CHECK(ocd_config_get()->stt.enabled == 1);
    refuses("OPENCHIME_TTS", "2");
    refuses("OPENCHIME_TTS", "maybe");
    refuses("OPENCHIME_MFA", "Required");   /* case matters */
    accepts("OPENCHIME_MFA", "required");
    CHECK(ocd_config_get()->local_mfa == 2);
    accepts("OPENCHIME_MFA", "off");
    CHECK(ocd_config_get()->local_mfa == 0);
    refuses("OPENCHIME_INVITE_MAIL", "yes");       /* an enum, not a bool */
}

static void test_unknown_and_removed(void) {
    char err[512];
    /* A name that is no row is refused, with the nearest row's name. */
    refuses_as("OPENCHIME_PORTT", "1", OCD_CFGF_UNKNOWN, "OPENCHIME_PORT");
    CHECK(load_with("OPENCHIME_PORTT", "1", err, sizeof err) != 0 && strstr(err, "OPENCHIME_PORT") != NULL);
    refuses_as("OPENCHIME_SOMETHING_ELSE", "1", OCD_CFGF_UNKNOWN, NULL);
    /* Every name that was a setting is refused as removed, its line naming
     * the variable that replaced it, where one did. */
    refuses_removed("OPENCHIME_DEPLOYMENT_MODE", "managed", "OPENCHIME_MANAGED_TICKET");
    refuses_removed("OPENCHIME_PROTO_PORT", "8443", "OPENCHIME_PORT");
    refuses_removed("OPENCHIME_DB_PATH", "/x/db", "OPENCHIME_DATA_DIR");
    refuses_removed("OPENCHIME_AUTH_MODE", "local", "OPENCHIME_AUTH");
    refuses_removed("OPENCHIME_OIDC_ISSUER", "https://x", "OPENCHIME_ENROLL_URL");
    refuses_removed("OPENCHIME_S3_ENDPOINT", "s3.example", "OPENCHIME_S3=");
    refuses_removed("OPENCHIME_SESSION_DAYS", "7", NULL);
    refuses_removed("OPENCHIME_TEST_PASSWORD_AUTH", "1", NULL);
    refuses_removed("OPENCHIME_DEMO_PASSWORD_FRAMES", "on", NULL);
    refuses_removed("OPENCHIME_RECOVER_MB", "5", NULL);
    /* Every removed name is refused as removed, none as unknown. */
    for (const ocd_cfg_removed *x = ocd_cfg_removed_table; x->name; x++) {
        CHECK(load_with(x->name, "1", err, sizeof err) != 0 && ocd_config_fault()->kind == OCD_CFGF_REMOVED &&
              strcmp(ocd_config_fault()->name, x->name) == 0);
    }
    /* An empty unknown name is not set, so it is not an error. */
    accepts("OPENCHIME_PORTT", "");
}

static void test_structured(void) {
    /* OPENCHIME_TLS. */
    refuses("OPENCHIME_TLS", "acme");
    refuses("OPENCHIME_TLS", "acme:");
    refuses("OPENCHIME_TLS", "letsencrypt");
    refuses("OPENCHIME_TLS", "acme:a;colour=blue");
    refuses("OPENCHIME_TLS", "acme:a;email");
    refuses("OPENCHIME_TLS", "acme:a;directory=http://ca");
    refuses("OPENCHIME_TLS", "acme:a b");
    refuses("OPENCHIME_TLS", "file");    /* /data/cert.pem is not here */
    refuses_as("OPENCHIME_TLS", "central", OCD_CFGF_NEEDS, "OPENCHIME_ENROLL_URL");
    accepts("OPENCHIME_TLS", "acme:chat.example.com,www.example.com;email=ops@example.com;directory=https://ca.internal/dir");
    CHECK(ocd_config_get()->tls_src.source == OCD_TLS_SRC_ACME);
    CHECK(!strcmp(ocd_config_get()->tls_src.names, "chat.example.com,www.example.com"));
    CHECK(!strcmp(ocd_config_get()->tls_src.email, "ops@example.com"));
    CHECK(!strcmp(ocd_config_get()->tls_src.directory, "https://ca.internal/dir"));
    accepts("OPENCHIME_TLS", "acme:chat.example.com");
    CHECK(ocd_config_get()->tls_src.email == NULL);
    CHECK(strstr(ocd_config_get()->tls_src.directory, "letsencrypt") != NULL);
    accepts("OPENCHIME_TLS", "self");
    CHECK(ocd_config_get()->tls_src.source == OCD_TLS_SRC_SELF && ocd_config_get()->tls_src.names == NULL);

    /* OPENCHIME_S3: one URL, everything in it; the message never echoes it. */
    char err[512];
    refuses("OPENCHIME_S3", "s3://minio.local/bucket");
    CHECK(load_with("OPENCHIME_S3", "s3://minio.local/bucket", err, sizeof err) != 0);
    CHECK(strstr(err, "OPENCHIME_S3") && !strstr(err, "minio.local"));   /* named, the URL not echoed */
    refuses("OPENCHIME_S3", "https://k:s@h/b");
    refuses("OPENCHIME_S3", "s3://k:s@h");                 /* no bucket */
    refuses("OPENCHIME_S3", "s3://k:s@h/");
    refuses("OPENCHIME_S3", "s3://k:s@h/b/");               /* a prefix, if given, is not empty */
    refuses("OPENCHIME_S3", "s3://k:s@h/b//c");
    refuses("OPENCHIME_S3", "s3://k:s@h/b/c d");
    refuses("OPENCHIME_S3", "s3://k:s@/b");
    refuses("OPENCHIME_S3", "s3://k:@h/b");
    refuses("OPENCHIME_S3", "s3://k:s@h/b?colour=blue");
    refuses("OPENCHIME_S3", "s3://k%zz:s@h/b");
    accepts("OPENCHIME_S3", "s3://AKID:se%2Fcret%2Bx@minio.local:9000/bucket?region=eu-west-1");
    CHECK(!strcmp(ocd_config_get()->s3.endpoint, "https://minio.local:9000"));
    CHECK(!strcmp(ocd_config_get()->s3.bucket, "bucket"));
    CHECK(!strcmp(ocd_config_get()->s3.access_key, "AKID"));
    CHECK(!strcmp(ocd_config_get()->s3.secret_key, "se/cret+x"));
    CHECK(!strcmp(ocd_config_get()->s3.region, "eu-west-1"));
    accepts("OPENCHIME_S3", "http+s3://k:s@127.0.0.1:9000/b");
    CHECK(!strcmp(ocd_config_get()->s3.endpoint, "http://127.0.0.1:9000"));
    CHECK(!strcmp(ocd_config_get()->s3.region, "us-east-1"));       /* the default */
    /* A prefix after the bucket: the keys go under it (ARCH-70). */
    accepts("OPENCHIME_S3", "s3://k:s@h/b/p/q/2?region=auto");
    CHECK(!strcmp(ocd_config_get()->s3.bucket, "b"));
    CHECK(ocd_config_get()->s3.prefix && !strcmp(ocd_config_get()->s3.prefix, "p/q/2"));
    CHECK(!strcmp(ocd_config_get()->s3.region, "auto"));
    accepts("OPENCHIME_S3", "s3://k:s@h/b");
    CHECK(ocd_config_get()->s3.prefix == NULL);
    accepts("OPENCHIME_S3", "");
    CHECK(ocd_config_get()->s3.endpoint == NULL);                   /* local disk */

    /* OPENCHIME_S3_FILE: the same URL from a file, a trailing newline ignored. */
    {
        char dir[512], path[600];
        CHECK(oc_test_mkdtemp("s3file", dir, sizeof dir) == 0);
        snprintf(path, sizeof path, "%s/s3", dir);
        FILE *f = fopen(path, "w");
        CHECK(f != NULL);
        if (f) { fputs("s3://AK:S%2FK@h:9000/b/p/q/1?region=auto\n", f); fclose(f); }
        accepts("OPENCHIME_S3_FILE", path);
        CHECK(ocd_config_get()->s3.endpoint && !strcmp(ocd_config_get()->s3.endpoint, "https://h:9000"));
        CHECK(!strcmp(ocd_config_get()->s3.secret_key, "S/K"));
        CHECK(ocd_config_get()->s3.prefix && !strcmp(ocd_config_get()->s3.prefix, "p/q/1"));
        unlink(path);
        refuses("OPENCHIME_S3_FILE", path);                     /* not there */
        oc_test_rmtree(dir);
    }

    /* OPENCHIME_SUMMARY. */
    refuses("OPENCHIME_SUMMARY", "cloud");
    refuses("OPENCHIME_SUMMARY", "cloud:https://api.example");
    refuses("OPENCHIME_SUMMARY", "cloud:api.example,m");
    refuses("OPENCHIME_SUMMARY", "cloud:https://api.example,");
    refuses("OPENCHIME_SUMMARY", "on");
    accepts("OPENCHIME_SUMMARY", "cloud:https://api.example/v1,modelname");
    CHECK(ocd_config_get()->summary.mode == OCD_SUMMARY_CLOUD);
    CHECK(!strcmp(ocd_config_get()->summary.url, "https://api.example/v1"));
    CHECK(!strcmp(ocd_config_get()->summary.model, "modelname"));
    accepts("OPENCHIME_SUMMARY", "local");
    CHECK(ocd_config_get()->summary.mode == OCD_SUMMARY_LOCAL);
    accepts("OPENCHIME_SUMMARY", "");
    CHECK(ocd_config_get()->summary.mode == OCD_SUMMARY_OFF);

    /* OPENCHIME_AUTH. */
    refuses("OPENCHIME_AUTH", "oidc");
    accepts("OPENCHIME_AUTH", "");                                 /* empty is the default: local */
    CHECK(ocd_config_get()->auth_local == 1 && ocd_config_get()->auth_relay == 0);
    refuses("OPENCHIME_AUTH", ",");
    refuses_as("OPENCHIME_AUTH", "relay", OCD_CFGF_NEEDS, "OPENCHIME_ENROLL_URL");
    setenv("OPENCHIME_ENROLL_URL", "http://127.0.0.1:9", 1);
    accepts("OPENCHIME_AUTH", "local, relay");
    CHECK(ocd_config_get()->auth_local == 1 && ocd_config_get()->auth_relay == 1);
    CHECK(!strcmp(ocd_config_get()->oidc.pubkey, ""));              /* no pinned key: the published ones */
    unsetenv("OPENCHIME_ENROLL_URL");
}

static void test_cross_rules(void) {
    char err[512];
    /* Transport: signed requests go over https, or http to loopback. */
    refuses("OPENCHIME_ENROLL_URL", "http://openchime.io");
    accepts("OPENCHIME_ENROLL_URL", "http://127.0.0.1:9000");
    CHECK(ocd_config_get()->deployment_mode == OCD_DEPLOY_SELF_HOSTED);  /* connected, still self-hosted */
    CHECK(!strcmp(ocd_deploy_mode_name(OCD_DEPLOY_SELF_HOSTED), "self-hosted"));
    CHECK(!strcmp(ocd_deploy_mode_name(OCD_DEPLOY_MANAGED), "managed"));
    refuses("OPENCHIME_PUSH_URL", "ftp://x");
    /* The demo's terms: a full https URL, or empty for no link. */
    accepts("OPENCHIME_DEMO_TERMS_URL", "https://openchime.io/demo/terms");
    CHECK(!strcmp(ocd_config_get()->demo_terms_url, "https://openchime.io/demo/terms"));
    accepts("OPENCHIME_DEMO_TERMS_URL", "");
    refuses("OPENCHIME_DEMO_TERMS_URL", "/demo/terms");
    refuses("OPENCHIME_DEMO_TERMS_URL", "http://openchime.io/demo/terms");
    /* Push: on at the connection's origin, or where OPENCHIME_PUSH_URL says. */
    unsetenv("OPENCHIME_ENROLL_URL");
    refuses_as("OPENCHIME_PUSH", "on", OCD_CFGF_NEEDS, "OPENCHIME_ENROLL_URL");
    setenv("OPENCHIME_ENROLL_URL", "http://127.0.0.1:9000", 1);
    accepts("OPENCHIME_PUSH", "on");
    setenv("OPENCHIME_PUSH", "on", 1);
    CHECK(ocd_config_load(err, sizeof err) == 0 && !strcmp(ocd_config_get()->push.url, "http://127.0.0.1:9000"));
    setenv("OPENCHIME_PUSH_URL", "http://127.0.0.1:9100", 1);
    CHECK(ocd_config_load(err, sizeof err) == 0 && !strcmp(ocd_config_get()->push.url, "http://127.0.0.1:9100"));
    unsetenv("OPENCHIME_PUSH");
    CHECK(ocd_config_load(err, sizeof err) == 0 && !strcmp(ocd_config_get()->push.url, "http://127.0.0.1:9100"));
    unsetenv("OPENCHIME_PUSH_URL");
    unsetenv("OPENCHIME_ENROLL_URL");
    /* A missing file is refused at load, not at first use. */
    refuses("OPENCHIME_EXTRA_CA", "/no/such/file.pem");
    /* Direct connections: 1..4, each complete. */
    refuses_as("OPENCHIME_OIDC_CONNECT_5", "label=x", OCD_CFGF_UNKNOWN, NULL);
    refuses("OPENCHIME_OIDC_CONNECT_2", "label=x");
    refuses("OPENCHIME_OIDC_CONNECT_1", "label=x;issuer=https://i;client_id=c;colour=blue");
    accepts("OPENCHIME_OIDC_CONNECT_2", "label=Work;issuer=https://login.example;client_id=abc;subject=oid");
    CHECK(ocd_config_get()->n_connect == 1 && ocd_config_get()->connect[0].subject_oid == 1);
    /* The trusted proxies parse. */
    refuses("OPENCHIME_TRUSTED_PROXIES", "not an address");
    accepts("OPENCHIME_TRUSTED_PROXIES", "127.0.0.0/8");
    /* The allowed networks (REQ-192) parse the same way, and a list that does not
     * stops the boot; empty is everyone. */
    refuses("OPENCHIME_ALLOWED_NETWORKS", "10.0.0.0/33");
    refuses("OPENCHIME_ALLOWED_NETWORKS", "10.0.0.1,office");
    accepts("OPENCHIME_ALLOWED_NETWORKS", "10.0.0.0/8, 2001:db8::/32");
    accepts("OPENCHIME_ALLOWED_NETWORKS", "");

    /* The managed rows (the tests run in development mode, which takes them
     * without the ticket: the fixtures stand in for a managed box). */
    refuses("OPENCHIME_MANAGED_AUDIO_TOKEN_PREFIX", "abc");
    refuses("OPENCHIME_MANAGED_AUDIO_TOKEN_PREFIX", "zz");
    accepts("OPENCHIME_MANAGED_AUDIO_TOKEN_PREFIX", "0a0b");
    CHECK(ocd_config_get()->audio_token_prefix_len == 2 && ocd_config_get()->audio_token_prefix[1] == 0x0b);
    accepts("OPENCHIME_MANAGED_MAX_USERS", "5");
    CHECK(ocd_config_get()->max_users == 5);
    CHECK(ocd_config_get()->deployment_mode == OCD_DEPLOY_SELF_HOSTED);  /* a row is not a ticket */
    /* The ticket comes with the rest of a managed start. */
    refuses_as("OPENCHIME_MANAGED_TICKET", "t", OCD_CFGF_NEEDS, "OPENCHIME_ENROLL_URL");
    setenv("OPENCHIME_ENROLL_URL", "http://127.0.0.1:9000", 1);
    refuses_as("OPENCHIME_MANAGED_TICKET", "t", OCD_CFGF_NEEDS, "OPENCHIME_MANAGED_AUDIENCE");
    setenv("OPENCHIME_MANAGED_AUDIENCE", "ws_x", 1);
    accepts("OPENCHIME_MANAGED_TICKET", "t");
    setenv("OPENCHIME_MANAGED_TICKET", "t", 1);
    CHECK(ocd_config_load(err, sizeof err) == 0);
    CHECK(ocd_config_get()->deployment_mode == OCD_DEPLOY_MANAGED);
    CHECK(ocd_config_get()->tls_src.source == OCD_TLS_SRC_CENTRAL);      /* the managed default */
    CHECK(!strcmp(ocd_config_get()->oidc.audience, "ws_x"));
    setenv("OPENCHIME_TLS", "self", 1);
    CHECK(ocd_config_load(err, sizeof err) == 0 && ocd_config_get()->tls_src.source == OCD_TLS_SRC_SELF);
    unsetenv("OPENCHIME_TLS");
    accepts("OPENCHIME_TLS", "central");                              /* with an enrollment: fine */
    unsetenv("OPENCHIME_MANAGED_TICKET"); unsetenv("OPENCHIME_MANAGED_AUDIENCE"); unsetenv("OPENCHIME_ENROLL_URL");
}

static void test_data_dir(void) {
    accepts("OPENCHIME_DATA_DIR", "/srv/oc-x/");
    const ocd_config *c = ocd_config_get();
    CHECK(!strcmp(c->db_path, "/srv/oc-x/openchime.db"));
    CHECK(!strcmp(c->blob_dir, "/srv/oc-x/blobs"));
    CHECK(!strcmp(c->tls_cert, "/srv/oc-x/cert.pem"));
    CHECK(!strcmp(c->tls_key, "/srv/oc-x/key.pem"));
    CHECK(!strcmp(c->factor_key_file, "/srv/oc-x/factor.key"));
    accepts("OPENCHIME_DATA_DIR", "");
    CHECK(!strcmp(ocd_config_get()->db_path, "/data/openchime.db"));
}

static void test_constants(void) {
    /* The policy is the design's numbers, not rows. */
    accepts("OPENCHIME_WORKSPACE_NAME", "x");
    const ocd_config *c = ocd_config_get();
    CHECK(c->storage.interval_ms == 5 * 60 * 1000);
    CHECK(c->storage.max_age_ms == 0);
    CHECK(c->storage.evict_enabled == 1);
    CHECK(c->storage.reserve_bytes == 256ull * 1024 * 1024);
    CHECK(c->storage.pressure_bytes == 512ull * 1024 * 1024);
    CHECK(c->storage.batch == 64);
    CHECK(c->storage.audit_max_age_ms == 365ull * 24 * 3600 * 1000);
    CHECK(c->sched_tick_ms == 15000);
    CHECK(c->call_max == OCD_CALL_MAX && c->file_page == 200 && c->max_conns_per_ip == OCD_MAX_CONNS_PER_IP);
}

static void test_max_video_size(void) {
    /* A video message's cap: 160 MiB unless set, never above the attachment
     * cap, and what WORKSPACE_INFO tells clients (REQ-164). */
    accepts("OPENCHIME_WORKSPACE_NAME", "x");
    CHECK(ocd_config_get()->max_video_size == 160ull * 1024 * 1024);
    accepts("OPENCHIME_MAX_VIDEO_SIZE", "104857600");
    CHECK(ocd_config_get()->max_video_size == 100ull * 1024 * 1024);
    accepts("OPENCHIME_MAX_VIDEO_SIZE", "209715200");
    CHECK(ocd_config_get()->max_video_size == OCW_MAX_ATTACHMENT_SIZE);
    refuses("OPENCHIME_MAX_VIDEO_SIZE", "209715201");
    refuses("OPENCHIME_MAX_VIDEO_SIZE", "0");
    refuses("OPENCHIME_MAX_VIDEO_SIZE", "160MiB");
    /* Its old name is refused, and the refusal names the new one. */
    refuses_removed("OPENCHIME_MAX_VIDEO_MESSAGE_SIZE", "167772160", "OPENCHIME_MAX_VIDEO_SIZE");
}

static void test_retention_days(void) {
    /* Message retention (REQ-250): off (0) unless set, a number of days up
     * to a hundred years, anything else refused. */
    accepts("OPENCHIME_WORKSPACE_NAME", "x");
    CHECK(ocd_config_get()->retention_days == 0);
    accepts("OPENCHIME_RETENTION_DAYS", "30");
    CHECK(ocd_config_get()->retention_days == 30);
    accepts("OPENCHIME_RETENTION_DAYS", "36500");
    CHECK(ocd_config_get()->retention_days == 36500);
    refuses("OPENCHIME_RETENTION_DAYS", "36501");
    refuses("OPENCHIME_RETENTION_DAYS", "-1");
    refuses("OPENCHIME_RETENTION_DAYS", "30d");
}

/* The workspace settings clients are told (OCD_CFG_VISIBLE): exactly the rows
 * marked so, by their key, with the effective value; never a secret. */
static void test_visible(void) {
    char key[64], val[256];
    setenv("OPENCHIME_DEFAULT_CHANNELS", "announcements,help", 1);
    accepts("OPENCHIME_WORKSPACE_NAME", "Acme");
    int saw_name = 0, saw_chan = 0;
    size_t n = 0;
    for (size_t i = 0; ocd_config_visible(i, key, sizeof key, val, sizeof val); i++, n++) {
        if (!strcmp(key, "workspace_name")) saw_name = !strcmp(val, "Acme");
        if (!strcmp(key, "default_channels")) saw_chan = !strcmp(val, "announcements,help");
    }
    CHECK(saw_name && saw_chan);
    size_t marked = 0;
    for (const ocd_cfg_row *r = ocd_cfg_table; r->name; r++) {
        if (!(r->flags & OCD_CFG_VISIBLE)) continue;
        marked++;
        CHECK(!(r->flags & OCD_CFG_SECRET));
    }
    CHECK(n == marked);
    unsetenv("OPENCHIME_DEFAULT_CHANNELS");
    accepts("OPENCHIME_WORKSPACE_NAME", "x");
    for (size_t i = 0; ocd_config_visible(i, key, sizeof key, val, sizeof val); i++)
        if (!strcmp(key, "default_channels")) CHECK(val[0] == '\0');
    /* Who may add custom emoji: told as the word an operator writes. */
    accepts("OPENCHIME_CUSTOM_EMOJI_ADD", "admins");
    int saw = 0;
    for (size_t i = 0; ocd_config_visible(i, key, sizeof key, val, sizeof val); i++)
        if (!strcmp(key, "custom_emoji_add")) saw = !strcmp(val, "admins");
    CHECK(saw);
    refuses("OPENCHIME_CUSTOM_EMOJI_ADD", "moderators");
    /* Whether people may connect their own AI clients: on by default, told as on or off. */
    unsetenv("OPENCHIME_MCP_CONNECTIONS");
    accepts("OPENCHIME_WORKSPACE_NAME", "x");
    CHECK(ocd_config_get()->mcp.connections == 1);
    saw = 0;
    for (size_t i = 0; ocd_config_visible(i, key, sizeof key, val, sizeof val); i++)
        if (!strcmp(key, "mcp_connections")) saw = !strcmp(val, "on");
    CHECK(saw);
    accepts("OPENCHIME_MCP_CONNECTIONS", "off");
    CHECK(ocd_config_get()->mcp.connections == 0);
    saw = 0;
    for (size_t i = 0; ocd_config_visible(i, key, sizeof key, val, sizeof val); i++)
        if (!strcmp(key, "mcp_connections")) saw = !strcmp(val, "off");
    CHECK(saw);
    refuses("OPENCHIME_MCP_CONNECTIONS", "admins");
    unsetenv("OPENCHIME_MCP_CONNECTIONS");
}

/* Load with `mode` as OPENCHIME_MODE and `name=value` set. */
static int load_in_mode(const char *mode, const char *name, const char *value, char *err, size_t cap) {
    setenv("OPENCHIME_MODE", mode, 1);
    int rc = load_with(name, value, err, cap);
    setenv("OPENCHIME_MODE", "development", 1);
    return rc;
}

static void test_mode(void) {
    char err[512];
    /* The suites run in development mode: the development rows are read. */
    CHECK(ocd_config_load(err, sizeof err) == 0 && ocd_config_get()->mode == OCD_MODE_DEVELOPMENT);
    accepts("OPENCHIME_DEV_FILE_PAGE", "2");
    CHECK(ocd_config_get()->file_page == 2);
    accepts("OPENCHIME_DEV_CALL_MAX", "3");
    CHECK(ocd_config_get()->call_max == 3);
    accepts("OPENCHIME_DEV_CONNS_PER_IP", "0");
    CHECK(ocd_config_get()->max_conns_per_ip == 0);
    accepts("OPENCHIME_DEV_USERS", "alice:pw:owner");
    CHECK(!strcmp(ocd_config_get()->dev.users, "alice:pw:owner"));
    /* The clients' inputs are known names, not stored. */
    accepts("OPENCHIME_DEV_AUDIO", "synthetic");
    accepts("OPENCHIME_DEV_SUFFIX", "chat.example");
    /* Development enrols with a loopback test service only. */
    refuses("OPENCHIME_ENROLL_URL", "https://openchime.io");

    /* The values, and nothing else. */
    refuses("OPENCHIME_MODE", "production");
    refuses("OPENCHIME_MODE", "Development");   /* case matters */
    /* The workspace's notices: a channel's name (any, checked at start), or
     * empty; and on or off for a channel's own changes. */
    accepts("OPENCHIME_NOTICE_MEMBER_JOINED", "general");
    accepts("OPENCHIME_NOTICE_CHANNEL_CREATED", "#lobby");
    accepts("OPENCHIME_NOTICE_CHANNEL_CHANGES", "on");
    accepts("OPENCHIME_NOTICE_CHANNEL_CHANGES", "off");
    refuses("OPENCHIME_NOTICE_CHANNEL_CHANGES", "sometimes");
    /* The edit and delete windows: never, or whole seconds up to a year. */
    accepts("OPENCHIME_EDIT_WINDOW", "never");
    accepts("OPENCHIME_EDIT_WINDOW", "600");
    accepts("OPENCHIME_DELETE_WINDOW", "31536000");
    refuses("OPENCHIME_EDIT_WINDOW", "0");
    refuses("OPENCHIME_EDIT_WINDOW", "10m");
    refuses("OPENCHIME_DELETE_WINDOW", "31536001");
    refuses("OPENCHIME_DELETE_WINDOW", "-5");
    CHECK(ocd_config_window_ms("") == -1 && ocd_config_window_ms("never") == 0 && ocd_config_window_ms("60") == 60000);
    /* Who may notify a whole large channel, and from what size. */
    accepts("OPENCHIME_BROADCAST_MENTIONS", "admins");
    accepts("OPENCHIME_BROADCAST_MENTIONS", "nobody");
    refuses("OPENCHIME_BROADCAST_MENTIONS", "members");
    accepts("OPENCHIME_BROADCAST_LARGE", "50");
    accepts("OPENCHIME_BROADCAST_LARGE", "500");
    refuses("OPENCHIME_BROADCAST_LARGE", "501");
    refuses("OPENCHIME_BROADCAST_LARGE", "-1");
    refuses("OPENCHIME_BROADCAST_LARGE", "many");
    /* The workspace's default quiet hours: a mode and the allowed window. */
    accepts("OPENCHIME_DEFAULT_QUIET_HOURS", "weekdays 09:00-18:00");
    accepts("OPENCHIME_DEFAULT_QUIET_HOURS", "everyday 22:00-07:30");
    refuses("OPENCHIME_DEFAULT_QUIET_HOURS", "custom 09:00-18:00");
    refuses("OPENCHIME_DEFAULT_QUIET_HOURS", "weekdays 9-18");
    refuses("OPENCHIME_DEFAULT_QUIET_HOURS", "weekdays 09:00-09:00");
    refuses("OPENCHIME_DEFAULT_QUIET_HOURS", "weekdays 09:00-25:00");
    {
        int qm = 0, qs = 0, qe = 0;
        CHECK(ocd_config_quiet_hours("weekdays 09:00-18:30", &qm, &qs, &qe) && qm == OCW_DND_WEEKDAYS && qs == 540 && qe == 1110);
        CHECK(!ocd_config_quiet_hours("", &qm, &qs, &qe));
    }
    accepts("OPENCHIME_READ_RECEIPTS", "off");
    refuses("OPENCHIME_READ_RECEIPTS", "admins");
    /* normal and demo: every development row refuses the start, naming itself
     * and the mode; the constants hold, and the managed rows want the ticket. */
    static const char *const modes[] = { "normal", "demo" };
    static const char *const devs[][2] = {
        { "OPENCHIME_DEV_USERS", "alice:pw:owner" }, { "OPENCHIME_DEV_FILE_PAGE", "2" },
        { "OPENCHIME_DEV_CALL_MAX", "3" }, { "OPENCHIME_DEV_CONNS_PER_IP", "0" }, { "OPENCHIME_DEV_SEND_RATE", "0" },
        { "OPENCHIME_DEV_AUDIO", "synthetic" },
    };
    /* A demo admits visitors with central's invite to local accounts:
     * it needs both sources, and is refused without. */
    CHECK(load_in_mode("demo", "OPENCHIME_WORKSPACE_NAME", "x", err, sizeof err) != 0 &&
          ocd_config_fault()->kind == OCD_CFGF_NEEDS && !strcmp(ocd_config_fault()->name, "OPENCHIME_MODE") &&
          !strcmp(ocd_config_fault()->other, "OPENCHIME_AUTH"));
    for (size_t m = 0; m < sizeof modes / sizeof *modes; m++) {
        if (m == 1) { setenv("OPENCHIME_AUTH", "local,relay", 1); setenv("OPENCHIME_ENROLL_URL", "https://central.example", 1); }
        for (size_t i = 0; i < sizeof devs / sizeof *devs; i++) {
            int rc = load_in_mode(modes[m], devs[i][0], devs[i][1], err, sizeof err);
            const ocd_cfg_fault *f = ocd_config_fault();
            CHECK(rc != 0 && f->kind == OCD_CFGF_DEV_ONLY && !strcmp(f->name, devs[i][0]) && strstr(err, devs[i][0]));
            if (rc == 0) printf("    %s=%s was accepted in %s mode\n", devs[i][0], devs[i][1], modes[m]);
        }
        CHECK(load_in_mode(modes[m], "OPENCHIME_WORKSPACE_NAME", "x", err, sizeof err) == 0);
        setenv("OPENCHIME_MODE", modes[m], 1);
        CHECK(ocd_config_load(err, sizeof err) == 0);
        const ocd_config *c = ocd_config_get();
        CHECK(c->mode == (m == 0 ? OCD_MODE_NORMAL : OCD_MODE_DEMO));
        CHECK(c->call_max == OCD_CALL_MAX && c->file_page == (int)OCW_MAX_FILE_LIST && c->max_conns_per_ip == OCD_MAX_CONNS_PER_IP);
        CHECK(c->dev.users == NULL);
        setenv("OPENCHIME_MODE", "development", 1);
        CHECK(load_in_mode(modes[m], "OPENCHIME_MANAGED_MAX_USERS", "5", err, sizeof err) != 0 &&
              ocd_config_fault()->kind == OCD_CFGF_MANAGED_ONLY && !strcmp(ocd_config_fault()->name, "OPENCHIME_MANAGED_MAX_USERS") &&
              !strcmp(ocd_config_fault()->other, "OPENCHIME_MANAGED_TICKET"));
        if (m == 1) { unsetenv("OPENCHIME_AUTH"); unsetenv("OPENCHIME_ENROLL_URL"); }
    }
    /* Unset is normal. */
    unsetenv("OPENCHIME_MODE");
    CHECK(ocd_config_load(err, sizeof err) == 0 && ocd_config_get()->mode == OCD_MODE_NORMAL);
    CHECK(load_with("OPENCHIME_DEV_USERS", "alice:pw:owner", err, sizeof err) != 0 &&
          ocd_config_fault()->kind == OCD_CFGF_DEV_ONLY && !strcmp(ocd_config_fault()->name, "OPENCHIME_DEV_USERS"));
    setenv("OPENCHIME_MODE", "development", 1);

    /* The names a demo build read are gone, each naming what replaced it. */
    refuses_removed("OPENCHIME_DEMO_USERS", "alice:pw:owner", "OPENCHIME_DEV_USERS");
    refuses_removed("OPENCHIME_DEMO_CONNS_PER_IP", "0", "OPENCHIME_DEV_CONNS_PER_IP");
    refuses_removed("OPENCHIME_DEMO_MAINT_MS", "1000", NULL);
    refuses_removed("OPENCHIME_TEST_AUDIO", "synthetic", "OPENCHIME_DEV_AUDIO");
    CHECK(ocd_config_load(err, sizeof err) == 0);
}

static void test_reload_and_registry(void) {
    /* Loading twice gives the same answer. */
    char err[512];
    CHECK(ocd_config_load(err, sizeof err) == 0);
    char db1[1024]; snprintf(db1, sizeof db1, "%s", ocd_config_get()->db_path);
    CHECK(ocd_config_load(err, sizeof err) == 0);
    CHECK(!strcmp(db1, ocd_config_get()->db_path));
    /* Every row: a name, a group, a doc line; a class; a default that its own
     * kind accepts (a default that fails its parser is a bug in the table). */
    int rows = 0, operator_rows = 0, managed_rows = 0, dev_rows = 0;
    for (const ocd_cfg_row *r = ocd_cfg_table; r->name; r++, rows++) {
        CHECK(r->group && r->doc && r->doc[0]);
        CHECK(strncmp(r->name, "OPENCHIME_", 10) == 0);
        if (r->dflt && r->kind == OCD_CFG_INT) { long long v = atoll(r->dflt); CHECK(v >= r->min && v <= r->max); }
        if (r->dflt && r->kind == OCD_CFG_U64) { long long v = atoll(r->dflt); CHECK(v >= r->min && v <= r->max); }
        if (r->dflt && r->kind == OCD_CFG_BOOL) CHECK(!strcmp(r->dflt, "on") || !strcmp(r->dflt, "off"));
        if (r->dflt && r->kind == OCD_CFG_ENUM) CHECK(strstr(r->enums, r->dflt) != NULL);
        if (r->kind == OCD_CFG_CUSTOM) CHECK(r->parse != NULL);
        if (r->flags & OCD_CFG_PATTERN) CHECK(strstr(r->name, "%d") && r->count > 0);
        /* The classes are in the names. */
        if (r->cls == OCD_CFG_MANAGED) { managed_rows++; CHECK(strncmp(r->name, "OPENCHIME_MANAGED_", 18) == 0); }
        else if (r->cls == OCD_CFG_DEV) { dev_rows++; CHECK(!strncmp(r->name, "OPENCHIME_DEV_", 14)); }
        else { operator_rows++; CHECK(strncmp(r->name, "OPENCHIME_MANAGED_", 18) && strncmp(r->name, "OPENCHIME_DEV_", 14)); }
    }
    CHECK(operator_rows == 115);     /* the two OPENCHIME_APPS settings, the twenty-eight of email, the eight OPENCHIME_DLP settings, OPENCHIME_FEED_INTERVAL_MIN, OPENCHIME_WEBHOOK_FORWARDING, OPENCHIME_MODE, OPENCHIME_DEMO_TERMS_URL, OPENCHIME_CHANNEL_PREFIXES, OPENCHIME_MEMBERS_CREATE_GROUPS, the twelve OPENCHIME_WIDGET settings, the four OPENCHIME_MCP settings, the four OPENCHIME_API settings, OPENCHIME_SCIM_TOKEN, OPENCHIME_H264_EXPORT, the three OPENCHIME_CALL_RECORDING, the six image-preview settings, OPENCHIME_RETENTION_DAYS, OPENCHIME_LEGAL_HOLD, OPENCHIME_FILE_RECOVERY_DAYS, OPENCHIME_HEAVY_MEMORY_MB and OPENCHIME_SIDEBAR_FOLDER_<n> among them */
    CHECK(managed_rows == 7);
    CHECK(dev_rows == 7 + 8 + 13);   /* the daemon's seven (its test hooks among them), the clients', and the harness's stand-ins */
    for (const ocd_cfg_removed *x = ocd_cfg_removed_table; x->name; x++) CHECK(x->instead && x->instead[0]);
    /* No row is also a removed name. */
    for (const ocd_cfg_removed *x = ocd_cfg_removed_table; x->name; x++)
        for (const ocd_cfg_row *r = ocd_cfg_table; r->name; r++) CHECK(strcmp(r->name, x->name) != 0);
}

/* The environment's value of every row, kept and put back. Applying an
 * EnvironmentFile sets rows in this process, and the suites after this one
 * run in it too, in the one process: they are
 * owed the mode and the settings tests/test/main.c gave the run, not whatever the
 * packaged file names, and not an environment with every row unset. */
static char **env_keep(void) {
    size_t n = 0;
    for (const ocd_cfg_row *r = ocd_cfg_table; r->name; r++) n++;
    char **kept = calloc(n + 1, sizeof *kept);
    if (!kept) return NULL;
    size_t i = 0;
    for (const ocd_cfg_row *r = ocd_cfg_table; r->name; r++, i++) {
        const char *v = (r->flags & OCD_CFG_PATTERN) ? NULL : getenv(r->name);
        kept[i] = v ? strdup(v) : NULL;
    }
    return kept;
}
static void env_put_back(char **kept) {
    size_t i = 0;
    for (const ocd_cfg_row *r = ocd_cfg_table; r->name; r++, i++) {
        if (r->flags & OCD_CFG_PATTERN) continue;
        if (kept && kept[i]) setenv(r->name, kept[i], 1);
        else unsetenv(r->name);
        if (kept) free(kept[i]);
    }
    free(kept);
}

static void test_env_file(void) {
    char err[512];
    char dir[256], pathb[320];
    CHECK(oc_test_mkdtemp("config", dir, sizeof dir) == 0);
    const char *path = oc_test_path(pathb, sizeof pathb, dir, "test.env");
    FILE *f = fopen(path, "w");
    CHECK(f != NULL);
    if (!f) { oc_test_rmtree(dir); return; }
    fputs("# a comment\n\n"
          "OPENCHIME_WORKSPACE_NAME=\"Acme Inc\"\n"
          "  OPENCHIME_MANAGED_MAX_USERS='12'  \n"
          "export OPENCHIME_HEALTH_PORT=0\n", f);
    fclose(f);
    char **kept = env_keep();
    unsetenv("OPENCHIME_WORKSPACE_NAME"); unsetenv("OPENCHIME_MANAGED_MAX_USERS"); unsetenv("OPENCHIME_HEALTH_PORT");
    CHECK(ocd_config_apply_env_file(path, err, sizeof err) == 0);
    CHECK(ocd_config_load(err, sizeof err) == 0);
    CHECK(!strcmp(ocd_config_get()->workspace_name, "Acme Inc"));   /* quotes stripped */
    CHECK(ocd_config_get()->max_users == 12);
    CHECK(ocd_config_get()->health_port == 0);
    unsetenv("OPENCHIME_WORKSPACE_NAME"); unsetenv("OPENCHIME_MANAGED_MAX_USERS"); unsetenv("OPENCHIME_HEALTH_PORT");
    /* A line that is not NAME=value names its line. */
    f = fopen(path, "w"); fputs("OPENCHIME_PORT=8443\nthis is not a setting\n", f); fclose(f);
    CHECK(ocd_config_apply_env_file(path, err, sizeof err) != 0 && strstr(err, ":2:"));
    unsetenv("OPENCHIME_PORT");
    CHECK(ocd_config_apply_env_file("/no/such/file", err, sizeof err) != 0);
    /* The file the packages carry is what --config-env prints: it is complete
     * and loads, with the packaged paths. */
    f = fopen(path, "w");
    CHECK(f != NULL);
    ocd_config_print_env_template(f);
    fclose(f);
    CHECK(ocd_config_apply_env_file(path, err, sizeof err) == 0);
    CHECK(ocd_config_load(err, sizeof err) == 0);
    if (ocd_config_load(err, sizeof err) != 0) printf("    packaged env: %s\n", err);
    CHECK(!strcmp(ocd_config_get()->db_path, "/var/lib/openchime/openchime.db"));
    env_put_back(kept);
    remove(path);
    oc_test_rmtree(dir);
    /* Back to the suite's own configuration (tests/test/main.c). */
    CHECK(ocd_config_load(err, sizeof err) == 0);
}

int run_config_tests(void) {
    printf("test_config: strict numbers, bools and enums; unknown and removed names; the structured values; "
           "the cross-row rules; the data directory; the constants; the mode; reload; the registry's "
           "own consistency; the EnvironmentFile; what clients are told\n");
    char err[512];
    CHECK(ocd_config_load(err, sizeof err) == 0);
    test_numbers();
    test_bools_and_enums();
    test_sidebar_folders();
    test_unknown_and_removed();
    test_structured();
    test_cross_rules();
    test_data_dir();
    test_constants();
    test_visible();
    test_max_video_size();
    test_retention_days();
    test_mode();
    test_reload_and_registry();
    test_env_file();
    return failures;
}
