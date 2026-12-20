/*
 * openchimed — daemon entry point.
 *
 * Wires the skeleton together (ARCH-5, ARCH-22): a DB-writer thread that owns
 * the SQLite connection and migrates on boot, and the epoll network loop that
 * terminates TLS (ARCH-10) and serves the binary protocol, the webhook endpoint
 * and the plaintext /healthz port for the orchestrator (ARCH-25). The loop completes
 * the handshake (PROTOCOL.md §3), runs the two-mode auth handshake — local
 * passwords + session reconnect today, OIDC to follow (AUTH.md) — and serves
 * the messaging vertical. Local accounts can be provisioned at boot via
 * OPENCHIME_DEMO_USERS.
 */

#include "ocs/clock.h"
#include "ocd/mailkey.h"
#include "ocw/central.h"
#include "ocd/apppkg.h"
#include "ocd/tts_pack.h"
#include "ocd/harness.h"
#include "ocd/heavy_budget.h"
#include "ocd/stt_check.h"
#include "ocd/sum_check.h"
#include "ocd/release_notes.h"
#include "ocd/audio.h"
#include "ocw/build_id.h"   /* OCW_BUILD_ID */
#include "ocd/wsexport.h"
#include "ocd/wsimport.h"
#include "ocd/certs.h"
#include "ocd/config.h"
#include "ocd/sum_fetch.h"
#include "ocd/sum_load.h"
#include "ocd/sum_worker.h"
#include "ocd/dbwriter.h"
#include "ocd/enroll.h"
#include "ocd/email.h"
#include "ocd/email.smtp.h"
#include "ocd/mailaddr.h"
#include "ocd/mailauth.h"
#include "ocd/mail_src.h"
#include "ocd/hookfwd.h"
#include "ocd/central_invites.h"
#include "ocd/webhooks_out.h"
#include "ocd/activity.h"
#include "ocd/activity_report.h"
#include "ocd/address_report.h"
#include "ocd/stopwatch.h"
#include "ocd/listen.h"
#include "ocd/migrate.h"
#include "ocd/apprt.h"
#include "ocd/netloop.h"
#include "ocd/export_render.h"   /* ocd_export_codecs_builtin (ARCH-135) */
#include "ocd/callrec_render.h"  /* ocd_callrec_codecs_builtin (CALLS.md §8) */
#include "ocd/oidcrp.h"
#include "ocd/push.h"
#include "ocd/relaykeys.h"
#include "ocd/unfurl.h"
#include "ocd/feed_worker.h"
#include "ocn/tls.h"
#include "ocd/totp.h"
#include "ocd/tts_data.h"   /* the beside-the-binary data lookup: speech data and the web client's wasm */
#include "tts/voice_pack.h"  /* --voice-pack: the voice model's data file */
#include "stt/recognizer_pack.h"  /* --recognizer-pack: the recognizer's data file */
#include "sk/summary_pack.h"  /* --summary-pack: the summary model's data file */
#include "ocd/webapp.h"
/* The engines' headers come in whether or not the engines do: the data
 * manifests below name each model's version, and a daemon built with
 * neither engine writes them for the arm64 build, which cannot run here. */
#include "ocd/tts.h"
#include "ocd/stt.h"
#include "ocs/filemap.h"
#include "ocd/tts_render.h"
#include "ocd/stt_render.h"
#include "ocd/stt_worker.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* The exit status of a daemon refused a database a newer one wrote (SCHEMA.md
 * "Migrations"): distinct from 1, so what started it can tell a box that must
 * go back to its newer image, or to an older copy of its data, from one that
 * failed. 3 is the image's entrypoint's: a failed restore. */
#define EXIT_DATA_TOO_NEW 4

static volatile sig_atomic_t g_stop = 0;
/* The bound on stopping (stopwatch.h): armed before the signals are taken, and
 * started by the first of them. */
static ocd_stopwatch *g_stopwatch;
static void on_signal(int sig) { (void)sig; g_stop = 1; ocd_stopwatch_trigger(g_stopwatch); }

/* The writer the stop watch asks to finish, and whether the teardown has begun
 * stopping it itself (then it is not asked: it may be gone). */
static pthread_mutex_t g_writer_mu = PTHREAD_MUTEX_INITIALIZER;
static ocd_dbwriter   *g_writer;
static int             g_writer_stopping;

/* Out of time: say what is still stopping, let the writer commit what it is
 * doing, and end. Whatever stops the machine would kill it soon after anyway. */
static void stop_overdue(void *ctx, const char *stage) {
    (void)ctx;
    fprintf(stderr, "openchimed: still stopping after %d s (%s); ending now\n", OCD_STOP_WATCH_SECS, stage);
    pthread_mutex_lock(&g_writer_mu);
    if (g_writer && !g_writer_stopping) ocd_dbwriter_ask_stop(g_writer);
    pthread_mutex_unlock(&g_writer_mu);
    ocs_clock_sleep_ms(OCD_STOP_WRITER_GRACE_SECS * 1000ull);
    _exit(1);
}

static void stop_stage(const char *stage) { ocd_stopwatch_stage(g_stopwatch, stage); }

/* Read a whole file into a malloc'd NUL-terminated buffer, or NULL. */
static char *read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long n = ftell(f);
    if (n < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    char *buf = malloc((size_t)n + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t rd = fread(buf, 1, (size_t)n, f);
    fclose(f);
    buf[rd] = '\0';
    return buf;
}

/* Write `data` to `path`, owner-read/write only (key material). Returns 0/-1. */
static int write_file(const char *path, const char *data) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t len = strlen(data);
    size_t wr = fwrite(data, 1, len, f);
    if (fclose(f) != 0 || wr != len) return -1;
    chmod(path, S_IRUSR | S_IWUSR);
    return 0;
}

/* Provision local accounts from OPENCHIME_DEMO_USERS="user:pass[:role],..."
 * (AUTH.md §2 — the owner bootstrap / air-gapped account setup). Idempotent:
 * re-running never clobbers an existing password. role ∈ owner|admin|member
 * (default member). Runs before the loop serves traffic, so registering through
 * the writer thread cannot race a live result consumer. */
static void bootstrap_users(ocd_dbwriter *db, const char *spec) {
    if (!spec || !*spec) return;
    char *dup = strdup(spec);
    if (!dup) return;
    char *save = NULL;
    for (char *ent = strtok_r(dup, ",", &save); ent; ent = strtok_r(NULL, ",", &save)) {
        char *pass = strchr(ent, ':');
        if (!pass) continue;
        *pass++ = '\0';
        uint8_t role = OCW_ROLE_MEMBER;
        char *rs = strchr(pass, ':');
        if (rs) {
            *rs++ = '\0';
            if (strcmp(rs, "owner") == 0)      role = OCW_ROLE_OWNER;
            else if (strcmp(rs, "admin") == 0) role = OCW_ROLE_ADMIN;
        }
        if (*ent && *pass) {
            uint64_t uid = ocd_dbwriter_register_local(db, ent, pass, role, 0);
            fprintf(stderr, "openchimed: bootstrap user '%s' -> id %llu%s\n",
                    ent, (unsigned long long)uid, uid ? "" : " (FAILED)");
        }
    }
    free(dup);
}

/* --- the OpenChime services, once the binding is active (ARCH-85) --------- */

/* What runs on the enrollment: the push emitter and the invitation mail report.
 * Both start once the binding is active -- before the loop when it already was,
 * or, on a managed box's first boot, from the claim thread the moment central
 * activates the binding, which happens only once the daemon is serving. */
typedef struct {
    ocd_dbwriter    *db;
    const ocd_config *cfg;
    char           *privkey, *audience;   /* owned */
    const char     *ticket;               /* a managed claim still to make, or NULL */
    pthread_t       claim;
    int             claiming;
    ocd_address_report *addr;              /* the address report (AUTH.md §3.6) */
    ocd_activity_report *activity;         /* a managed box's activity report (AUTH.md §3.6) */
    ocd_push        *push;
    ocd_email       *email;                /* the outbox's worker (EMAIL.md), and what it sends through */
    ocd_email_central *email_central;
    ocd_smtp        *smtp;
    ocd_mailauth    *mailauth;
    ocd_mail_in     *mail_in;              /* mail into the workspace (EMAIL.md §10), and its sources */
    ocd_mail_central *mail_central;
    ocd_mail_box    *mail_box;
    ocd_hookfwd     *hookfwd;
    ocd_central_invites *central_invites;  /* the invitations central queues (ARCH-85) */
    ocd_release_notes_worker *release_notes;   /* the clients' release notes (PROTOCOL.md §5.16r) */
    /* The CA-issued certificate (TLS.md, "Certificates"): its worker, the TLS
     * state it presents into, what the database kept, and whether the binding
     * central needs is active. */
    ocn_tls_server  *tls;
    ocd_certs       *certs;
    ocd_tls_state    kept;
    int             active;
    /* The name a self-hosted box took from central's certificate as its address
     * (TLS.md, the `central` source), "" for none, and when that certificate
     * runs out. Set at start, by the certificate worker and by the address
     * report's round, so under its own lock. */
    pthread_mutex_t adopt_mu;
    char            adopted[256];
    uint64_t        adopted_until_ms;
} services;

static uint64_t wall_ms(void) { return ocs_clock_wall_ms(); }

/* The names a passkey may be made for (AUTH.md §8.6): only where a CA vouches
 * for the name -- a self-signed daemon is reached through the loopback tunnel,
 * where a passkey would bind to 127.0.0.1 -- the managed address, the names it
 * is certified for, and a name adopted from central. */
static void publish_passkey_names(const ocd_config *cfg, const char *adopted) {
    if (cfg->tls_src.source == OCD_TLS_SRC_SELF) return;
    char names[1024];
    const char *parts[3] = { cfg->workspace_address, cfg->tls_src.names, adopted };
    size_t o = 0;
    names[0] = '\0';
    for (int i = 0; i < 3; i++) {
        if (!parts[i] || !parts[i][0]) continue;
        int w = snprintf(names + o, sizeof names - o, "%s%s", o ? "," : "", parts[i]);
        if (w < 0 || (size_t)w >= sizeof names - o) break;
        o += (size_t)w;
    }
    ocd_netloop_set_passkey_names(names);
}

/* Only a self-hosted box bound to central adopts a name: a managed box's address
 * is OPENCHIME_MANAGED_ADDRESS alone, and any other source's names are its own. */
static int adopts_names(const ocd_config *cfg) {
    return cfg->deployment_mode != OCD_DEPLOY_MANAGED && cfg->tls_src.source == OCD_TLS_SRC_CENTRAL;
}

/* Take, or drop (names NULL), the name central's certificate gives: sent to
 * clients as where the workspace is now, linked from the landing page, and
 * among the passkey names (netloop.h). */
static void set_adopted(services *f, const char *names, uint64_t until_ms) {
    char name[256] = "";
    if (names && ocd_certs_adopted_name(names, name, sizeof name) != 0) name[0] = '\0';
    pthread_mutex_lock(&f->adopt_mu);
    int changed = strcmp(name, f->adopted) != 0;
    snprintf(f->adopted, sizeof f->adopted, "%s", name);
    f->adopted_until_ms = name[0] ? until_ms : 0;
    if (changed) {
        ocd_netloop_set_adopted_address(name[0] ? name : NULL);
        publish_passkey_names(f->cfg, name);
        if (name[0]) fprintf(stderr, "openchimed: this workspace's address is %s (from central)\n", name);
    }
    pthread_mutex_unlock(&f->adopt_mu);
}

/* After each round of the address report (every two hours): the adopted name
 * stands while central still lists it and its certificate has not run out. */
static void check_adopted(void *ctx) {
    services *f = ctx;
    char name[256];
    uint64_t until;
    pthread_mutex_lock(&f->adopt_mu);
    snprintf(name, sizeof name, "%s", f->adopted);
    until = f->adopted_until_ms;
    pthread_mutex_unlock(&f->adopt_mu);
    if (!name[0]) return;
    if (until && wall_ms() >= until) {
        fprintf(stderr, "openchimed: the certificate for %s ran out unrenewed; no longer using it as the address\n", name);
        set_adopted(f, NULL, 0);
        return;
    }
    char names[1024], err[256] = "";
    int status = 0;
    if (ocd_central_names(f->cfg->enroll.url, f->audience, f->privkey, names, sizeof names, &status, err, sizeof err) != 0)
        status = 0;
    if (ocd_certs_name_listed(status, names, name) == OCD_NAME_DROP) {
        fprintf(stderr, "openchimed: central no longer lists %s; no longer using it as the address\n", name);
        set_adopted(f, NULL, 0);
    }
}

static void keep_account(void *ctx, const char *key_pem, const char *url) {
    services *f = ctx;
    ocd_dbwriter_store_acme_account(f->db, f->cfg->tls_src.directory, key_pem, url);
}

static void keep_cert(void *ctx, const ocd_cert_issued *c) {
    services *f = ctx;
    ocd_dbwriter_store_tls_cert(f->db, f->cfg->tls_src.source == OCD_TLS_SRC_ACME ? "acme" : "central",
                               c->names, c->chain_pem, c->key_pem, c->not_before_ms, c->not_after_ms);
    if (adopts_names(f->cfg)) set_adopted(f, c->names, c->not_after_ms);
}

/* What the certificate worker cannot fix alone, for owners and admins (REQ-263). */
static void raise_alert(void *ctx, const char *key, const char *message) {
    services *f = ctx;
    if (message) ocd_dbwriter_alert(f->db, key, message);
    else         ocd_dbwriter_alert_clear(f->db, key);
}

/* Start keeping the certificate CA-issued, for the source configured. ACME is
 * answered through the listener, so this waits for the daemon to be serving;
 * central needs an active binding. */
static void start_certs(services *f) {
    const ocd_config *cfg = f->cfg;
    if (f->certs || !f->tls) return;
    ocd_certs_opts o;
    memset(&o, 0, sizeof o);
    o.tls = f->tls;
    o.store_cert = keep_cert;
    o.alert = raise_alert;
    o.ctx = f;
    o.issued_ms = f->kept.issued_ms;
    o.not_after_ms = f->kept.not_after_ms;
    o.chain_pem = f->kept.not_after_ms ? f->kept.chain_pem : NULL;
    if (cfg->tls_src.source == OCD_TLS_SRC_ACME) {
        o.source = OCD_CERTS_ACME;
        o.directory = cfg->tls_src.directory;
        o.names = cfg->tls_src.names;
        o.email = cfg->tls_src.email;
        /* The kept account, only for the CA it belongs to. */
        if (f->kept.acme_directory && !strcmp(f->kept.acme_directory, cfg->tls_src.directory)) {
            o.account_key_pem = f->kept.acme_key_pem;
            o.account_url = f->kept.acme_url;
        }
        o.store_account = keep_account;
    } else if (cfg->tls_src.source == OCD_TLS_SRC_CENTRAL) {
        if (!f->active || !f->privkey || !f->audience) return;
        o.source = OCD_CERTS_CENTRAL;
        o.central_url = cfg->enroll.url;
        o.audience = f->audience;
        o.enroll_key_pem = f->privkey;
    } else {
        return;
    }
    f->certs = ocd_certs_start(&o);
    if (!f->certs) fprintf(stderr, "openchimed: the certificate worker failed to start\n");
}

/* An invitation central queued (central_invites.h): made through the writer as a
 * member's invitation bound to its address is; the loop hands back what came of it. */
static void make_central_invite(void *ctx, const char *id, const char *address) {
    services *f = ctx;
    ocd_job *j = ocd_job_new(OCD_JOB_INVITE_USER, 0);
    if (!j) return;
    j->role = OCW_ROLE_MEMBER;
    j->uses = 1;
    j->email = strdup(address);
    snprintf(j->central_id, sizeof j->central_id, "%s", id);
    if (!j->email) { ocd_job_free(j); return; }
    ocd_dbwriter_submit(f->db, j);
}

/* The key mail's links are signed with, and the mail account's sign-in is kept
 * under: `mail.key` in the data directory, made at first need. 0, or -1. */
static int mail_key(const ocd_config *cfg, uint8_t key[32]) {
    char path[1100], err[200] = "";
    snprintf(path, sizeof path, "%s/mail.key", cfg->data_dir);
    if (ocd_factor_key_load(path, key, err, sizeof err) >= 0) return 0;      /* 1: made just now */
    fprintf(stderr, "openchimed: %s\n", err);
    return -1;
}
static void mail_account(const ocd_config *cfg, char *out, size_t cap) { snprintf(out, cap, "%s/mail-account", cfg->data_dir); }
static const char *oauth_name(const ocd_config *cfg) { return cfg->email.oauth == 1 ? "google" : cfg->email.oauth == 2 ? "microsoft" : NULL; }

/* The `smtp` provider from the settings: NULL, with why said, when it cannot be. */
static ocd_smtp *smtp_from(services *f, uint8_t key[32]) {
    const ocd_config *cfg = f->cfg;
    char path[1100], err[200] = "";
    if (mail_key(cfg, key) != 0) return NULL;
    if (oauth_name(cfg)) {
        mail_account(cfg, path, sizeof path);
        f->mailauth = ocd_mailauth_open(path, key, oauth_name(cfg), cfg->email.oauth_client, cfg->email.oauth_secret, NULL, NULL, err, sizeof err);
        if (!f->mailauth) { fprintf(stderr, "openchimed: email is off: %s\n", err); return NULL; }
    }
    ocd_smtp_opts o = { .host = cfg->email.smtp_host, .port = cfg->email.smtp_port, .tls = cfg->email.smtp_tls, .user = cfg->email.smtp_user,
                        .password = cfg->email.smtp_password, .from = cfg->email.from, .token = f->mailauth ? ocd_mailauth_token : NULL,
                        .token_ctx = f->mailauth, .origin = cfg->email.links, .workspace = cfg->workspace_name, .key = key, .net = NULL };
    ocd_smtp *s = ocd_smtp_open(&o);
    if (!s) fprintf(stderr, "openchimed: email is off: OPENCHIME_EMAIL_FROM is not an address mail can come from\n");
    return s;
}

/* The outbox's worker (EMAIL.md §4), over the provider the settings name:
 * `enrolled` when central knows this box, which `openchime` needs, and
 * invitations do unless `smtp` mails them. */
static void email_start(services *f, int enrolled) {
    const ocd_config *cfg = f->cfg;
    const int p = cfg->email.provider;
    ocd_email_provider mail = { 0 }, invites = { 0 };
    uint8_t key[32];
    int have = 0, have_inv = 0;
    if (f->email) return;
    if (enrolled && (p == OCD_EMAIL_OPENCHIME || cfg->invite_mail)) f->email_central = ocd_email_central_open(cfg->enroll.url, f->audience, f->privkey);
    if (p == OCD_EMAIL_SMTP) f->smtp = smtp_from(f, key);
    if (p == OCD_EMAIL_NULL) { mail = (ocd_email_provider){ "null", ocd_email_null_send, NULL }; have = 1; }
    else if (f->smtp) { mail = (ocd_email_provider){ "smtp", ocd_smtp_send, f->smtp }; have = 1; }
    else if (p == OCD_EMAIL_OPENCHIME && f->email_central) { mail = (ocd_email_provider){ "openchime", ocd_email_central_send, f->email_central }; have = 1; }
    if (cfg->invite_mail && f->smtp) { invites = mail; have_inv = 1; }
    else if (cfg->invite_mail && f->email_central) { invites = (ocd_email_provider){ "openchime", ocd_email_central_send, f->email_central }; have_inv = 1; }
    if (have || have_inv) f->email = ocd_email_start(cfg->db_path, f->db, have ? &mail : NULL, have_inv ? &invites : NULL);
    if (f->email) {
        ocd_netloop_set_email(f->email, f->smtp ? key : NULL);
        fprintf(stderr, "openchimed: email on (%s%s%s)\n", have ? mail.name : "", have && have_inv ? "; " : "", have_inv ? "invitations" : "");
    } else if (have || have_inv) fprintf(stderr, "openchimed: email failed to start\n");
    for (volatile uint8_t *z = key; z < key + sizeof key; z++) *z = 0;
}

/* Mail in: the pipeline over the store, and a mailbox watched from here. */
static ocd_mail_in *mail_start(void *ctx, ocd_blobstore *blobs) {
    services *f = ctx;
    const ocd_config *cfg = f->cfg;
    /* Content checks read a message, not a file come by mail: those stay out. */
    f->mail_in = ocd_mail_in_open(cfg->db_path, cfg->dlp.url && cfg->dlp.url[0] ? NULL : blobs, ocd_netloop_mail_submit, NULL);
    if (f->mail_in && cfg->mail.imap_host[0]) {
        ocd_imap_opts o = { .host = cfg->mail.imap_host, .port = cfg->mail.imap_port, .starttls = cfg->mail.imap_tls, .user = cfg->mail.imap_user,
                            .password = cfg->mail.imap_password, .token = f->mailauth ? ocd_mailauth_token : NULL, .token_ctx = f->mailauth,
                            .folder = cfg->mail.imap_folder, .done = cfg->mail.imap_done, .net = NULL };
        f->mail_box = ocd_mail_box_start(f->mail_in, &o);
        fprintf(stderr, f->mail_box ? "openchimed: inbound email from a mailbox on\n" : "openchimed: inbound email from a mailbox failed to start\n");
    }
    return f->mail_in;
}
/* Central's `ready`: with no format of the operator's, addresses are written
 * as central assigns them (EMAIL.md §10.1). */
static void central_ready(void *ctx, const char *json, size_t len) {
    (void)ctx;
    char format[300];
    if (ocd_mailaddr_central_format(json, len, format, sizeof format) == 0) ocd_mailaddr_set(NULL, format);
}
/* Central's, once it knows this box: the pipeline may come after. */
static void mail_central_start(services *f) {
    char path[1100];
    if (!f->cfg->mail.central) return;
    if (!f->mail_in || !f->hookfwd) { fprintf(stderr, "openchimed: inbound email through central failed to start\n"); return; }
    snprintf(path, sizeof path, "%s/mail-receive.key", f->cfg->data_dir);
    f->mail_central = ocd_mail_central_start(f->mail_in, f->cfg->enroll.url, f->audience, f->privkey, path);
    if (f->mail_central) ocd_hookfwd_on("mail", ocd_mail_central_notice, f->mail_central);
    if (f->mail_central && !f->cfg->mail.format[0]) ocd_hookfwd_on("ready", central_ready, NULL);
    fprintf(stderr, f->mail_central ? "openchimed: inbound email through central on\n" : "openchimed: inbound email through central failed to start\n");
}
/* The font PDFs' pages are drawn with where theirs is missing: /usr/share/openchime/pdf,
 * else pdf/ beside the executable. Mapped for good. */
static void pdf_font(void) {
    static ocs_filemap font;
    char exe[512] = "", dir[512], path[600], err[256];
    ocd_tts_exe_dir(exe, sizeof exe);
    if (ocd_data_dir_find("/usr/share/openchime/pdf", exe, "pdf", dir, sizeof dir, err, sizeof err)) {
        snprintf(path, sizeof path, "%s/noto_sans_cjk_jp.otf", dir);
        if (ocs_filemap_open(path, &font) == 0) { ocd_netloop_pdf_font(font.p, font.n); return; }
        snprintf(err, sizeof err, "cannot map %.200s", path);
    }
    fprintf(stderr, "openchimed: PDFs are drawn without Chinese, Japanese and Korean text that brings no font of its own: %s\n", err);
}

/* How this box's addresses are written: the operator's way, or central's. */
static void mail_addresses(services *f) {
    uint8_t key[32];
    const ocd_config *cfg = f->cfg;
    if (!cfg->mail.central && !cfg->mail.imap_host[0] && !cfg->mail.webhook_secret[0]) return;
    if (mail_key(cfg, key) == 0) ocd_mailaddr_set(key, cfg->mail.format);
    for (volatile uint8_t *z = key; z < key + sizeof key; z++) *z = 0;
}

static void start_services(services *f) {
    const ocd_config *cfg = f->cfg;
    /* The address proof (AUTH.md §3.6): central's check of the address this
     * workspace reports is answered with the enrollment key, once it is active. */
    ocd_netloop_set_enrollment(f->audience, f->privkey);
    /* Push (ARCH-85): on with OPENCHIME_PUSH=on, at the connection's origin, or
     * at OPENCHIME_PUSH_URL. It signs with the enrollment key and delivers
     * offline mobile notifications; off unless this box turns push on. */
    if (cfg->push.url && *cfg->push.url) {
        f->push = ocd_push_start(cfg->db_path, f->db, cfg->push.url, f->audience, f->privkey);
        if (f->push) {
            ocd_netloop_set_push(f->push);
            fprintf(stderr, "openchimed: push emitter enabled (audience=%s)\n", f->audience);
        } else {
            fprintf(stderr, "openchimed: push emitter failed to start\n");
        }
    }
    /* Release notes (PROTOCOL.md §5.16r): a client asks its daemon, and this
     * worker asks central with the enrollment key. */
    f->release_notes = ocd_release_notes_start(cfg->enroll.url, f->audience, f->privkey, NULL, NULL);
    if (f->release_notes) ocd_netloop_set_release_notes(f->release_notes);
    else fprintf(stderr, "openchimed: the release notes worker failed to start\n");
    email_start(f, 1);
    /* Webhook forwarding (hookfwd.h): central hands this box its webhooks down
     * a connection it holds open, for a box nothing outside can reach. */
    if (cfg->webhook_forwarding || cfg->mail.central) {
        f->hookfwd = ocd_hookfwd_start(cfg->enroll.url, f->audience, f->privkey);
        if (f->hookfwd) {
            ocd_netloop_set_hookfwd(f->hookfwd);
            fprintf(stderr, "openchimed: webhook forwarding on (audience=%s)\n", f->audience);
        } else {
            fprintf(stderr, "openchimed: webhook forwarding failed to start\n");
        }
    }
    mail_central_start(f);
    /* The invitations central queues for this workspace (ARCH-85): taken, made,
     * and reported, at the pace central sets. */
    f->central_invites = ocd_central_invites_start(cfg->enroll.url, f->audience, f->privkey,
                                                  make_central_invite, f);
    if (f->central_invites) ocd_netloop_set_central_invites(f->central_invites);
    else fprintf(stderr, "openchimed: the central invitations worker failed to start\n");
}

/* Sleep up to `secs`, returning early (non-zero) once shutdown is asked for. */
static pthread_mutex_t g_nap_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_nap_cv = PTHREAD_COND_INITIALIZER;

static int nap(unsigned secs) {
    uint64_t due = ocs_clock_mono_ms() + (uint64_t)secs * 1000u;
    pthread_mutex_lock(&g_nap_mu);
    while (!g_stop && ocs_clock_wait_until(&g_nap_cv, &g_nap_mu, CLOCK_REALTIME, due) == 0) {}
    pthread_mutex_unlock(&g_nap_mu);
    return g_stop != 0;
}

/* Shutdown, to every nap: the signal sets g_stop, and this wakes them. */
static void naps_wake(void) {
    pthread_mutex_lock(&g_nap_mu);
    pthread_cond_broadcast(&g_nap_cv);
    pthread_mutex_unlock(&g_nap_mu);
}

/* A managed box's activity, reported to central once it is enrolled and serving
 * (activity_report.h, AUTH.md §3.6), so central can stop its machine while
 * nobody uses it. A self-hosted box's machine is its operator's: none. */
static void start_activity_report(services *f) {
    if (f->activity || f->cfg->deployment_mode != OCD_DEPLOY_MANAGED) return;
    f->activity = ocd_activity_report_start(f->cfg->enroll.url, f->audience, f->privkey, NULL);
    if (!f->activity) fprintf(stderr, "openchimed: could not start the activity report\n");
}

/* A managed box's claim (AUTH.md §8.7), made once the daemon is serving: central
 * reads an activated binding as a workspace that is up, so the claim waits until
 * that is true. Bounded in time -- central may still be coming up, or briefly
 * busy -- and a refused ticket is not retried, since it will be refused again. */
static void *claim_thread(void *arg) {
    services *f = arg;
    const ocd_config *cfg = f->cfg;
    time_t deadline = ocs_clock_wall_s() + OCD_CLAIM_WAIT_SECS;
    unsigned pause = 2;
    int first = 1;      /* the first attempt is counted as work (harness.h) */
    while (!g_stop) {
        ocd_enroll_result er = ocd_enroll_claim(cfg->enroll.url, f->audience, f->privkey,
                                              f->ticket);
        if (er == OCD_ENROLL_ACTIVE) {
            ocd_dbwriter_note_enrollment_active(f->db, f->privkey, f->audience);
            fprintf(stderr, "openchimed: binding claimed (audience=%s)\n", f->audience);
            start_services(f);
            f->active = 1;
            start_certs(f);
            start_activity_report(f);
            break;
        }
        if (er == OCD_ENROLL_FAILED) {
            fprintf(stderr, "openchimed: the enrollment ticket was refused; this box is "
                            "not bound and nobody can sign in through the relay\n");
            break;
        }
        if (ocs_clock_wall_s() >= deadline) {
            fprintf(stderr, "openchimed: could not reach central to claim the binding; "
                            "retrying on next boot\n");
            break;
        }
        if (first) { first = 0; OCD_HARNESS_WORK_END(); }
        if (nap(pause)) break;
        if (pause < 16) pause *= 2;
    }
    if (first) OCD_HARNESS_WORK_END();
    return NULL;
}

/* The address a self-hosted workspace answers at, reported to central once it
 * serves, at each start and every two hours after (address_report.h, AUTH.md
 * §3.6): its DNS name, or {} with none, when central proves the address the
 * report came from. A managed box reports none: its address is central's own. */
static void start_address_report(services *f) {
    const ocd_config *cfg = f->cfg;
    char body[340];
    if (ocd_enroll_address_body(cfg->workspace_address,
                               cfg->tls_src.source == OCD_TLS_SRC_ACME ? cfg->tls_src.names : NULL,
                               cfg->proto_port, body, sizeof body) != 0) {
        fprintf(stderr, "openchimed: this server's name is not a usable DNS name; no address is reported to central\n");
        return;
    }
    f->addr = ocd_address_report_start(cfg->enroll.url, f->audience, f->privkey, body, NULL,
                                      adopts_names(cfg) ? check_adopted : NULL, f);
    if (!f->addr) fprintf(stderr, "openchimed: could not start the address report\n");
}

/* Say the daemon is serving to whatever started it and asked to hear: the
 * service manager's readiness protocol (sd_notify's "READY=1", a datagram to the
 * socket named in NOTIFY_SOCKET; a leading '@' names an abstract one). A
 * systemd unit of Type=notify, or a test that starts the binary, waits on this
 * rather than trying to connect until something answers. Nothing when unset. */
static void notify_ready(void) {
    const char *path = getenv("NOTIFY_SOCKET");
    if (!path || (path[0] != '/' && path[0] != '@')) return;
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    size_t n = strlen(path);
    if (n >= sizeof a.sun_path) return;
    memcpy(a.sun_path, path, n);
    if (a.sun_path[0] == '@') a.sun_path[0] = '\0';
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    static const char msg[] = "READY=1";
    ssize_t w = sendto(fd, msg, sizeof msg - 1, MSG_NOSIGNAL, (struct sockaddr *)&a,
                       (socklen_t)(offsetof(struct sockaddr_un, sun_path) + n));
    (void)w;
    close(fd);
}

/* The net loop's ready hook: the listener takes connections, so a certificate
 * can be validated through it, a claim made, and the address checked. */
static void on_serving(void *ctx) {
    services *f = ctx;
    notify_ready();
    start_certs(f);
    if (f->active && !f->addr && !(f->cfg->enroll.ticket && *f->cfg->enroll.ticket)) start_address_report(f);
    if (f->active) start_activity_report(f);
    if (!f->ticket || f->claiming) return;
    OCD_HARNESS_WORK_BEGIN();                /* until its first attempt is made (harness.h) */
    if (pthread_create(&f->claim, NULL, claim_thread, f) == 0) f->claiming = 1;
    else { OCD_HARNESS_WORK_END(); fprintf(stderr, "openchimed: could not start the enrollment claim\n"); }
}

/* --- summaries (REQ-310, ARCH-116) ---------------------------------------------
 * Brought up on a thread of their own, after the daemon is serving: the first
 * start with summaries on fetches the model (about 1.3 GB), and every start
 * checks the CPU can run it and loads it before anyone is told summaries exist.
 * Anything that fails leaves summaries off, with a line saying why. */
typedef struct {
    pthread_t      thread;
    int            started;
    ocd_dbwriter   *db;
    const char    *db_path;
    const ocd_config *cfg;          /* the hosted model's API, name and key */
    ocd_sum_worker *worker;
    uint64_t       model_bytes;     /* the local model's size, for its memory estimate */
} sum_up;

static int sum_sink_store(void *ctx, const ocd_sum_answer *a, ocd_sum_new *nodes, int n) {
    return ocd_dbwriter_sum_store(((sum_up *)ctx)->db, a, nodes, n);
}

static int sum_sink_take(void *ctx, int64_t row) {
    return ocd_dbwriter_sum_take(((sum_up *)ctx)->db, row);
}

/* A call's notes made (or not): its transcript told with them. */
static void sum_sink_call_notes(void *ctx, const ocd_sum_call *who, const char *notes) {
    ocd_dbwriter_transcript_post(((sum_up *)ctx)->db, who->call_id, who->by, who->from_ms, 0, notes);
}

static int sum_net_bytes(uint64_t *bytes) {
    ocd_netloop_stats st;
    ocd_netloop_stats_get(&st);
    *bytes = st.bytes_read;
    return 0;
}

/* Summaries stay off: why, in the log, and the loop told, so what waited for
 * them is answered. */
static void *sum_off(const char *fmt, const char *why) {
    fprintf(stderr, fmt, why);
    ocd_netloop_summary_failed();
    return NULL;
}

/* The machine's load as the summaries' gate reads it: the harness's when it
 * names one (OPENCHIME_DEV_HARNESS_LOAD), else the system's. */
static const ocd_sum_probe *sum_probe(void) {
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    const char *spec = ocd_config_get()->harness.load;
    if (spec && *spec) {
        const ocd_sum_probe *p = ocd_sum_probe_harness(spec);
        if (p) return p;
        fprintf(stderr, "openchimed: OPENCHIME_DEV_HARNESS_LOAD=%s does not parse; the machine's own load is read\n", spec);
    }
#endif
    return ocd_sum_probe_system();
}

/* The worker over `e`, and the loop told summaries exist. */
static void *sum_start(sum_up *u, const ocd_sum_engine *e, const char *what) {
    char err[300] = "";
    ocd_sum_probe_set_net(sum_net_bytes);
    ocd_sum_worker_cfg cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.db_path = u->db_path;
    cfg.engine = e;
    cfg.sink.store = sum_sink_store;
    cfg.sink.take = sum_sink_take;
    cfg.sink.call_notes = sum_sink_call_notes;
    cfg.sink.ctx = u;
    cfg.background = 1;
    cfg.probe = sum_probe();
    cfg.model_bytes = u->model_bytes;
    cfg.ctx_tokens = u->model_bytes ? OCD_SUM_CTX_TOKENS : 0;
    u->worker = ocd_sum_worker_start(&cfg, err, sizeof err);
    if (!u->worker) return sum_off("openchimed: summaries are off: %s\n", err);
    ocd_netloop_set_summary(u->worker);
    fprintf(stderr, "openchimed: summaries on (%s)\n", what);
    return NULL;
}

/* Asked between the conversion's tensors: waits while the machine is busy;
 * non-zero once the daemon is stopping. */
static int sum_convert_pause(void *ctx) {
    ocd_sum_load *gate = ctx;
    uint64_t due = ocs_clock_mono_ms();
    pthread_mutex_lock(&g_nap_mu);
    while (!g_stop && ocd_sum_load_busy(gate)) {
        due += 1000;
        while (!g_stop && ocs_clock_wait_until(&g_nap_cv, &g_nap_mu, CLOCK_REALTIME, due) == 0) {}
    }
    pthread_mutex_unlock(&g_nap_mu);
    return g_stop != 0;
}

static void *sum_bring_up_steps(sum_up *u);

/* The bring-up, counted as work from its start to its end (harness.h). */
static void *sum_bring_up(void *arg) {
    void *r = sum_bring_up_steps(arg);
    OCD_HARNESS_WORK_END();
    return r;
}

static void *sum_bring_up_steps(sum_up *u) {
    char err[300] = "";
    const ocd_sum_engine *e;
    char what[400];
    if (u->cfg->summary.mode == OCD_SUMMARY_CLOUD) {
        /* A hosted model: it must answer before anyone is told summaries exist
         * (opening asks it a one-line prompt). */
        e = ocd_sum_cloud_engine(u->cfg->summary.url, u->cfg->summary.model, u->cfg->summary.api_key);
        if (!e->open(e->ctx, err, sizeof err))
            return sum_off("openchimed: summaries are off: the hosted model did not answer: %s\n", err);
        snprintf(what, sizeof what, "hosted model %s at %s", u->cfg->summary.model, u->cfg->summary.url);
        return sum_start(u, e, what);
    }
    char dir[1024], path[1200];
    /* Fetching and converting the model is idle-time work, as summarizing is:
     * this thread at idle priority, the conversion paused while the machine
     * is busy. */
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sched_setscheduler(0, SCHED_IDLE, &sp);
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 19);
    ocd_sum_load gate;
    ocd_sum_load_init(&gate, sum_probe());
    ocd_sum_model_dir(u->db_path, dir, sizeof dir);
    const ocd_sum_source *src = &ocd_sum_source_pinned;
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    /* The harness's own small model, from its origin and against its pins. */
    ocd_sum_source hsrc;
    const ocd_config *hc = ocd_config_get();
    if (hc->harness.summary_origin && *hc->harness.summary_origin) {
        if (ocd_sum_source_harness(hc->harness.summary_origin, hc->harness.summary_pins, &hsrc, err, sizeof err) != 0)
            return sum_off("openchimed: summaries are off: %s\n", err);
        src = &hsrc;
    }
#endif
    if (ocd_sum_model_ensure(dir, src, (const volatile int *)&g_stop, sum_convert_pause, &gate, path,
                            sizeof path, err, sizeof err) != 0)
        return g_stop ? NULL : sum_off("openchimed: summaries are off: %s\n", err);
    e = ocd_sum_local_engine(path, OCD_SUM_MODEL_NAME, OCD_SUM_CTX_TOKENS);
    /* The model must load; the worker loads it again when first needed. */
    void *h = g_stop ? NULL : e->open(e->ctx, err, sizeof err);
    if (!h) {
        if (g_stop) return NULL;
        return sum_off("openchimed: summaries are off: the model did not load: %s\n", err);
    }
    e->close(h);
    struct stat ms;
    u->model_bytes = stat(path, &ms) == 0 && ms.st_size > 0 ? (uint64_t)ms.st_size : 0;
    snprintf(what, sizeof what, "local model %s", OCD_SUM_MODEL_NAME);
    return sum_start(u, e, what);
}

/* `openchimed --rotate-mail-key`: the key central encrypts mail to, rotated
 * now rather than at ninety days. A running daemon sees the file change and
 * registers the new key with central at once; the one before is kept until
 * central holds nothing for it (EMAIL.md §10.5). */
static int rotate_mail_key_cli(void) {
    char err[256] = "", path[1100], id[17];
    if (ocd_config_load(err, sizeof err) != 0) { fprintf(stderr, "openchimed: %s\n", err); return 1; }
    snprintf(path, sizeof path, "%s/mail-receive.key", ocd_config_get()->data_dir);
    if (ocd_mailkey_rotate_file(path, ocs_clock_wall_ms(), id, err, sizeof err) != 0) { fprintf(stderr, "openchimed: %s\n", err); return 1; }
    fprintf(stderr, "openchimed: the mail key is now %s; the daemon registers it with central\n", id);
    return 0;
}

/* `openchimed --mail-signin`: the mail account signed in once, with the
 * settings the daemon runs with (mailauth.h). */
static int mail_signin_cli(void) {
    char err[256] = "", path[1100];
    uint8_t key[32];
    if (ocd_config_load(err, sizeof err) != 0) { fprintf(stderr, "openchimed: %s\n", err); return 1; }
    const ocd_config *cfg = ocd_config_get();
    const ocd_mailauth_provider *p = ocd_mailauth_find(oauth_name(cfg));
    if (!p || !cfg->email.oauth_client[0]) {
        fprintf(stderr, "openchimed: set OPENCHIME_MAIL_OAUTH_PROVIDER and OPENCHIME_MAIL_OAUTH_CLIENT_ID first\n");
        return 1;
    }
    if (mail_key(cfg, key) != 0) return 1;
    char *refresh = NULL;
    int rc = 0;
    if (p->auth_url) {                  /* Google: the browser, and its address pasted back */
        ocd_mailauth_ask a;
        char pasted[2600];
        if (ocd_mailauth_ask_begin(p, cfg->email.oauth_client, &a, err, sizeof err) != 0) { fprintf(stderr, "openchimed: %s\n", err); return 1; }
        printf("Open this in a browser, signed in as the mail account, and agree:\n\n%s\n\n"
               "It ends at a page that does not load. Paste that page's whole address here:\n", a.url);
        fflush(stdout);
        if (!fgets(pasted, sizeof pasted, stdin)) { fprintf(stderr, "openchimed: nothing was pasted\n"); return 1; }
        rc = ocd_mailauth_ask_answer(p, cfg->email.oauth_client, cfg->email.oauth_secret, NULL, NULL, &a, pasted, &refresh, err, sizeof err);
    } else {
        ocd_mailauth_grant g;
        if (ocd_mailauth_begin(p, cfg->email.oauth_client, NULL, NULL, &g, err, sizeof err) != 0) { fprintf(stderr, "openchimed: %s\n", err); return 1; }
        printf("Open %s and enter the code %s, signed in as the mail account.\n", g.url, g.user_code);
        fflush(stdout);
        for (int waited = 0; rc == 0 && waited < g.expires_s; waited += g.interval_s) {
            sleep((unsigned)g.interval_s);
            rc = ocd_mailauth_poll(p, cfg->email.oauth_client, cfg->email.oauth_secret, NULL, NULL, &g, &refresh, err, sizeof err);
        }
    }
    if (rc == 0) snprintf(err, sizeof err, "the code ran out: run this again");
    mail_account(cfg, path, sizeof path);
    if (rc == 1) rc = ocd_mailauth_save(path, key, p->name, cfg->email.oauth_client, refresh, err, sizeof err) == 0 ? 1 : -1;
    for (volatile char *z = refresh; z && *z; z++) *z = 0;
    free(refresh);
    if (rc != 1) { fprintf(stderr, "openchimed: not signed in: %s\n", err); return 1; }
    printf("Signed in. Start the daemon, or restart it, to use it.\n");
    return 0;
}

int main(int argc, char **argv) {
    /* The only argument the daemon takes. Everything else is configuration, and
     * configuration comes from the environment (ARCH-26) — so this is a version
     * probe, not the beginning of a command-line interface. */
    /* Read-aloud's check by ear (tts.h): not configuration, a diagnostic that
     * renders one text with the voice model built into this binary. */
    if (argc == 5 && strcmp(argv[1], "--tts-say") == 0)
        return ocd_tts_say(argv[2], argv[3], argv[4]);
    /* Voice input's check (stt.h): recognize one recording with the model in
     * this binary. */
    if (argc == 3 && strcmp(argv[1], "--stt-hear") == 0)
        return ocd_stt_hear(argv[2]);
    /* The data manifests (tts_data.h): the version each engine is compiled
     * for over the files beside the binary. Written by whichever build runs
     * on the packaging machine, engines or not, since the version is a
     * constant of the sources and the hashes are of the data. */
    if (argc == 3 && strcmp(argv[1], "--tts-manifest") == 0)
        return ocd_tts_data_write_manifest_cli(argv[2], OCD_TTS_MODEL_VERSION, ocd_tts_data_files);
    if (argc == 3 && strcmp(argv[1], "--stt-manifest") == 0)
        return ocd_tts_data_write_manifest_cli(argv[2], OCD_STT_MODEL_VERSION, ocd_stt_data_files);
    /* The voice model's data file (voice_pack.h), from the model as it is
     * published: in every build, read-aloud or not, since it reads and writes
     * files and runs no model. */
    if (argc >= 2 && strcmp(argv[1], "--voice-pack") == 0) {
        if (argc != 5) { fprintf(stderr, "usage: openchimed --voice-pack MODEL.onnx VOICES.npz OUT\n"); return 2; }
        return tts_voice_pack_cli(argv[2], argv[3], argv[4]);
    }
    /* The recognizer's data file (recognizer_pack.h), from the model as it is
     * published, and the listing of its graphs: in every build, voice input or
     * not, for the same reason. */
    if (argc >= 2 && strcmp(argv[1], "--recognizer-pack") == 0) return stt_recognizer_pack_cli(argc, argv);
    /* The summary model's data file (summary_pack.h), from Qwen's published
     * files, quantised or (--full) not: in every build, summaries or not. */
    if (argc >= 2 && strcmp(argv[1], "--summary-pack") == 0) return sk_summary_pack_cli(argc, argv);
    /* The hand-run data tools and checks of the three models, as switches of
     * this binary rather than programs of their own: read-aloud's data and
     * pronunciation (tts_pack.h), the recognizer's parity and speed
     * (stt_check.h), the summary model's (sum_check.h). */
    if (argc >= 2 && strcmp(argv[1], "--tts-pack") == 0) return ocd_tts_pack_cli(argc - 1, argv + 1);
    if (argc >= 2 && strcmp(argv[1], "--stt-check") == 0) return ocd_stt_check_cli(argc - 1, argv + 1);
    if (argc >= 2 && strcmp(argv[1], "--sum-check") == 0) return ocd_sum_check_cli(argc - 1, argv + 1);
    /* The registry's views (config.h): the reference CONFIG.md carries, the
     * packaged environment file, and a check of this environment -- or of a
     * file, applied over it -- through the same loader the daemon starts with. */
    if (argc == 2 && strcmp(argv[1], "--config-reference") == 0) { ocd_config_print_reference(stdout); return 0; }
    if (argc == 2 && strcmp(argv[1], "--config-env") == 0) { ocd_config_print_env_template(stdout); return 0; }
    if (argc >= 2 && strcmp(argv[1], "--check-config") == 0) {
        char cfgerr[512];
        if (argc == 4 && strcmp(argv[2], "--env-file") == 0) {
            if (ocd_config_apply_env_file(argv[3], cfgerr, sizeof cfgerr) != 0) {
                fprintf(stderr, "openchimed: %s\n", cfgerr);
                return 1;
            }
        } else if (argc != 2) {
            fprintf(stderr, "usage: openchimed --check-config [--env-file PATH]\n");
            return 2;
        }
        if (ocd_config_load(cfgerr, sizeof cfgerr) != 0) { fprintf(stderr, "openchimed: config error: %s\n", cfgerr); return 1; }
        ocd_config_report(stdout);
        printf("openchimed: the configuration is complete; the daemon would start in %s mode\n",
               ocd_mode_name(ocd_config_get()->mode));
        return 0;
    }
    /* An app's manifest or package checked as an install would check it
     * (apppkg.h, docs/details/APPS.md §3), for its developer; and a package
     * signed with this workspace's app key, on its host (§8). */
    if (argc >= 2 && strcmp(argv[1], "--check-app") == 0) {
        if (argc != 3) { fprintf(stderr, "usage: openchimed --check-app PACKAGE\n"); return 2; }
        return ocd_apppkg_check_cli(argv[2], stdout, stderr);
    }
    if (argc >= 2 && strcmp(argv[1], "--sign-app") == 0) {
        if (argc != 3) { fprintf(stderr, "usage: openchimed --sign-app PACKAGE\n"); return 2; }
        return ocd_apppkg_sign_cli(argv[2]);
    }
    /* The workspace's history as files (wsexport.h, docs/details/EXPORT.md):
     * read from this configuration's database and file store, beside a running
     * daemon or not, into one signed file. */
    if (argc == 2 && strcmp(argv[1], "--mail-signin") == 0) return mail_signin_cli();
    if (argc == 2 && strcmp(argv[1], "--rotate-mail-key") == 0) return rotate_mail_key_cli();
    if (argc >= 2 && strcmp(argv[1], "--export") == 0) {
        if (argc != 3) { fprintf(stderr, "usage: openchimed --export FILE.tar.gz\n"); return 2; }
        return ocd_wsexport_cli(argv[2]);
    }
    if (argc >= 2 && strcmp(argv[1], "--check-export") == 0) {
        if (argc != 3 && argc != 4) { fprintf(stderr, "usage: openchimed --check-export FILE.tar.gz [FINGERPRINT]\n"); return 2; }
        return ocd_wsexport_check_cli(argv[2], argc == 4 ? argv[3] : NULL);
    }
    if (argc >= 2 && strcmp(argv[1], "--import") == 0) {
        if (argc != 3 && argc != 4) { fprintf(stderr, "usage: openchimed --import FILE.tar.gz [FINGERPRINT]\n"); return 2; }
        return ocd_wsimport_cli(argv[2], argc == 4 ? argv[3] : NULL);
    }
    /* Whether this daemon would run on the database at PATH, read-only and
     * writing nothing: the image's entrypoint asks before Litestream starts,
     * since Litestream exits 1 for any failure of the daemon it runs and the
     * refusal's own status would be lost (SCHEMA.md §1). No database
     * there is one this daemon would begin. */
    if (argc >= 2 && strcmp(argv[1], "--check-data") == 0) {
        if (argc != 3) { fprintf(stderr, "usage: openchimed --check-data PATH\n"); return 2; }
        if (access(argv[2], F_OK) != 0) return 0;
        sqlite3 *cdb = NULL;
        if (sqlite3_open_v2(argv[2], &cdb, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
            fprintf(stderr, "openchimed: %s: cannot open: %s\n", argv[2], cdb ? sqlite3_errmsg(cdb) : "out of memory");
            sqlite3_close(cdb);
            return 1;
        }
        int have = ocd_schema_version(cdb), newest = ocd_migrations[ocd_migrations_count - 1].version;
        sqlite3_close(cdb);
        if (have > newest) {
            fprintf(stderr, "openchimed: %s was written by a newer daemon (schema %d; this one knows up to %d); "
                            "run that one, or restore a copy this one wrote\n", argv[2], have, newest);
            return EXIT_DATA_TOO_NEW;
        }
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-V") == 0) {
            printf("openchimed %s (protocol %u)\n", OCW_BUILD_ID, (unsigned)OCW_PROTOCOL_VERSION);
            return 0;
        }
        fprintf(stderr, "openchimed: unknown argument '%s'\n", argv[i]);
        fprintf(stderr, "usage: openchimed [--version | --check-config [--env-file PATH] | --check-data PATH | --check-app PACKAGE | --sign-app PACKAGE | --export FILE | --check-export FILE [FINGERPRINT] | --import FILE [FINGERPRINT] | --config-reference | --config-env | --mail-signin | --rotate-mail-key]\n");
        fprintf(stderr, "configuration is read from the environment; see CONFIG.md\n");
        return 2;
    }

    g_stopwatch = ocd_stopwatch_new(OCD_STOP_WATCH_SECS * 1000ull, stop_overdue, NULL);
    if (!g_stopwatch || ocd_stopwatch_arm(g_stopwatch) != 0)
        fprintf(stderr, "openchimed: no bound on stopping: the stop watch did not start\n");
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN); /* a peer vanishing mid-write must not kill us */
    /* Everything the daemon writes -- the database, the identity, the
     * certificate and its key, the files -- is its owner's alone, whatever
     * umask it was started with. */
    umask(077);

    fprintf(stderr, "openchimed: build %s (protocol %u)\n", OCW_BUILD_ID, (unsigned)OCW_PROTOCOL_VERSION);

    /* All daemon config is read once, here, into the process-global ocd_config
     * (config.c). Subsystems read it via ocd_config_get(); nothing else touches
     * the environment. A fatal misconfiguration aborts before we open anything. */
    char cfgerr[256];
    if (ocd_config_load(cfgerr, sizeof cfgerr) != 0) {
        fprintf(stderr, "openchimed: config error: %s\n", cfgerr);
        return 1;
    }
    const ocd_config *cfg = ocd_config_get();
    ocd_activity_start(cfg->deployment_mode);   /* a managed box's only (activity.h) */
#ifdef OC_HARNESS
    /* The harness build: both clocks held from the start, the wall clock at
     * the run's instant and the monotonic one a day from zero, so every time
     * it stores and sends is the same on every run and every timer moves only
     * when the driver moves the clock (CLOCK_ADVANCE, TESTING.md §2.2c). */
    if (cfg->dev.harness_wall_ms) {
        ocs_clock_hold(86400000u, cfg->dev.harness_wall_ms);
        ocs_clock_settle_harness(1);
    }
#endif
    if (cfg->mode == OCD_MODE_DEVELOPMENT)
        fprintf(stderr, "openchimed: DEVELOPMENT MODE: the OPENCHIME_DEV_* inputs are read; for a box of your own, never a deployment\n");
    else if (cfg->mode == OCD_MODE_DEMO)
        fprintf(stderr, "openchimed: demo mode: the public demo workspace\n");

    /* Read-aloud's engine: the voice model built into this binary (ARCH-111).
     * Whether it is used at all is the operator's, through OPENCHIME_TTS.
     * Necessarily after the config is loaded. */
    {
        const ocd_tts_engine *tts_engine = ocd_tts_engine_for(OCD_TTS_LANG);
        if (!tts_engine && cfg->tts.enabled) {
            fprintf(stderr, "openchimed: no read-aloud voice for %s in this binary\n", OCD_TTS_LANG);
            return 2;
        }
        /* The voice data is files beside the daemon, not bytes inside it, so it
         * can be absent -- not installed, or from another build. That is not a
         * reason to refuse to start: read-aloud is simply off, clients are told so
         * and show nothing of it, and the log says why. */
        char why[256] = "";
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
        /* The harness's fixed engine, its data checked where the harness put
         * it as the model's is beside the daemon (TESTING.md §2.2c). */
        if (cfg->harness.speech && cfg->tts.enabled) {
            static const char *const files[] = { "voice.bin", NULL };
            tts_engine = ocd_tts_engine_harness();
            if (ocd_tts_data_verify(cfg->harness.speech_data ? cfg->harness.speech_data : "", OCD_TTS_HARNESS_VERSION,
                                   files, why, sizeof why) != 0) {
                fprintf(stderr, "openchimed: read-aloud is off: %s\n", why);
                tts_engine = NULL;
            }
        } else
#endif
        if (tts_engine && cfg->tts.enabled && !ocd_tts_data_ready(why, sizeof why)) {
            fprintf(stderr, "openchimed: read-aloud is off: %s\n", why);
            tts_engine = NULL;
        }
        ocd_netloop_set_tts(tts_engine);
        ocd_netloop_set_export(ocd_export_codecs_builtin());   /* NULL unless built with EXPORT=1 */
    }
    /* The codecs a call's recording is made with (CALLS.md §8): NULL unless
     * built with CALLREC=1, and then nobody records a call here. */
    ocd_netloop_set_callrec(ocd_callrec_codecs_builtin());
    /* Voice input's engine (ARCH-112): the recognizer built into this binary,
     * its data beside it in a directory of its own. Absent data turns voice input
     * off -- clients are told and show nothing -- and nothing else. */
    {
        const ocd_stt_engine *stt_engine = cfg->stt.enabled ? ocd_stt_engine_for(OCD_STT_LANG) : NULL;
        char why[256] = "";
        /* Off by the operator is a reason too: the log says so, as it does for
         * read-aloud, so an operator looking for the microphone finds why. */
        if (!cfg->stt.enabled) fprintf(stderr, "openchimed: voice input is off: OPENCHIME_STT is off\n");
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
        if (cfg->harness.speech && cfg->stt.enabled) {
            static const char *const files[] = { "model.bin", NULL };
            stt_engine = ocd_stt_engine_harness(cfg->harness.stt_say);
            if (ocd_tts_data_verify(cfg->harness.speech_data ? cfg->harness.speech_data : "", "harness-1",
                                   files, why, sizeof why) != 0) {
                fprintf(stderr, "openchimed: voice input is off: %s\n", why);
                stt_engine = NULL;
            }
        } else
#endif
        if (stt_engine && !ocd_stt_data_ready(why, sizeof why)) {
            fprintf(stderr, "openchimed: voice input is off: %s\n", why);
            stt_engine = NULL;
        }
        if (cfg->stt.enabled && !stt_engine && !why[0])
            fprintf(stderr, "openchimed: voice input is off: no recognizer for %s in this binary\n", OCD_STT_LANG);
        ocd_netloop_set_stt(stt_engine);
    }
    const char *db_path = cfg->db_path, *cert_path = cfg->tls_cert, *key_path = cfg->tls_key;
    int health_port = cfg->health_port > 0 ? cfg->health_port : -1, proto_port = cfg->proto_port;
    fprintf(stderr, "openchimed: deployment=%s workspace=\"%s\"\n",
            ocd_deploy_mode_name(cfg->deployment_mode),
            cfg->workspace_name && cfg->workspace_name[0] ? cfg->workspace_name : "(unset)");

    /* The data directory (CONFIG.md): made if absent, one level, as its
     * contents are; its parent is the deployment's. */
    if (mkdir(cfg->data_dir, 0700) != 0 && errno != EEXIST) {
        fprintf(stderr, "openchimed: OPENCHIME_DATA_DIR=%s: cannot create: %s\n", cfg->data_dir, strerror(errno));
        return 1;
    }

    /* DB-writer thread: opens the connection and applies migrations before we
     * serve any traffic (ARCH-27). Fatal if it can't. */
    /* The identity (ARCH-66b) is a database of its own in identity/ beside the
     * data: replicated apart from it, so the data can be begun again or
     * restored while the certificate, the enrollment and the keys stay. */
    char identity_dir[1100], identity_path[1200];
    snprintf(identity_dir, sizeof identity_dir, "%s/identity", cfg->data_dir);
    snprintf(identity_path, sizeof identity_path, "%s/identity.db", identity_dir);
    if (mkdir(identity_dir, 0700) != 0 && errno != EEXIST) {
        fprintf(stderr, "openchimed: %s: cannot create: %s\n", identity_dir, strerror(errno));
        return 1;
    }
    ocd_dbwriter_boot boot = { .identity_path = identity_path,
                              .factor_key_file = cfg->auth_local ? cfg->factor_key_file : NULL };
    ocd_dbwriter *db = ocd_dbwriter_start_boot(db_path, &boot);
    pthread_mutex_lock(&g_writer_mu);
    g_writer = db;
    pthread_mutex_unlock(&g_writer_mu);
    if (!db && boot.too_new) {
        fprintf(stderr, "openchimed: the database was written by a newer daemon; run that one, or restore a "
                        "copy this one wrote\n");
        return EXIT_DATA_TOO_NEW;
    }
    if (!db) { fprintf(stderr, "openchimed: DB init failed\n"); return 1; }

    /* Registered-user cap (AUTH.md §2): 0/unset = unlimited
     * (self-hosted). */
    ocd_dbwriter_set_max_users(db, cfg->max_users);

    /* A managed workspace's first boot opens with a welcome in #general: its
     * topic and description, nothing authored. Before the accounts below, which
     * would otherwise create the channel bare; a later boot finds it made. */
    /* A demo workspace (AUTH.md §8.12): its rules, and at first start its
     * sample content -- before the welcome, so #general says what the demo is. */
    if (cfg->mode == OCD_MODE_DEMO) {
        ocd_dbwriter_set_demo(db, 1);
        ocd_netloop_set_demo_terms(cfg->demo_terms_url);
        if (ocd_dbwriter_seed_demo(db, cfg->workspace_name))
            fprintf(stderr, "openchimed: demo mode: the sample channels and messages written\n");
    }
    if (ocd_dbwriter_welcome_general(db, (int)cfg->deployment_mode, cfg->workspace_name))
        fprintf(stderr, "openchimed: #general created with its welcome\n");

    /* Optionally provision local accounts before serving (AUTH.md §2). */
    bootstrap_users(db, cfg->dev.users);

    /* Enrollment, the connection to the OpenChime services (ARCH-84, AUTH.md
     * §3.6). Gated on OPENCHIME_ENROLL_URL — the
     * operator opting this box into central. On first boot: generate a
     * keypair + opaque audience, persist them, and print an enrollment code to
     * enter on central's enrollment page. Then (if pending) call out to central to prove
     * possession and activate. The daemon-generated audience feeds OIDC below. */
    char *enroll_privkey = NULL, *enroll_audience = NULL;
    int enroll_active = 0;
    const char *enroll_url = cfg->enroll.url;
    /* A managed box (AUTH.md §8.7): started with OPENCHIME_MANAGED_AUDIENCE and
     * a one-time ticket. Exactly one party mints an audience, so
     * this path generates a key and nothing else — and a stored audience that is
     * not the one it was started with stops the boot rather than being replaced.
     * The claim itself waits until the daemon is serving (on_serving). */
    const char *ticket = cfg->enroll.ticket;
    int managed_claim = enroll_url && *enroll_url && ticket && *ticket &&
                        cfg->oidc.audience && *cfg->oidc.audience;
    if (managed_claim) {
        if (ocd_dbwriter_load_enrollment(db, &enroll_privkey, &enroll_audience, &enroll_active)) {
            if (strcmp(enroll_audience, cfg->oidc.audience) != 0) {
                fprintf(stderr, "openchimed: this box holds audience %s but was started with %s; "
                                "refusing to run as two workspaces\n",
                        enroll_audience, cfg->oidc.audience);
                ocd_dbwriter_stop(db); return 1;
            }
        } else {
            char pk[1024], unused[128];
            if (ocd_enroll_generate(pk, sizeof pk, unused, sizeof unused) != 0 ||
                !ocd_dbwriter_store_enrollment(db, pk, cfg->oidc.audience, 0)) {
                fprintf(stderr, "openchimed: enrollment key generation failed\n");
                ocd_dbwriter_stop(db); return 1;
            }
            enroll_privkey = strdup(pk);
            enroll_audience = strdup(cfg->oidc.audience);
        }
    } else if (enroll_url && *enroll_url) {
        if (!ocd_dbwriter_load_enrollment(db, &enroll_privkey, &enroll_audience, &enroll_active)) {
            char pk[1024], aud[128], code[2048];
            if (ocd_enroll_generate(pk, sizeof pk, aud, sizeof aud) == 0 &&
                ocd_dbwriter_store_enrollment(db, pk, aud, 0)) {
                enroll_privkey = strdup(pk);
                enroll_audience = strdup(aud);
                if (ocd_enroll_build_code(pk, aud, code, sizeof code) == 0) {
                    fprintf(stderr, "openchimed: enrollment code (enter it on central's "
                                    "enrollment page): %s\n", code);
                }
            } else {
                fprintf(stderr, "openchimed: enrollment key generation failed\n");
            }
        }
        /* Try to activate, once: the operator enters the code on central's enrollment page
         * and the next boot finds it claimed. */
        if (enroll_audience && enroll_privkey && !enroll_active) {
            ocd_enroll_result er = ocd_enroll_activate(enroll_url, enroll_audience, enroll_privkey);
            if (er == OCD_ENROLL_ACTIVE) {
                ocd_dbwriter_store_enrollment(db, enroll_privkey, enroll_audience, 1);
                enroll_active = 1;
                fprintf(stderr, "openchimed: enrollment activated (audience=%s)\n", enroll_audience);
            } else if (er == OCD_ENROLL_PENDING) {
                fprintf(stderr, "openchimed: enrollment pending: enter the code on "
                                "central's enrollment page; activation retries on next boot\n");
            } else {
                fprintf(stderr, "openchimed: enrollment activation failed (central unreachable?)\n");
            }
        }
    }

    /* Which built-in sources are on (AUTH.md §8.8): OPENCHIME_AUTH, parsed by
     * the loader. */
    int want_local = cfg->auth_local, want_relay = cfg->auth_relay;
    ocd_dbwriter_set_local_enabled(db, want_local);
    ocd_dbwriter_set_local_mfa(db, cfg->local_mfa);
    /* Passkeys only where a CA vouches for the name (publish_passkey_names);
     * a name adopted from central joins them when it is taken, below. */
    publish_passkey_names(cfg, NULL);
    /* A demo's visitors sign in for a day (AUTH.md §8.12); everyone else for
     * the constant's thirty. */
    ocd_dbwriter_set_session_policy(db, cfg->mode == OCD_MODE_DEMO ? OCD_DEMO_SESSION_TTL_MS : OCD_SESSION_TTL_MS,
                                   OCD_SESSION_IDLE_MS);

    /* The factor key (AUTH.md §8.6), settled as the store started: kept in the
     * identity, apart from the data, so a copy of the data alone gives away no
     * second step. If it cannot be had, the daemon serves on and no second step
     * can be passed -- refusing those sign-ins rather than passing them. */
    if (want_local) {
        if (boot.factor == 1) fprintf(stderr, "openchimed: made the factor key, kept in %s\n", identity_path);
        else if (boot.factor == 2) fprintf(stderr, "openchimed: took the factor key %s into %s\n",
                                           cfg->factor_key_file, identity_path);
        else if (boot.factor < 0) {
            ocd_dbwriter_set_factor_key(db, NULL);
            fprintf(stderr, "openchimed: no factor key (%s): local accounts with a second step cannot sign in\n",
                    boot.factor_why);
        }
    }

    /* The relay source (AUTH.md §3): the central service this box is enrolled
     * with. Its issuer is the origin it enrolled at, its audience the
     * enrollment's, and its keys the ones it publishes at <issuer>/jwks, read at
     * boot and daily (§3.3); a managed box may hold one pinned beneath them.
     * The issuer is a path under the origin (central.h); the origin itself
     * stays the relay's address, for the authorize URL and the demo's terms. */
    ocd_relaykeys *relay_keys = NULL;
    if (want_relay) {
        char origin[256] = "";
        {
            const char *scheme = strstr(cfg->enroll.url, "://");
            const char *path = scheme ? strchr(scheme + 3, '/') : NULL;
            size_t n = path ? (size_t)(path - cfg->enroll.url) : strlen(cfg->enroll.url);
            if (scheme && n < sizeof origin) { memcpy(origin, cfg->enroll.url, n); origin[n] = '\0'; }
        }
        const char *aud = enroll_audience;
        if (!origin[0] || !aud) {
            fprintf(stderr, "openchimed: OPENCHIME_AUTH=relay: this box has no enrollment to sign in through\n");
            ocd_dbwriter_stop(db); return 1;
        }
        char issuer[300];
        snprintf(issuer, sizeof issuer, "%s" OCW_CENTRAL_OIDC, origin);
        if (ocd_dbwriter_configure_oidc(db, issuer, aud, cfg->oidc.pubkey, origin) != 0) {
            fprintf(stderr, "openchimed: OIDC configuration failed\n");
            ocd_dbwriter_stop(db); return 1;
        }
        char why[256];
        if (ocd_dbwriter_configure_join_rules(db, cfg->oidc.allow, why, sizeof why) != 0) {
            fprintf(stderr, "openchimed: OPENCHIME_JOIN: %s\n", why);
            ocd_dbwriter_stop(db); return 1;
        }
        ocd_dbwriter_set_email_link(db, 0);
        if (!cfg->oidc.allow || !cfg->oidc.allow[0])
            fprintf(stderr, "openchimed: OPENCHIME_JOIN is unset: nobody new may join "
                            "by signing in except through an invite\n");
        fprintf(stderr, "openchimed: OIDC mode (issuer=%s audience=%s)\n", issuer, aud);
        char url[320];
        snprintf(url, sizeof url, "%s/jwks", issuer);
        relay_keys = ocd_relaykeys_start(url, db);
        if (!relay_keys) fprintf(stderr, "openchimed: the relay's published keys will not be read\n");
    }

    /* Direct connections (AUTH.md §8.5): the operator's own providers, each a
     * source. Who may join is the same rule set the relay's sign-ins answer to,
     * read here too when there is no relay. */
    ocd_oidcrp *rp = NULL;
    if (cfg->n_connect > 0) {
        if (!want_relay) {
            char why[256];
            if (ocd_dbwriter_configure_join_rules(db, cfg->oidc.allow, why, sizeof why) != 0) {
                fprintf(stderr, "openchimed: OPENCHIME_JOIN: %s\n", why);
                ocd_dbwriter_stop(db); return 1;
            }
            /* As the relay's start says it: the operator learns who may come in. */
            if (!cfg->oidc.allow || !cfg->oidc.allow[0])
                fprintf(stderr, "openchimed: OPENCHIME_JOIN is unset: nobody new may join "
                                "by signing in except through an invite\n");
        }
        const char *iss[OCD_OIDC_MAX_CONNECT];
        for (int i = 0; i < cfg->n_connect; i++) iss[i] = cfg->connect[i].issuer;
        ocd_dbwriter_set_direct_issuers(db, iss, cfg->n_connect);
        rp = ocd_oidcrp_start(cfg->connect, cfg->n_connect, db);
        if (!rp) { fprintf(stderr, "openchimed: cannot start: the sign-in provider worker\n"); ocd_dbwriter_stop(db); return 1; }
        ocd_netloop_set_direct(rp, cfg->connect, cfg->n_connect);
        for (int i = 0; i < cfg->n_connect; i++)
            fprintf(stderr, "openchimed: sign-in with %s (%s) as oidc-%d\n", cfg->connect[i].label,
                    cfg->connect[i].issuer, i + 1);
    }

    /* The OpenChime services on the enrollment (ARCH-85): started now when the
     * binding is already active, or by the claim once the daemon serves. A box
     * that is not enrolled has neither. */
    services svc;
    memset(&svc, 0, sizeof svc);
    pthread_mutex_init(&svc.adopt_mu, NULL);
    svc.db = db;
    svc.cfg = cfg;
    svc.privkey = enroll_privkey;
    svc.audience = enroll_audience;
    enroll_privkey = enroll_audience = NULL;   /* svc owns them now */
    svc.active = enroll_active;
    /* A certificate through central needs a binding to ask with. */
    if (cfg->tls_src.source == OCD_TLS_SRC_CENTRAL && !(svc.privkey && svc.audience)) {
        fprintf(stderr, "openchimed: OPENCHIME_TLS=central needs an enrollment "
                        "(OPENCHIME_ENROLL_URL); refusing to start without one\n");
        ocd_dbwriter_stop(db); return 1;
    }
    if (svc.privkey && svc.audience) {
        if (enroll_active) start_services(&svc);
        else if (managed_claim) svc.ticket = ticket;
    }
    if (cfg->webhook_forwarding && !enroll_active && !svc.ticket)
        fprintf(stderr, "openchimed: OPENCHIME_WEBHOOK_FORWARDING is on, but this workspace has no "
                        "active enrollment; webhooks reach it only directly\n");
    mail_addresses(&svc);
    if (cfg->previews.enabled) pdf_font();
    if (cfg->mail.central || cfg->mail.imap_host[0] || cfg->mail.webhook_secret[0]) {
        if ((cfg->mail.imap_host[0] || cfg->mail.webhook_secret[0]) && !cfg->mail.format[0]) {
            fprintf(stderr, "openchimed: receiving email needs OPENCHIME_MAIL_ADDRESS_FORMAT; refusing to start without it\n");
            ocd_dbwriter_stop(db); return 1;
        }
        ocd_netloop_mail(mail_start, &svc, 1);
    }
    if (cfg->email.provider == OCD_EMAIL_OPENCHIME && !(svc.privkey && svc.audience)) {
        fprintf(stderr, "openchimed: OPENCHIME_EMAIL_PROVIDER=openchime needs an enrollment "
                        "(OPENCHIME_ENROLL_URL); refusing to start without one\n");
        ocd_dbwriter_stop(db); return 1;
    }
    if (cfg->email.provider == OCD_EMAIL_SMTP && (!cfg->email.smtp_host[0] || !cfg->email.from[0] || strncmp(cfg->email.links, "https://", 8) != 0)) {
        fprintf(stderr, "openchimed: OPENCHIME_EMAIL_PROVIDER=smtp needs OPENCHIME_SMTP_HOST, OPENCHIME_EMAIL_FROM and "
                        "OPENCHIME_EMAIL_LINKS (https://...); refusing to start without them\n");
        ocd_dbwriter_stop(db); return 1;
    }
    if (!enroll_active && !svc.ticket) email_start(&svc, 0);      /* a box on its own; an enrolled one's starts with the rest */
    if (cfg->invite_mail && !enroll_active && !svc.ticket && cfg->email.provider != OCD_EMAIL_SMTP)
        fprintf(stderr, "openchimed: OPENCHIME_INVITE_MAIL is on, but this workspace has no "
                        "active enrollment and no mail server of its own; invitations are shared by copying them\n");
    ocd_netloop_set_ready(on_serving, &svc);

    /* Link unfurls (REQ-222, ARCH-105): always on, no switch. The worker
     * fetches previews off the hot path; its SSRF gate is what makes
     * user-supplied destinations safe to dial at all. */
    ocd_unfurler *unfurler = ocd_unfurler_start(db);
    if (unfurler) ocd_netloop_set_unfurler(unfurler);
    else fprintf(stderr, "openchimed: unfurl worker failed to start\n");
    /* Channels' feeds (REQ-403): fetched through the same gate. */
    ocd_feed_worker *feeds = ocd_feed_worker_start(db, NULL, NULL);
    if (feeds) ocd_netloop_set_feed_worker(feeds);
    else fprintf(stderr, "openchimed: feed worker failed to start\n");

    /* First-run bootstrap (REQ-024, local mode only): if there is no owner yet
     * and none was provisioned via OPENCHIME_DEMO_USERS, mint a one-time owner
     * setup token and print it once: the operator redeems it on the sign-up
     * page to create the first owner, no pre-existing admin needed. */
    if (ocd_dbwriter_auth_methods(db) & OCW_AUTH_LOCAL) {
        uint8_t stok[OCW_INVITE_TOKEN_LEN];
        if (ocd_dbwriter_setup_invite(db, stok)) {
            fprintf(stderr, "openchimed: no owner yet: first-run setup token "
                            "(the invitation that creates the owner, on the sign-up page): ");
            for (size_t i = 0; i < OCW_INVITE_TOKEN_LEN; i++) fprintf(stderr, "%02x", stok[i]);
            fprintf(stderr, "\n");
        }
    }

    /* TLS identity (ARCH-10). A persisted cert+key in the DB (ARCH-66b) is
     * restored to the cert/key files first, so a database moved or restored onto
     * a new box keeps the same fingerprint instead of generating a new,
     * pin-breaking one. If none is stored, the first-run generation below
     * creates one and we persist it. */
    char *stored_cert = NULL, *stored_key = NULL;
    /* The operator's own certificate (OPENCHIME_TLS=file) is theirs:
     * neither overwritten from the database nor kept in it. */
    int own_files = cfg->tls_src.source == OCD_TLS_SRC_FILE;
    int had_identity = !own_files && ocd_dbwriter_load_identity(db, &stored_cert, &stored_key);
    if (had_identity &&
        (write_file(cert_path, stored_cert) != 0 || write_file(key_path, stored_key) != 0)) {
        fprintf(stderr, "openchimed: warning: could not restore TLS identity to disk\n");
    }
    free(stored_cert); free(stored_key);

    /* Self-signed cert on first run, reused thereafter (ARCH-10). */
    ocn_tls_server tls;
    if (ocn_tls_server_init(&tls, cert_path, key_path) != 0) {
        fprintf(stderr, "openchimed: TLS init failed\n");
        ocd_dbwriter_stop(db);
        return 1;
    }

    /* First run (nothing was persisted): capture the just-generated (or
     * pre-existing on-disk) identity into the DB so a later restore reloads it. */
    if (!had_identity && !own_files) {
        char *cert = read_file(cert_path), *key = read_file(key_path);
        if (cert && key && !ocd_dbwriter_store_identity(db, cert, key))
            fprintf(stderr, "openchimed: warning: could not persist TLS identity\n");
        free(cert); free(key);
    }

    /* A CA-issued certificate kept from before (migration 0049) is presented at
     * once, if it is from the source now configured, for the names now
     * configured, and not run out; the worker renews it when due. Otherwise the
     * identity above is presented until the worker obtains one. */
    svc.tls = &tls;
    ocd_dbwriter_load_tls_state(db, &svc.kept);
    {
        const ocd_tls_state *k = &svc.kept;
        const char *want = cfg->tls_src.source == OCD_TLS_SRC_ACME ? "acme"
                         : cfg->tls_src.source == OCD_TLS_SRC_CENTRAL ? "central" : NULL;
        uint64_t now = ocs_clock_wall_s() * 1000ull;
        int usable = want && k->source && !strcmp(k->source, want) && k->chain_pem && k->key_pem &&
                     k->not_after_ms > now &&
                     (cfg->tls_src.source != OCD_TLS_SRC_ACME || (k->names && !strcmp(k->names, cfg->tls_src.names))) &&
                     /* Moved to a new address: the kept certificate does not name it,
                      * so central is asked for one that does (both names, during the move). */
                     (cfg->tls_src.source != OCD_TLS_SRC_CENTRAL || !cfg->workspace_address[0] ||
                      ocd_certs_names_include(k->names, cfg->workspace_address));
        if (usable && ocn_tls_server_use(&tls, k->chain_pem, strlen(k->chain_pem), k->key_pem, strlen(k->key_pem)) == 0) {
            fprintf(stderr, "openchimed: TLS certificate for %s (kept)\n", k->names);
            if (adopts_names(cfg)) set_adopted(&svc, k->names, k->not_after_ms);
        } else {
            svc.kept.issued_ms = svc.kept.not_after_ms = 0;    /* nothing to renew: obtain one */
        }
    }

    /* /healthz and the landing page (ARCH-25): served by the loop's HTTP stack
     * on the I/O threads, only while it serves. */
    ocd_netloop_set_health_port(health_port);

    /* Call media (REQ-150/151, ARCH-18/73): bind the relay's UDP socket here, so
     * the port to advertise is known, and hand it to the net loop, whose relay
     * runs on it. A socket that cannot be bound leaves calls refused. */
    int audio_udp = -1;
    {
        int uport = cfg->proto_port;   /* the same number as TLS, on UDP (AUDIO.md §4) */
        const char *op = "socket";
        audio_udp = ocd_listen_bind(SOCK_DGRAM, uport, cfg->mode == OCD_MODE_DEVELOPMENT && cfg->dev.loopback, &op);
        if (audio_udp >= 0) {
            struct sockaddr_storage ua; socklen_t sl = sizeof ua;
            getsockname(audio_udp, (struct sockaddr *)&ua, &sl);
            unsigned aport = ntohs(ua.ss_family == AF_INET6 ? ((struct sockaddr_in6 *)&ua)->sin6_port
                                                           : ((struct sockaddr_in *)&ua)->sin_port);
            ocd_netloop_set_audio(audio_udp, (uint16_t)aport);
            fprintf(stderr, "openchimed: call relay on UDP :%u\n", aport);
        } else {
            fprintf(stderr, "openchimed: call relay %s on UDP :%d: %s; calls are off\n",
                    op, uport, strerror(errno));
        }
    }

    /* One memory budget for the heavy work, before any of it can start
     * (heavy_budget.h). */
    {
        const char *from = "the machine's memory";
        uint64_t mem = ocd_heavy_machine_bytes(&from);
        uint64_t hb = ocd_heavy_budget_bytes(mem, (uint64_t)(cfg->heavy_memory_mb > 0 ? cfg->heavy_memory_mb : 0));
        ocd_heavy *heavy = ocd_heavy_new(hb);
        ocd_heavy_set_global(heavy);
        if (cfg->heavy_memory_mb > 0)
            fprintf(stderr, "openchimed: heavy work may hold %llu MiB at once (OPENCHIME_HEAVY_MEMORY_MB)\n", (unsigned long long)(hb >> 20));
        else
            fprintf(stderr, "openchimed: heavy work may hold %llu MiB at once, 60%% of %s (%llu MiB)\n",
                    (unsigned long long)(hb >> 20), from, (unsigned long long)(mem >> 20));
    }
    /* Summaries, when the operator turned them on (REQ-310): brought up beside
     * the loop, which serves meanwhile. */
    sum_up sumu;
    memset(&sumu, 0, sizeof sumu);
    sumu.db = db;
    sumu.db_path = db_path;
    sumu.cfg = cfg;
    if (cfg->summary.mode != OCD_SUMMARY_OFF) {
        /* Offered from the start: a request made while the model loads waits
         * in the queue for it. A build without the local model has nothing to
         * bring up for it, and offers nothing. */
            ocd_netloop_summary_starting();
        OCD_HARNESS_WORK_BEGIN();
        sumu.started = pthread_create(&sumu.thread, NULL, sum_bring_up, &sumu) == 0;
        if (!sumu.started) OCD_HARNESS_WORK_END();
        if (!sumu.started) ocd_netloop_summary_failed();
        if (!sumu.started) fprintf(stderr, "openchimed: summaries are off: cannot start their thread\n");
    }

    /* Serve the binary protocol until a shutdown signal. */
    {   /* The web client this daemon serves (webapp.h): beside the binary, as
         * the voice data is. Its absence is a note, not a fault. */
        char exe[1024] = "", werr[256] = "";
        ocd_tts_exe_dir(exe, sizeof exe);
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
        if (cfg->harness.web && cfg->harness.web[0]) snprintf(exe, sizeof exe, "%s", cfg->harness.web);   /* the run's files */
#endif
        if (ocd_webapp_load(exe, werr, sizeof werr)) fprintf(stderr, "web client: serving /app/\n");
        else fprintf(stderr, "web client: not served (%s)\n", werr);
    }
    /* Outgoing webhooks' deliveries (docs/details/WEBHOOKS.md), off the loop:
     * only with the factor key, which their secrets are sealed under. */
    ocd_webhooks_out *owh = NULL;
    {
        uint8_t fk[OCD_FACTOR_KEY_LEN];
        if (ocd_dbwriter_factor_key(db, fk) == 0) owh = ocd_webhooks_out_start(fk, NULL, NULL, NULL);
        for (volatile uint8_t *z = fk; z < fk + sizeof fk; z++) *z = 0;
        if (!owh) fprintf(stderr, "openchimed: outgoing webhooks are off: no factor key, or no worker\n");
        ocd_netloop_set_webhooks_out(owh);
    }
    /* In-workspace apps' runtime (apprt.h), its calls to the loop through
     * the bindings (apprt.bindings.c). */
    ocd_apphost *apphost = ocd_apphost_new(ocd_netloop_apprt_loop, NULL);
    ocd_apprt *apprt = NULL;
    if (apphost) {
        ocd_apprt_limits al;
        ocd_apprt_limits_default(&al, 1);
        al.total_heap = (size_t)ocd_config_get()->apps.heap_mb << 20;
        ocd_apprt_host ah = { apphost, ocd_apphost_call, ocd_netloop_apprt_quarantined, ocd_netloop_apprt_done, ocd_apprt_prelude() };
        apprt = ah.prelude ? ocd_apprt_new(&al, &ah) : NULL;
        if (!apprt) fprintf(stderr, "openchimed: in-workspace apps are off: their runtime did not start\n");
        else ocd_apprt_enable(apprt, ocd_config_get()->apps.runtime);
    }
    ocd_netloop_set_apprt(apprt, apprt ? apphost : NULL);
    stop_stage("the net loop and its connections");
    int served = ocd_netloop_run(proto_port, &tls, db, &g_stop);
    ocd_netloop_set_apprt(NULL, NULL);
    ocd_apprt_free(apprt);
    ocd_apphost_free(apphost);
    if (audio_udp >= 0) close(audio_udp);

    /* Tear down either way — a daemon that could not start still holds a
     * database handle, a TLS context and two worker threads. A claim still
     * trying sees the stop flag and ends; the emitters it may have started go
     * with the rest. */
    g_stop = 1;
    stop_stage("the enrollment claim and the reports to central");
    naps_wake();
    if (svc.claiming) pthread_join(svc.claim, NULL);
    ocd_address_report_stop(svc.addr);
    ocd_activity_report_stop(svc.activity);
    ocd_netloop_set_enrollment(NULL, NULL);
    ocd_certs_stop(svc.certs);
    ocd_tls_state_free(&svc.kept);
    pthread_mutex_destroy(&svc.adopt_mu);
    stop_stage("push, email, webhooks and invitations");
    ocd_netloop_set_push(NULL);
    ocd_netloop_set_email(NULL, NULL);
    ocd_netloop_set_hookfwd(NULL);
    ocd_netloop_set_central_invites(NULL);
    ocd_central_invites_stop(svc.central_invites);
    ocd_netloop_set_release_notes(NULL);
    ocd_release_notes_stop(svc.release_notes);
    ocd_netloop_set_webhooks_out(NULL);
    ocd_webhooks_out_stop(owh);
    ocd_push_stop(svc.push);
    ocd_email_stop(svc.email);
    if (svc.mail_central) { ocd_hookfwd_on("mail", NULL, NULL); ocd_hookfwd_on("ready", NULL, NULL); }
    ocd_netloop_mail_stop();
    stop_stage("mail into the workspace");
    ocd_mail_in_stop(svc.mail_in);       /* the loop answers no more: before the threads that wait on it are joined */
    ocd_mail_box_stop(svc.mail_box);
    ocd_mail_central_stop(svc.mail_central);
    ocd_mail_in_close(svc.mail_in);
    ocd_email_central_close(svc.email_central);
    ocd_smtp_close(svc.smtp);
    ocd_mailauth_close(svc.mailauth);
    ocd_hookfwd_stop(svc.hookfwd);
    free(svc.privkey);
    free(svc.audience);
    stop_stage("link previews, feeds and sign-in providers");
    ocd_unfurler_stop(unfurler);
    ocd_feed_worker_stop(feeds);
    ocd_oidcrp_stop(rp);
    ocd_relaykeys_stop(relay_keys);
    ocn_tls_server_free(&tls);
    /* Summaries before the writer: the worker may be waiting on it. */
    stop_stage("the summaries");
    ocd_netloop_set_summary(NULL);
    if (sumu.started) pthread_join(sumu.thread, NULL);
    ocd_sum_worker_stop(sumu.worker);
    stop_stage("the database writer");
    pthread_mutex_lock(&g_writer_mu);
    g_writer_stopping = 1;
    pthread_mutex_unlock(&g_writer_mu);
    ocd_dbwriter_stop(db);
    ocd_stopwatch *sw = g_stopwatch;          /* stopped in time; a later signal finds none */
    g_stopwatch = NULL;
    ocd_stopwatch_free(sw);

    /* THE EXIT CODE IS THE POINT. `ocd_netloop_run` returning -1 means the
     * daemon never served, and saying so is what changes the behaviour of
     * whatever started it: under `Type=simple` a clean 0 is read as "ran and
     * finished", so `Restart=on-failure` does not fire and a daemon that cannot
     * open its blob store stops and stays stopped, with `systemctl status`
     * showing no error at all.
     *
     * The health check no longer hides it: `/healthz` is served by the loop, so
     * a daemon whose loop never started never answers healthy (ARCH-25). */
    if (served < 0) {
        fprintf(stderr, "openchimed: exiting: the server never started\n");
        return 1;
    }
    fprintf(stderr, "openchimed: shutdown complete\n");
    return 0;
}
