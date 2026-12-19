/* In-workspace and external apps for the nightly flows (docs/details/APPS.md):
 * a package signed with the workspace's own key, installed by alice over the
 * wire as the admin console installs one (the console itself is the admin
 * suite's), asked into a channel, and run by a command. */
#ifndef OC_NIGHTLY_APPKIT_H
#define OC_NIGHTLY_APPKIT_H

#include "driver.h"
#include "roomkit.h"

#include <fcntl.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "ocw/protocol.h"
#include "ocd/apppkg.h"
#include "ocd/exportkey.h"
#include "ocd/tgz.h"

/* A package of `mf` (and `entry`, `code`, when given), signed with the workspace's own key as `openchimed
 * --sign-app` signs it on the server: its bytes (heap) and length. */
static inline uint8_t *apps_package(const char *data_dir, const char *mf, const char *entry, const void *code, size_t code_len, size_t *len) {
    char ident[700], pem[OCD_EXPORTKEY_PEM];
    snprintf(ident, sizeof ident, "%s/identity/identity.db", data_dir);
    sqlite3 *db = NULL;
    uint8_t *b = NULL;
    char *sql = sqlite3_mprintf("ATTACH %Q AS ident;", ident);
    int ok = sqlite3_open(":memory:", &db) == SQLITE_OK && sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK &&
             ocd_appkey_load(db, 0, 0, pem) == 0;
    sqlite3_free(sql);
    sqlite3_close(db);
    if (!ok) return NULL;
    int fd = memfd_create("pkg", MFD_CLOEXEC), out = memfd_create("signed", MFD_CLOEXEC);
    ocd_tgz *t = ocd_tgz_create(fd, 0);
    ocd_tgz_file(t, "manifest.json", strlen(mf));
    ocd_tgz_data(t, mf, strlen(mf));
    if (entry) { ocd_tgz_file(t, entry, code_len); ocd_tgz_data(t, code, code_len); }
    ocd_tgz_finish(t);
    ocd_tgz_free(t);
    lseek(fd, 0, SEEK_SET);
    ocd_apppkg p;
    if (ocd_apppkg_read(fd, &p, NULL, 0) == 0) {
        if (ocd_apppkg_write_signed(out, &p, pem, NULL, 0) == 0) {
            off_t n = lseek(out, 0, SEEK_END);
            lseek(out, 0, SEEK_SET);
            if (n > 0 && (b = malloc((size_t)n)) && read(out, b, (size_t)n) != (ssize_t)n) { free(b); b = NULL; }
            *len = b ? (size_t)n : 0;
        }
        ocd_apppkg_free(&p);
    }
    for (volatile char *z = pem; z < pem + sizeof pem; z++) *z = 0;
    close(fd); close(out);
    return b;
}

/* `p`'s next frame of `want`: 0 with it in `*rr`, or the ERROR's code, or -1. */
static inline int app_wire_until(person *p, uint16_t want, ocw_rbuf *rr) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    for (int i = 0; i < 2000; i++) {
        ocw_header h;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, rr);
        if (t < 0) return -1;
        if (t == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(rr, &e) == OCW_OK ? (int)e.code : -1; }
        if (t == (int)want) return 0;
    }
    return -1;
}

/* The package of `mf` (and `entry`'s `code`) uploaded by alice and approved:
 * its install and bot, and for an external app its bot token (into `token`,
 * when given). 0, or -1. */
static inline int app_install(room *r, const char *mf, const char *entry, const void *code, size_t code_len,
                              uint64_t *install, uint64_t *bot, char *token, size_t tcap) {
    char data[700];
    snprintf(data, sizeof data, "%s/data", r->f.d->dir);
    size_t len = 0;
    uint8_t *pkg = apps_package(data, mf, entry, code, code_len, &len);
    if (!pkg) return -1;
    static uint8_t buf[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w;
    for (size_t off = 0; off < len; off += OCW_APP_PIECE) {
        size_t n = len - off < OCW_APP_PIECE ? len - off : OCW_APP_PIECE;
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_app_upload u = { (uint32_t)len, (uint32_t)off, { pkg + off, n } };
        if (ocw_encode_app_upload(&w, OCW_PROTOCOL_VERSION, &u) != OCW_OK || ui_wire_send(&r->alice.w, buf, w.len) != 0) { free(pkg); return -1; }
    }
    free(pkg);
    ocw_rbuf rr;
    ocw_app_info info;
    if (app_wire_until(&r->alice, OCW_MSG_APP_INFO, &rr) != 0 || ocw_decode_app_info(&rr, &info) != OCW_OK || !info.pending) return -1;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_decide_app dec = { info.id, 1 };
    if (ocw_encode_decide_app(&w, OCW_PROTOCOL_VERSION, &dec) != OCW_OK || ui_wire_send(&r->alice.w, buf, w.len) != 0) return -1;
    for (int k = 0; k < 2000; k++) {
        ocw_header h;
        static uint8_t fr[OCW_MAX_FRAME_SIZE];
        int t = ui_wire_until(&r->alice.w, 0, fr, sizeof fr, &h, &rr);
        if (t < 0 || t == OCW_MSG_ERROR) return -1;
        if (t == OCW_MSG_APP_SECRETS && token) {
            ocw_app_secrets sec;
            if (ocw_decode_app_secrets(&rr, &sec) != OCW_OK) return -1;
            snprintf(token, tcap, "%.*s", (int)sec.bot_token.len, (const char *)sec.bot_token.ptr);
        }
        if (t == OCW_MSG_APP_INFO && ocw_decode_app_info(&rr, &info) == OCW_OK && !info.pending) {
            *install = info.id;
            *bot = info.bot_user_id;
            return *bot ? 0 : -1;
        }
    }
    return -1;
}

/* Alice asks the app's bot into channel `ch`. 0, or -1. */
static inline int app_into(room *r, uint64_t ch, uint64_t bot) {
    uint8_t buf[256];
    ocw_wbuf w;
    ocw_channel_info ci;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_channel_member_op inv = { ch, bot };
    return ocw_encode_invite_to_channel(&w, OCW_PROTOCOL_VERSION, &inv) == OCW_OK &&
           ask(&r->alice, buf, w.len, OCW_MSG_CHANNEL_INFO, ch, &ci) == 0 ? 0 : -1;
}

/* Alice runs `text` (a slash command and its words) in channel `ch`. */
static inline int app_command(room *r, uint64_t ch, const char *text) {
    uint8_t buf[1024];
    ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_app_run run = { ch, 0, 0, 0, OCW_APP_RUN_COMMAND, ocw_slice_str(text) };
    return ocw_encode_app_run(&w, OCW_PROTOCOL_VERSION, &run) == OCW_OK && ui_wire_send(&r->alice.w, buf, w.len) == 0 ? 0 : -1;
}

/* The newest message `bot` wrote in `ch` whose text starts `text`, the
 * client's clock stepped while the app's run finishes: its id, or 0. */
static inline uint64_t app_posted(ui_daemon *d, ui_client *c, uint64_t ch, uint64_t bot, const char *text) {
    char q[600];
    snprintf(q, sizeof q, "SELECT COALESCE(MAX(id),0) FROM messages WHERE channel_id=%llu AND author_id=%llu AND "
                          "substr(CAST(body AS TEXT),1,%zu)='%s' AND deleted_at_ms IS NULL",
             (unsigned long long)ch, (unsigned long long)bot, strlen(text), text);
    for (int k = 0; k < 200; k++) {
        long long id = ui_db_int(d, q);
        if (id > 0) return (uint64_t)id;
        if (c) { ui_clock_advance(c, 100); ui_sync(c); }
    }
    return 0;
}

#endif /* OC_NIGHTLY_APPKIT_H */
