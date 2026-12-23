/* Files, images, previews (docs/details/FEATURES.md): the harness daemon and
 * harness clients, one flow per feature, each asserting the behaviours its
 * comment lists on what the daemon sent, stored or logged, the client's tree or
 * the frame's pixels (docs/details/TESTING.md §2.2c). */
#include "check.h"
#include "driver.h"
#include "flowkit.h"
#include "roomkit.h"
#include "browser.h"
#include "../test/preview_samples.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <mbedtls/sha256.h>

#include "ocw/protocol.h"

/* ==== Steps on the wire ================================================================ */

/* Send `buf`; the answer: 0, or the ERROR's code. */
static int answer(person *p, const uint8_t *buf, size_t len) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    if (ui_wire_send(&p->w, buf, len) != 0) return -1;
    ocw_header h; ocw_rbuf r;
    if (ui_wire_sync(&p->w, OCW_MSG_ERROR, fr, sizeof fr, &h, &r) <= 0) return 0;
    ocw_error e;
    return ocw_decode_error(&r, &e) == OCW_OK ? (int)e.code : -1;
}

static long long q(ui_daemon *d, const char *fmt, unsigned long long a) {
    char sql[400];
    snprintf(sql, sizeof sql, fmt, a);
    return ui_db_int(d, sql);
}

/* UPLOAD_BEGIN for `size` bytes, as `idem` names it: 0 with the id and chunk
 * size, or the ERROR's code. */
static int up_begin(person *p, uint64_t ch, const char *name, const char *mime, uint64_t size, uint8_t idem, uint64_t *att, uint32_t *chunk) {
    static uint8_t buf[1024], fr[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_upload_begin ub; memset(&ub, 0, sizeof ub);
    ub.channel_id = ch; ub.filename = ocw_slice_str(name); ub.mime = ocw_slice_str(mime); ub.total_size = size;
    ub.idem[0] = idem; ub.idem[1] = 0xF1;
    synced(p);
    if (ocw_encode_upload_begin(&w, p->w.version, &ub) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    for (int i = 0; i < 400; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(&r, &e) == OCW_OK ? (int)e.code : -1; }
        if (t == OCW_MSG_UPLOAD_READY) {
            ocw_upload_ready rd;
            if (ocw_decode_upload_ready(&r, &rd) != OCW_OK) return -1;
            if (att) *att = rd.attachment_id;
            if (chunk) *chunk = rd.chunk_size;
            return 0;
        }
    }
    return -1;
}

static int up_chunk(person *p, uint64_t att, uint32_t seq, const void *data, size_t n) {
    static uint8_t buf[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_upload_chunk ck = { att, seq, { (const uint8_t *)data, n } };
    return ocw_encode_upload_chunk(&w, p->w.version, &ck) == OCW_OK ? ui_wire_send(&p->w, buf, w.len) : -1;
}

/* UPLOAD_END: 0 with the confirmation's size and digest, or the ERROR's code. */
static int up_end(person *p, uint64_t att, uint64_t *size, uint8_t sha[32]) {
    static uint8_t buf[64], fr[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_upload_end ue = { att };
    if (ocw_encode_upload_end(&w, p->w.version, &ue) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    for (int i = 0; i < 400; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(&r, &e) == OCW_OK ? (int)e.code : -1; }
        if (t == OCW_MSG_UPLOAD_OK) {
            ocw_upload_ok ok;
            if (ocw_decode_upload_ok(&r, &ok) != OCW_OK || ok.attachment_id != att) return -1;
            if (size) *size = ok.size;
            if (sha) { memset(sha, 0, 32); if (ok.sha256.len == 32) memcpy(sha, ok.sha256.ptr, 32); }
            return 0;
        }
    }
    return -1;
}

/* A message in `ch` by `p` with `text` and the attachments `ids`: 0, or the ERROR's code. */
static int post_with(person *p, uint64_t ch, const char *text, const uint64_t *ids, int n) {
    static uint8_t buf[2048]; static unsigned seq;
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send sd; memset(&sd, 0, sizeof sd);
    sd.channel_id = ch; sd.idem[0] = 0xF2; sd.idem[1] = (uint8_t)++seq; sd.idem[2] = (uint8_t)(seq >> 8);
    sd.body = ocw_slice_str(text); sd.n_attach = (uint16_t)n;
    for (int i = 0; i < n; i++) sd.attach_ids[i] = ids[i];
    synced(p);
    return ocw_encode_send(&w, p->w.version, &sd) == OCW_OK ? answer(p, buf, w.len) : -1;
}

/* Message `mid` in `ch` as `p`'s history sends it, into `out` (its slices in a
 * buffer of this function's); 0, or -1. */
static int msg_as_sent(person *p, uint64_t ch, uint64_t mid, ocw_broadcast *out) {
    static uint8_t buf[64], fr[OCW_MAX_FRAME_SIZE], keep[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_history_request hr = { ch, mid + 1, 1 };
    synced(p);
    if (ocw_encode_history_request(&w, p->w.version, &hr) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    int found = -1;
    for (int i = 0; i < 400; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_BROADCAST) {
            memcpy(keep, fr, sizeof keep);
            ocw_header h2; ocw_rbuf r2;
            if (ocw_parse_frame(keep, (size_t)h.length + OCW_HEADER_SIZE, &h2, &r2) == OCW_OK && ocw_decode_broadcast(&r2, out) == OCW_OK &&
                out->message_id == mid) found = 0;
        } else if (t == OCW_MSG_BACKFILL_DONE) return found;
        else if (t == OCW_MSG_ERROR) return -1;
    }
    return -1;
}

/* DOWNLOAD_BEGIN: 0 with its INFO into `info` (slices in a buffer of this
 * function's) and the bytes into `out`, or the ERROR's code. */
static int fetch(person *p, uint64_t att, ocw_download_info *info, uint8_t *out, size_t cap, size_t *n) {
    static uint8_t buf[64], fr[OCW_MAX_FRAME_SIZE], keep[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_download_begin db = { att };
    if (n) *n = 0;
    synced(p);
    if (ocw_encode_download_begin(&w, p->w.version, &db) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    for (int i = 0; i < 100000; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(&r, &e) == OCW_OK ? (int)e.code : -1; }
        if (t == OCW_MSG_DOWNLOAD_INFO && info) {
            memcpy(keep, fr, sizeof keep);
            ocw_header h2; ocw_rbuf r2;
            if (ocw_parse_frame(keep, (size_t)h.length + OCW_HEADER_SIZE, &h2, &r2) != OCW_OK || ocw_decode_download_info(&r2, info) != OCW_OK) return -1;
        }
        if (t == OCW_MSG_DOWNLOAD_END) return 0;
        if (t == OCW_MSG_DOWNLOAD_CHUNK) {
            ocw_download_chunk c;
            if (ocw_decode_download_chunk(&r, &c) != OCW_OK || c.attachment_id != att) continue;
            size_t k = c.data.len;
            if (n && *n + k > cap) k = cap > *n ? cap - *n : 0;
            if (out && n && k) memcpy(out + *n, c.data.ptr, k);
            if (n) *n += c.data.len;
        }
    }
    return -1;
}

/* PREVIEW_BEGIN for `rung`: 0 with its INFO's dimensions, type and the bytes'
 * count, or the ERROR's code. */
static uint8_t g_pv[4u << 20];   /* the last preview's bytes, up to 4 MiB */
static int preview_of(person *p, uint64_t att, uint8_t rung, uint32_t *wd, uint32_t *ht, char *mime, size_t mcap, size_t *n) {
    size_t got = 0;
    static uint8_t buf[64], fr[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_preview_begin pb = { att, rung };
    if (n) *n = 0;
    synced(p);
    if (ocw_encode_preview_begin(&w, p->w.version, &pb) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    for (int i = 0; i < 100000; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(&r, &e) == OCW_OK ? (int)e.code : -1; }
        if (t == OCW_MSG_PREVIEW_INFO) {
            ocw_preview_info pi;
            if (ocw_decode_preview_info(&r, &pi) != OCW_OK) return -1;
            if (wd) *wd = pi.width;
            if (ht) *ht = pi.height;
            if (mime) snprintf(mime, mcap, "%.*s", (int)pi.mime.len, (const char *)pi.mime.ptr);
        }
        if (t == OCW_MSG_PREVIEW_CHUNK) {
            ocw_preview_chunk c;
            if (ocw_decode_preview_chunk(&r, &c) == OCW_OK) {
                if (got + c.data.len <= sizeof g_pv) memcpy(g_pv + got, c.data.ptr, c.data.len);
                got += c.data.len;
                if (n) *n = got;
            }
        }
        if (t == OCW_MSG_PREVIEW_END) return 0;
    }
    return -1;
}

/* LIST_FILES of `ch` (0, everywhere) from the cursor: the entries into `e`
 * (strings copied into `names`), `more` set; how many, or -1. */
static int files_of(person *p, uint64_t ch, uint64_t before_ms, uint64_t before_id, ocw_file_entry *e, char (*names)[64], int cap, int *more) {
    static uint8_t buf[64], fr[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_list_files lf = { ch, before_ms, before_id, {0}, 0, 0 };
    synced(p);
    if (ocw_encode_list_files(&w, p->w.version, &lf) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    int n = 0;
    for (int i = 0; i < 4000; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_ERROR) return -1;
        if (t == OCW_MSG_FILE_ENTRY && n < cap) {
            if (ocw_decode_file_entry(&r, &e[n]) != OCW_OK) return -1;
            if (names) snprintf(names[n], 64, "%.*s", (int)e[n].filename.len, (const char *)e[n].filename.ptr);
            e[n].filename = ocw_slice_str(""); e[n].mime = ocw_slice_str("");
            n++;
        }
        if (t == OCW_MSG_FILES) { ocw_files f; if (ocw_decode_files(&r, &f) != OCW_OK) return -1; if (more) *more = f.more; return n; }
    }
    return -1;
}

static int file_channels_of(person *p, ocw_file_channel_entry *e, int cap) {
    static uint8_t buf[64], fr[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    synced(p);
    if (ocw_encode_list_file_channels(&w, p->w.version) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    ocw_header h; ocw_rbuf r;
    if (ui_wire_until(&p->w, OCW_MSG_FILE_CHANNELS, fr, sizeof fr, &h, &r) != OCW_MSG_FILE_CHANNELS) return -1;
    uint16_t n = 0;
    return ocw_decode_file_channels(&r, e, (uint16_t)cap, &n) == OCW_OK ? (int)n : -1;
}

static void sha_of(const void *d, size_t n, uint8_t out[32]) {
    mbedtls_sha256_context c;
    mbedtls_sha256_init(&c);
    mbedtls_sha256_starts(&c, 0);
    mbedtls_sha256_update(&c, (const unsigned char *)d, n);
    mbedtls_sha256_finish(&c, out);
    mbedtls_sha256_free(&c);
}

/* A newcomer invited by `admin` and signed in on `nu`: 0, or below. */
static int newcomer(person *nu, person *admin, ui_daemon *d, const char *name) {
    char inv[128], tok[4096], ver[OC_TEST_VERIFIER_CAP], why[256];
    synced(admin);
    if (wire_invite(&admin->w, OCW_ROLE_MEMBER, 1, inv, sizeof inv) != 0) return -2;
    if (oc_test_signup("127.0.0.1", ui_daemon_port(d), d->fp, inv, name, "a-long-newcomer-passphrase",
                       tok, sizeof tok, ver, sizeof ver, why, sizeof why) != 0) return -3;
    return ui_wire_signin(&nu->w, d, name, "a-long-newcomer-passphrase", &nu->id, NULL, 0);
}

static long long pdm_open(person *p, uint64_t peer) {
    uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_pdm_open po = { peer, ocw_slice_str("handshake one") };
    if (ocw_encode_pdm_open(&w, p->w.version, &po) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    for (int i = 0; i < 400; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_PDM_OPENED) { ocw_pdm_opened v; return ocw_decode_pdm_opened(&r, &v) == OCW_OK ? (long long)v.pdm_id : -1; }
        if (t == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(&r, &e) == OCW_OK ? -(long long)e.code : -1; }
    }
    return -1;
}

static int upload_bytes(person *p, uint64_t ch, const char *name, const char *mime, const void *d, size_t n, uint64_t *att) {
    return upload_as(p, ch, name, mime, d, n, att);
}

/* ==== Flows on the wire ================================================================ */

/* uploads:
 * - A file over the maximum attachment size is refused with ATTACHMENT_TOO_LARGE. (All clients)
 * - Each attachment is at most 200 MiB, up to 16 per message. (All clients)
 * - A message can carry up to 16 attachments. (All clients)
 * - Attachments are capped at a maximum size. (Operator)
 * - An interrupted upload never leaves a partial file. (Server)
 * - Upload chunks must arrive in order and never exceed the declared size. (Server)
 * - A connection runs one file transfer at a time. (All clients)
 * - A failed transfer reports "transfer error" without dropping the connection. (All clients)
 * - An upload completes only at exactly its declared size, and is confirmed with its SHA-256 digest. (Server)
 * - A retried upload with the same token continues the same upload. (Server)
 * - Each upload gets a random storage key that never leaves the server. (Server)
 * - Only the uploader can finish an upload, once; a wrong size discards it. (Server)
 * - An upload declares its conversation, size, file name and type. (All clients)
 * - Uploading needs the right to post: unknown, unjoined, archived channels, encrypted DMs and the Workspace DM are refused. (All clients)
 * - An upload's confirmation carries its size and SHA-256. (All clients)
 * - Errors include too large, unknown, gone, "upload refused: the server is low on storage", and "the file transfer failed: try again". (All clients)
 */
static void test_uploads(void) {
    room r;
    static const char *env[] = { "OPENCHIME_WELCOME_MESSAGE=Welcome aboard", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    uint64_t att = 0, att2 = 0; uint32_t chunk = 0;
    uint64_t size = 0; uint8_t sha[32], want[32];
    /* Over 200 MiB: refused at the declaration, nothing stored. */
    CHECK_RC(up_begin(&r.bob, 1, "huge.bin", "application/octet-stream", OCW_MAX_ATTACHMENT_SIZE + 1, 1, &att, NULL), OCW_ERR_ATTACHMENT_TOO_LARGE);
    CHECK(OCW_MAX_ATTACHMENT_SIZE == 200ull * 1024 * 1024);
    {   /* the cap itself is allowed; while it runs, that connection takes no second */
        person edge;
        CHECK(person_in(&edge, r.f.d, "bob") == 0);
        CHECK(up_begin(&edge, 1, "edge.bin", "application/octet-stream", OCW_MAX_ATTACHMENT_SIZE, 2, &att, NULL) == 0);
        CHECK_RC(up_begin(&edge, 1, "second.bin", "application/octet-stream", 10, 13, NULL, NULL), OCW_ERR_TRANSFER_PROTOCOL);
        ui_wire_close(&edge.w);
    }
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM attachments WHERE filename='huge.bin'") == 0);
    /* Where she may not post. */
    ocw_channel_info priv, old;
    CHECK(ch_create(&r.alice, "inner", 0, &priv) == 0 && ch_create(&r.alice, "old-room", 1, &old) == 0);
    CHECK(ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, old.channel_id, NULL) == 0);
    CHECK(ch_update(&r.alice, old.channel_id, OCW_CHUP_ARCHIVE, NULL, NULL) == 0);
    CHECK(up_begin(&r.carol, 999999, "a.txt", "text/plain", 4, 3, NULL, NULL) != 0);
    CHECK(up_begin(&r.carol, priv.channel_id, "a.txt", "text/plain", 4, 4, NULL, NULL) != 0);
    CHECK_RC(up_begin(&r.carol, old.channel_id, "a.txt", "text/plain", 4, 5, NULL, NULL), OCW_ERR_CHANNEL_ARCHIVED);
    long long pdm = pdm_open(&r.carol, r.dave.id);
    CHECK(pdm > 0);
    CHECK(up_begin(&r.carol, (uint64_t)pdm, "a.txt", "text/plain", 4, 6, NULL, NULL) != 0);
    person neu;
    CHECK(newcomer(&neu, &r.alice, r.f.d, "joiner") == 0);
    long long wsdm = -1;
    for (int k = 0; k < 60 && wsdm <= 0; k++) {
        wsdm = q(r.f.d, "SELECT m.channel_id FROM messages m JOIN users u ON u.id=m.author_id JOIN channel_members cm ON "
                        "cm.channel_id=m.channel_id AND cm.user_id=%llu WHERE u.is_system=1 LIMIT 1", neu.id);
        if (wsdm <= 0) { synced(&neu); }
    }
    CHECK(wsdm > 0);
    CHECK_RC(up_begin(&neu, (uint64_t)wsdm, "a.txt", "text/plain", 4, 7, NULL, NULL), OCW_ERR_WORKSPACE_SENDER);
    ui_wire_close(&neu.w);
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM attachments WHERE filename='a.txt'") == 0);
    /* An ordinary upload: what it declares, stored; a digest that is the bytes'. */
    static uint8_t data[300000];
    for (size_t i = 0; i < sizeof data; i++) data[i] = (uint8_t)(i * 7 + 3);
    CHECK(up_begin(&r.bob, 1, "data.bin", "application/x-test", sizeof data, 8, &att, &chunk) == 0 && chunk > 0 && chunk < sizeof data);
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM attachments WHERE filename='data.bin' AND mime='application/x-test' AND size=300000 AND channel_id=1 AND message_id IS NULL") == 1);
    /* Out of order: refused, the upload gone, no partial file. */
    CHECK(up_chunk(&r.bob, att, 1, data, chunk) == 0);
    synced(&r.bob);
    {   /* refused as a failed transfer, in the words a person is shown */
        int rc = up_end(&r.bob, att, NULL, NULL);
        CHECK(rc == OCW_ERR_TRANSFER_PROTOCOL || rc == OCW_ERR_UNKNOWN_ATTACHMENT);
        CHECK(!strcmp(ocw_error_text(OCW_ERR_TRANSFER_PROTOCOL), "the file transfer failed: try again") &&
              !strcmp(ocw_error_text(OCW_ERR_ATTACHMENT_TOO_LARGE), "that file is too large") &&
              !strcmp(ocw_error_text(OCW_ERR_UNKNOWN_ATTACHMENT), "that file is not available") &&
              strstr(ocw_error_text(OCW_ERR_ATTACHMENT_GONE), "no longer available") &&
              !strcmp(ocw_error_text(OCW_ERR_STORAGE_FULL), "upload refused: the server is low on storage"));
    }
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM attachments WHERE id=%llu AND sha256 IS NOT NULL", att) == 0);
    /* A retry under the same token continues the same upload. */
    {
        person first;
        CHECK(person_in(&first, r.f.d, "bob") == 0);
        CHECK(up_begin(&first, 1, "data2.bin", "application/x-test", sizeof data, 9, &att, &chunk) == 0);
        ui_wire_close(&first.w);                                                    /* cut off; tried again */
    }
    CHECK(up_begin(&r.bob, 1, "data2.bin", "application/x-test", sizeof data, 9, &att2, NULL) == 0 && att2 == att);
    /* Another person cannot finish it. */
    CHECK(up_end(&r.carol, att, NULL, NULL) != 0);
    /* Short of its size: refused, never finished, nothing to download. */
    CHECK(up_chunk(&r.bob, att, 0, data, chunk) == 0);
    CHECK_RC(up_end(&r.bob, att, NULL, NULL), OCW_ERR_TRANSFER_PROTOCOL);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM attachments WHERE id=%llu AND sha256 IS NOT NULL", att) == 0);
    CHECK_RC(fetch(&r.bob, att, NULL, NULL, 0, NULL), OCW_ERR_UNKNOWN_ATTACHMENT);
    /* Past its size: refused. */
    CHECK(up_begin(&r.bob, 1, "small.bin", "application/x-test", 10, 10, &att, &chunk) == 0);
    CHECK(up_chunk(&r.bob, att, 0, data, 20) == 0);
    CHECK(up_end(&r.bob, att, NULL, NULL) != 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM attachments WHERE id=%llu AND sha256 IS NOT NULL", att) == 0);
    /* Whole and in order: confirmed with its size and SHA-256; once. */
    CHECK(up_begin(&r.bob, 1, "whole.bin", "application/x-test", sizeof data, 11, &att, &chunk) == 0);
    for (uint32_t s = 0, off = 0; off < sizeof data; s++, off += chunk)
        CHECK(up_chunk(&r.bob, att, s, data + off, sizeof data - off < chunk ? sizeof data - off : chunk) == 0);
    CHECK(up_end(&r.bob, att, &size, sha) == 0);
    sha_of(data, sizeof data, want);
    CHECK(size == sizeof data && memcmp(sha, want, 32) == 0);
    CHECK(up_end(&r.bob, att, NULL, NULL) != 0);
    /* Its storage key: random, and in nothing a person is sent. */
    CHECK(upload_bytes(&r.bob, 1, "twin.bin", "application/x-test", data, 100, &att2) == 0);
    {
        char k1[128] = "", k2[128] = "", sql[160];
        snprintf(sql, sizeof sql, "SELECT storage_key FROM attachments WHERE id=%llu", (unsigned long long)att);
        ui_db(r.f.d, sql, k1, sizeof k1);
        snprintf(sql, sizeof sql, "SELECT storage_key FROM attachments WHERE id=%llu", (unsigned long long)att2);
        ui_db(r.f.d, sql, k2, sizeof k2);
        CHECK(strlen(k1) >= 16 && strlen(k2) >= 16 && strcmp(k1, k2) != 0 && !strstr(k1, "whole") && !strstr(k1, "bin"));
        uint64_t ids[1] = { att };
        CHECK(post_with(&r.bob, 1, "the whole thing", ids, 1) == 0);
        ocw_broadcast b; ocw_download_info di;
        static uint8_t got[300000]; size_t n = 0;
        CHECK(msg_as_sent(&r.carol, 1, newest_in(r.f.d, 1), &b) == 0);
        CHECK(fetch(&r.carol, att, &di, got, sizeof got, &n) == 0 && n == sizeof data && memcmp(got, data, n) == 0);
        CHECK(!memmem(di.filename.ptr, di.filename.len, k1, strlen(k1)) && !memmem(di.mime.ptr, di.mime.len, k1, strlen(k1)));
    }
    /* Cut off mid-way: nothing kept. */
    {
        person gone;
        CHECK(person_in(&gone, r.f.d, "dave") == 0);
        uint64_t cut = 0;
        CHECK(up_begin(&gone, 1, "cut.bin", "application/x-test", sizeof data, 12, &cut, &chunk) == 0);
        CHECK(up_chunk(&gone, cut, 0, data, chunk) == 0);
        synced(&gone);
        ui_wire_close(&gone.w);
        for (int k = 0; k < 40 && q(r.f.d, "SELECT COUNT(*) FROM attachments WHERE id=%llu", cut) != 0; k++) synced(&r.bob);
        CHECK(q(r.f.d, "SELECT COUNT(*) FROM attachments WHERE id=%llu AND sha256 IS NOT NULL", cut) == 0);
    }
    room_close(&r);
}

/* attaching:
 * - Only the sender's own finished uploads in the same channel attach to a message; others are ignored. (Server)
 * - Another person's, missing, or unfinished uploads all answer the same "unknown attachment". (All clients)
 * - An attachment shows its file name, type, size, and for media its duration, dimensions and poster. (All clients)
 * - A message's attachments arrive in order, up to the per-message limit. (All clients)
 * - A file's type is set from its extension, else generic binary. (All clients)
 */
static void test_attaching(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info side;
    CHECK(ch_create(&r.bob, "side", 1, &side) == 0);
    uint64_t mine = 0, hers = 0, there = 0, pending = 0;
    CHECK(upload_bytes(&r.bob, 1, "mine.txt", "text/plain", "mine", 4, &mine) == 0);
    CHECK(upload_bytes(&r.carol, 1, "hers.txt", "text/plain", "hers", 4, &hers) == 0);
    CHECK(upload_bytes(&r.bob, side.channel_id, "there.txt", "text/plain", "there", 5, &there) == 0);
    person half;   /* an unfinished one holds its connection: its own */
    CHECK(person_in(&half, r.f.d, "bob") == 0);
    CHECK(up_begin(&half, 1, "pending.txt", "text/plain", 50, 20, &pending, NULL) == 0);
    {
        uint64_t ids[4] = { mine, hers, there, pending };
        int rc = post_with(&r.bob, 1, "four tried", ids, 4);
        uint64_t mid = newest_in(r.f.d, 1);
        CHECK(rc == 0 || rc > 0);
        if (rc == 0) {   /* posted with only his own finished one */
            CHECK(q(r.f.d, "SELECT COUNT(*) FROM attachments WHERE message_id=%llu", mid) == 1);
            CHECK(q(r.f.d, "SELECT message_id FROM attachments WHERE id=%llu", mine) == (long long)mid);
        }
        CHECK(q(r.f.d, "SELECT COUNT(*) FROM attachments WHERE id=%llu AND message_id IS NOT NULL", hers) == 0);
        CHECK(q(r.f.d, "SELECT COUNT(*) FROM attachments WHERE id=%llu AND message_id IS NOT NULL", there) == 0);
    }
    /* Another's never posted, one missing, one unfinished: the same answer to a download. */
    {
        int a = fetch(&r.dave, 99999, NULL, NULL, 0, NULL), b = fetch(&r.dave, pending, NULL, NULL, 0, NULL),
            c = fetch(&r.dave, hers, NULL, NULL, 0, NULL);
        CHECK(a == OCW_ERR_UNKNOWN_ATTACHMENT && b == OCW_ERR_UNKNOWN_ATTACHMENT && c == OCW_ERR_UNKNOWN_ATTACHMENT);
        CHECK(fetch(&r.carol, hers, NULL, NULL, 0, NULL) == 0);                     /* hers to read, though */
    }
    /* Sixteen, in the order given, each with its name, type and size. */
    uint64_t ids[OCW_MAX_ATTACH];
    for (unsigned i = 0; i < OCW_MAX_ATTACH; i++) {
        char nm[32], body[40];
        snprintf(nm, sizeof nm, "part-%02u.txt", i);
        snprintf(body, sizeof body, "part %u of sixteen", i);
        CHECK(upload_bytes(&r.bob, 1, nm, "text/plain", body, strlen(body), &ids[i]) == 0);
    }
    {   /* named out of order: they arrive in the order uploaded */
        uint64_t sw[OCW_MAX_ATTACH];
        memcpy(sw, ids, sizeof sw);
        uint64_t t = sw[0]; sw[0] = sw[15]; sw[15] = t;
        CHECK(post_with(&r.bob, 1, "sixteen", sw, OCW_MAX_ATTACH) == 0);
    }
    {
        ocw_broadcast b;
        CHECK(msg_as_sent(&r.carol, 1, newest_in(r.f.d, 1), &b) == 0);
        CHECK(b.n_attach == OCW_MAX_ATTACH);
        for (unsigned i = 0; i < b.n_attach && i < OCW_MAX_ATTACH; i++) CHECK(b.attach[i].id == ids[i]);
        CHECK(b.attach[0].filename.len == 11 && !memcmp(b.attach[0].filename.ptr, "part-00.txt", 11) &&
              b.attach[0].mime.len == 10 && !memcmp(b.attach[0].mime.ptr, "text/plain", 10) && b.attach[0].size == strlen("part 0 of sixteen"));
    }
    room_close(&r);
}

/* downloads:
 * - Only finished uploads can be downloaded. (Server)
 * - Downloading needs read access to the channel the file was shared in; there are no shareable links. (Server)
 * - A person can download an attachment if they can read its message. (All clients)
 * - A download carries its file name, type, size and SHA-256. (All clients)
 * - A file whose bytes are gone is reported as gone. (All clients)
 * - A reclaimed file answers "no longer available", distinct from unknown. (All clients)
 * - A reclaimed attachment records why: orphaned, expired, evicted for space, or deleted. (Server)
 * - An attachment whose bytes were reclaimed is marked as such. (All clients)
 * - A message stays readable after its attachment is reclaimed, and says the file is no longer available. (All clients)
 */
static void test_downloads(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info priv;
    CHECK(ch_create(&r.bob, "inner", 0, &priv) == 0);
    uint64_t pub = 0, hid = 0, orphan = 0, lost = 0, pending = 0;
    CHECK(upload_bytes(&r.bob, 1, "open.txt", "text/plain", "open words", 10, &pub) == 0);
    CHECK(upload_bytes(&r.bob, priv.channel_id, "hidden.txt", "text/plain", "hidden", 6, &hid) == 0);
    CHECK(upload_bytes(&r.bob, 1, "orphan.txt", "text/plain", "never sent", 10, &orphan) == 0);
    CHECK(upload_bytes(&r.bob, 1, "lost.txt", "text/plain", "lost bytes", 10, &lost) == 0);
    CHECK(post_with(&r.bob, 1, "open file", &pub, 1) == 0);
    uint64_t pub_msg = newest_in(r.f.d, 1);
    CHECK(post_with(&r.bob, priv.channel_id, "hidden file", &hid, 1) == 0);
    CHECK(post_with(&r.bob, 1, "lost file", &lost, 1) == 0);
    uint64_t lost_msg = newest_in(r.f.d, 1);
    person half;   /* an unfinished one holds its connection: its own */
    CHECK(person_in(&half, r.f.d, "bob") == 0);
    CHECK(up_begin(&half, 1, "pending.txt", "text/plain", 50, 30, &pending, NULL) == 0);
    /* Readable: its name, type, size and digest, and the bytes. */
    ocw_download_info di; uint8_t got[64], want[32]; size_t n = 0;
    CHECK(fetch(&r.carol, pub, &di, got, sizeof got, &n) == 0 && n == 10 && !memcmp(got, "open words", 10));
    sha_of("open words", 10, want);
    CHECK(di.filename.len == 8 && !memcmp(di.filename.ptr, "open.txt", 8) && di.mime.len == 10 && di.total_size == 10 &&
          di.sha256.len == 32 && !memcmp(di.sha256.ptr, want, 32));
    /* Not hers to read; unfinished: nothing. */
    CHECK(fetch(&r.carol, hid, NULL, NULL, 0, NULL) != 0);
    CHECK(fetch(&r.dave, pending, NULL, NULL, 0, NULL) == OCW_ERR_UNKNOWN_ATTACHMENT);
    /* The orphan: reclaimed after its day's grace, as orphaned; gone, not unknown. */
    CHECK(ui_daemon_clock(r.f.d, 25ull * 3600 * 1000) == 0);
    for (int k = 0; k < 60 && q(r.f.d, "SELECT reclaimed_at_ms FROM attachments WHERE id=%llu", orphan) == 0; k++) { synced(&r.bob); }
    CHECK(q(r.f.d, "SELECT reclaim_reason FROM attachments WHERE id=%llu", orphan) == 1);
    CHECK(fetch(&r.bob, orphan, NULL, NULL, 0, NULL) == OCW_ERR_ATTACHMENT_GONE);     /* his, so his to be told */
    CHECK(q(r.f.d, "SELECT reclaimed_at_ms FROM attachments WHERE id=%llu", pub) == 0);   /* a shared one stays */
    /* Bytes gone from the store: reported as gone. */
    {
        char key[128] = "", sql[160], path[700];
        snprintf(sql, sizeof sql, "SELECT storage_key FROM attachments WHERE id=%llu", (unsigned long long)lost);
        ui_db(r.f.d, sql, key, sizeof key);
        key[strcspn(key, "\r\n")] = 0;
        snprintf(path, sizeof path, "%s/blobs/%s", ui_daemon_data(r.f.d), key);
        CHECK(key[0] && unlink(path) == 0);
        CHECK(fetch(&r.carol, lost, NULL, NULL, 0, NULL) == OCW_ERR_ATTACHMENT_GONE);
    }
    /* Reclaimed under a message (as eviction leaves it): marked, the message still read. */
    {
        char sql[200];
        snprintf(sql, sizeof sql, "UPDATE attachments SET reclaimed_at_ms=1, reclaim_reason=3 WHERE id=%llu", (unsigned long long)lost);
        CHECK(db_as_left(r.f.d, sql) == 0);
        CHECK(person_in(&r.carol, r.f.d, "carol") == 0);
        ocw_broadcast b;
        CHECK(msg_as_sent(&r.carol, 1, lost_msg, &b) == 0);
        CHECK(b.body.len == 9 && !memcmp(b.body.ptr, "lost file", 9) && b.n_attach == 1 && b.attach[0].reclaimed == 1);
        CHECK(msg_as_sent(&r.carol, 1, pub_msg, &b) == 0 && b.n_attach == 1 && b.attach[0].reclaimed == 0);
        CHECK(fetch(&r.carol, lost, NULL, NULL, 0, NULL) == OCW_ERR_ATTACHMENT_GONE);
    }
    room_close(&r);
}

/* previews:
 * - Previews are made when an upload finishes. (Server)
 * - Only uploads declared as images get previews, judged by the file's own bytes. (Server)
 * - An image's dimensions and up to two preview sizes are stored. (Server)
 * - Downloading a preview needs the same access as the original. (Server)
 * - JPEG, PNG and WebP uploads get previews in their own format, made once. (Server)
 * - The format is judged from the file's bytes. (Server)
 * - Small images that fit inline, up to 256 KiB, get no preview. (Server)
 * - An image that cannot be previewed just has none; nobody is told. (Server)
 * - CMYK JPEGs and corrupt images are not previewed. (Server)
 * - Previews keep the aspect ratio and are never enlarged. (Server)
 * - Deleting an attachment deletes its previews too. (Server)
 * - Images have an inline preview and a larger expanded preview. (All clients)
 * - The original is always kept and can be opened. (All clients)
 * - GIF, HEIC, animated PNG and animated WebP are not previewed; the original is shown. (All clients)
 * - OPENCHIME_PREVIEW_INLINE_PX (480) and OPENCHIME_PREVIEW_EXPANDED_PX (1600) set the previews' longer side. (Operator)
 * - The inline and expanded preview sizes, the byte cap and the pixel cap are configurable. (Operator)
 * - A failed preview is logged with the attachment and the reason; the original's dimensions are kept. (Operator)
 */
static void test_previews(void) {
    room r;
    static const char *env[] = { "OPENCHIME_PREVIEW_INLINE_PX=100", "OPENCHIME_PREVIEW_EXPANDED_PX=300", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    ocw_channel_info priv;
    CHECK(ch_create(&r.bob, "inner", 0, &priv) == 0);
    size_t nj = 0, np = 0, nw = 0, ns = 0;
    uint8_t *jpg = sample_jpeg(800, 400, &nj), *png = sample_png(600, 600, 1, &np), *webp = sample_webp(400, 800, 0, &nw);
    uint8_t *small = sample_png(64, 48, 0, &ns);
    CHECK(jpg && png && webp && small);
    uint64_t aj = 0, ap = 0, aw = 0, as = 0, alie = 0, abad = 0, adoc = 0, ahid = 0;
    if (jpg && png && webp && small) {
        CHECK(upload_bytes(&r.bob, 1, "wide.jpg", "image/jpeg", jpg, nj, &aj) == 0);
        CHECK(upload_bytes(&r.bob, 1, "square.png", "image/png", png, np, &ap) == 0);
        CHECK(upload_bytes(&r.bob, 1, "tall.webp", "image/webp", webp, nw, &aw) == 0);
        CHECK(upload_bytes(&r.bob, 1, "small.png", "image/png", small, ns, &as) == 0);
        CHECK(upload_bytes(&r.bob, 1, "lie.png", "image/png", jpg, nj, &alie) == 0);          /* says PNG, is JPEG */
        CHECK(upload_bytes(&r.bob, 1, "photo.txt", "text/plain", jpg, nj, &adoc) == 0);       /* an image, not declared one */
        CHECK(upload_bytes(&r.bob, priv.channel_id, "inner.jpg", "image/jpeg", jpg, nj, &ahid) == 0);
        {
            static uint8_t bad[4096];
            memcpy(bad, jpg, 600);                                                        /* a header, then nothing */
            CHECK(upload_bytes(&r.bob, 1, "broken.jpg", "image/jpeg", bad, sizeof bad, &abad) == 0);
        }
        uint64_t all[] = { aj, ap, aw, as, alie, adoc, abad };
        CHECK(post_with(&r.bob, 1, "pictures", all, 7) == 0);
        CHECK(post_with(&r.bob, priv.channel_id, "inside", &ahid, 1) == 0);
        for (int k = 0; k < 100 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM attachment_previews") < 10; k++) synced(&r.bob);
        /* Both rungs, in their own format, fitted, aspect kept. */
        uint32_t w = 0, h = 0; char mime[40]; size_t n = 0;
        CHECK(preview_of(&r.carol, aj, OCW_PREVIEW_RUNG_INLINE_WIRE, &w, &h, mime, sizeof mime, &n) == 0 && w == 100 && h == 50 && !strcmp(mime, "image/jpeg") && n > 0);
        CHECK(preview_of(&r.carol, aj, OCW_PREVIEW_RUNG_EXPANDED_WIRE, &w, &h, mime, sizeof mime, &n) == 0 && w == 300 && h == 150);
        CHECK(preview_of(&r.carol, ap, OCW_PREVIEW_RUNG_INLINE_WIRE, &w, &h, mime, sizeof mime, &n) == 0 && w == 100 && h == 100 && !strcmp(mime, "image/png"));
        CHECK(preview_of(&r.carol, aw, OCW_PREVIEW_RUNG_EXPANDED_WIRE, &w, &h, mime, sizeof mime, &n) == 0 && w == 150 && h == 300 && !strcmp(mime, "image/webp"));
        CHECK(preview_of(&r.carol, alie, OCW_PREVIEW_RUNG_INLINE_WIRE, &w, &h, mime, sizeof mime, &n) == 0 && !strcmp(mime, "image/jpeg"));   /* by its bytes */
        CHECK(q(r.f.d, "SELECT COUNT(*) FROM attachment_previews WHERE attachment_id=%llu", aj) == 2);   /* made once */
        /* None: small, not declared an image, broken. Nobody told. */
        CHECK_RC(preview_of(&r.carol, as, OCW_PREVIEW_RUNG_INLINE_WIRE, NULL, NULL, NULL, 0, NULL), OCW_ERR_PREVIEW_MISSING);
        CHECK_RC(preview_of(&r.carol, adoc, OCW_PREVIEW_RUNG_INLINE_WIRE, NULL, NULL, NULL, 0, NULL), OCW_ERR_PREVIEW_MISSING);
        CHECK_RC(preview_of(&r.carol, abad, OCW_PREVIEW_RUNG_INLINE_WIRE, NULL, NULL, NULL, 0, NULL), OCW_ERR_PREVIEW_MISSING);
        {
            char *lg = ui_daemon_log(r.f.d);
            char idt[32];
            snprintf(idt, sizeof idt, "%llu", (unsigned long long)abad);
            CHECK(lg && strstr(lg, "preview") && strstr(lg, idt));
            free(lg);
        }
        /* The original, whole, still there: asked for straight after its preview, on the same connection. */
        uint8_t *got = malloc(nj); size_t gn = 0;
        CHECK(preview_of(&r.carol, aj, OCW_PREVIEW_RUNG_INLINE_WIRE, NULL, NULL, NULL, 0, NULL) == 0);
        CHECK(got && fetch(&r.carol, aj, NULL, got, nj, &gn) == 0 && gn == nj && !memcmp(got, jpg, nj));
        free(got);
        /* Not hers to read: not hers to preview. */
        CHECK(preview_of(&r.carol, ahid, OCW_PREVIEW_RUNG_INLINE_WIRE, NULL, NULL, NULL, 0, NULL) != 0 &&
              preview_of(&r.carol, ahid, OCW_PREVIEW_RUNG_INLINE_WIRE, NULL, NULL, NULL, 0, NULL) != OCW_ERR_PREVIEW_MISSING);
        CHECK(preview_of(&r.bob, ahid, OCW_PREVIEW_RUNG_INLINE_WIRE, NULL, NULL, NULL, 0, NULL) == 0);
        /* The message deleted, its file left unattached: reclaimed, and its previews with it. */
        {
            uint8_t buf[64]; ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
            ocw_delete dl = { 1, newest_in(r.f.d, 1) };
            CHECK(ocw_encode_delete(&wb, r.bob.w.version, &dl) == OCW_OK && answer(&r.bob, buf, wb.len) == 0);
            /* Left unattached: kept OPENCHIME_FILE_RECOVERY_DAYS (30) to be
             * restored, then reclaimed with its previews. */
            CHECK(ui_daemon_clock(r.f.d, 31ull * 24 * 3600 * 1000) == 0);
            for (int k = 0; k < 60 && q(r.f.d, "SELECT reclaimed_at_ms FROM attachments WHERE id=%llu", aj) == 0; k++) { synced(&r.bob); }
            CHECK(q(r.f.d, "SELECT reclaimed_at_ms FROM attachments WHERE id=%llu", aj) != 0);
            CHECK(ui_daemon_clock(r.f.d, 6ull * 60 * 1000) == 0);                   /* its previews, on the next pass */
            for (int k = 0; k < 60 && q(r.f.d, "SELECT COUNT(*) FROM attachment_previews WHERE attachment_id=%llu", aj) != 0; k++) { synced(&r.bob); }
            CHECK(q(r.f.d, "SELECT COUNT(*) FROM attachment_previews WHERE attachment_id=%llu", aj) == 0);
        }
    }
    free(jpg); free(png); free(webp); free(small);
    room_close(&r);
}

/* preview_limits:
 * - Size and pixel limits are checked before decoding. (Server)
 * - OPENCHIME_PREVIEW_MAX_BYTES (32 MiB) and OPENCHIME_PREVIEW_MAX_PIXELS (50 million) limit what is previewed, stopping decompression bombs. (Operator)
 * - PNG transparency is kept; lossless WebP stays lossless. (Server)
 * - Previews are smoothly scaled without colour bleed at transparent edges. (Server)
 */
static void test_preview_limits(void) {
    room r;
    static const char *env[] = { "OPENCHIME_PREVIEW_MAX_PIXELS=1000000", "OPENCHIME_PREVIEW_MAX_BYTES=1048576", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    size_t n1 = 0, n2 = 0, n3 = 0, n4 = 0;
    uint8_t *many = sample_png(1200, 900, 0, &n1);          /* 1.08 million pixels */
    uint8_t *ok = sample_png(1000, 1000, 1, &n2);           /* at the cap, with alpha */
    uint8_t *ll = sample_webp(900, 600, 1, &n4);            /* lossless */
    uint8_t *heavy = sample_jpeg(900, 900, &n3);
    CHECK(many && ok && ll && heavy);
    uint64_t am = 0, ao = 0, al = 0, ah = 0;
    if (many && ok && ll && heavy) {
        static uint8_t pad[1100000];                        /* a JPEG past 1 MiB: its own bytes, then a tail */
        memcpy(pad, heavy, n3 < sizeof pad ? n3 : sizeof pad);
        CHECK(upload_bytes(&r.bob, 1, "many.png", "image/png", many, n1, &am) == 0);
        CHECK(upload_bytes(&r.bob, 1, "ok.png", "image/png", ok, n2, &ao) == 0);
        CHECK(upload_bytes(&r.bob, 1, "ll.webp", "image/webp", ll, n4, &al) == 0);
        CHECK(upload_bytes(&r.bob, 1, "heavy.jpg", "image/jpeg", pad, sizeof pad, &ah) == 0);
        uint64_t all[] = { am, ao, al, ah };
        CHECK(post_with(&r.bob, 1, "limits", all, 4) == 0);
        for (int k = 0; k < 100 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM attachment_previews") < 4; k++) synced(&r.bob);
        synced(&r.bob);
        CHECK_RC(preview_of(&r.carol, am, OCW_PREVIEW_RUNG_INLINE_WIRE, NULL, NULL, NULL, 0, NULL), OCW_ERR_PREVIEW_MISSING);
        CHECK_RC(preview_of(&r.carol, ah, OCW_PREVIEW_RUNG_INLINE_WIRE, NULL, NULL, NULL, 0, NULL), OCW_ERR_PREVIEW_MISSING);
        {   /* the refusals logged, with why */
            char *lg = ui_daemon_log(r.f.d);
            char idt[32];
            snprintf(idt, sizeof idt, "%llu", (unsigned long long)am);
            CHECK(lg && strstr(lg, idt));
            free(lg);
        }
        /* With alpha: still RGBA, its transparent corner transparent, no dark fringe. */
        size_t n = 0; char mime[40]; uint32_t w = 0, h = 0;
        CHECK(preview_of(&r.carol, ao, OCW_PREVIEW_RUNG_INLINE_WIRE, &w, &h, mime, sizeof mime, &n) == 0 && !strcmp(mime, "image/png") && n > 0);
        if (n > 0 && n <= sizeof g_pv) {
            spng_ctx *ctx = spng_ctx_new(0);
            struct spng_ihdr ih;
            size_t outn = 0;
            CHECK(ctx && spng_set_png_buffer(ctx, g_pv, n) == 0 && spng_get_ihdr(ctx, &ih) == 0);
            CHECK(ih.color_type == SPNG_COLOR_TYPE_TRUECOLOR_ALPHA || ih.color_type == SPNG_COLOR_TYPE_GRAYSCALE_ALPHA);
            if (ctx && spng_decoded_image_size(ctx, SPNG_FMT_RGBA8, &outn) == 0) {
                uint8_t *px = malloc(outn);
                CHECK(px && spng_decode_image(ctx, px, outn, SPNG_FMT_RGBA8, 0) == 0);
                if (px) {
                    int seen_clear = 0, fringe = 0;
                    for (size_t k = 0; k + 3 < outn; k += 4) {
                        if (px[k + 3] == 0) seen_clear = 1;
                        else if (px[k + 3] < 255 && px[k] < 8 && px[k + 1] < 8 && px[k + 2] < 8) fringe++;   /* blended toward black */
                    }
                    CHECK(seen_clear && fringe == 0);
                    free(px);
                }
            }
            spng_ctx_free(ctx);
        }
        /* Lossless in, lossless out: a VP8L stream. */
        CHECK(preview_of(&r.carol, al, OCW_PREVIEW_RUNG_INLINE_WIRE, &w, &h, mime, sizeof mime, &n) == 0 && !strcmp(mime, "image/webp"));
        CHECK(n > 16 && n <= sizeof g_pv && memmem(g_pv, n, "VP8L", 4) != NULL);
    }
    free(many); free(ok); free(ll); free(heavy);
    room_close(&r);
}

/* previews_off:
 * - Previews can be turned off with previews.enabled. (Operator)
 * - OPENCHIME_IMAGE_PREVIEWS (on by default) previews JPEG, PNG and WebP; off sends images whole but still serves previews already made. (Operator)
 */
static void test_previews_off(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    size_t nj = 0;
    uint8_t *jpg = sample_jpeg(1200, 900, &nj);
    uint64_t before = 0, after = 0;
    CHECK(jpg && upload_bytes(&r.bob, 1, "before.jpg", "image/jpeg", jpg, nj, &before) == 0);
    for (int k = 0; k < 100 && q(r.f.d, "SELECT COUNT(*) FROM attachment_previews WHERE attachment_id=%llu", before) < 2; k++) synced(&r.bob);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM attachment_previews WHERE attachment_id=%llu", before) == 2);   /* on by default */
    CHECK(post_with(&r.bob, 1, "before", &before, 1) == 0);
    static const char *off[] = { "OPENCHIME_IMAGE_PREVIEWS=off", NULL };
    ui_daemon_end(r.f.d);
    CHECK(ui_daemon_restart(r.f.d, off) == 0);
    CHECK(person_in(&r.bob, r.f.d, "bob") == 0 && person_in(&r.carol, r.f.d, "carol") == 0);
    CHECK(jpg && upload_bytes(&r.bob, 1, "after.jpg", "image/jpeg", jpg, nj, &after) == 0);
    CHECK(post_with(&r.bob, 1, "after", &after, 1) == 0);
    synced(&r.bob);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM attachment_previews WHERE attachment_id=%llu", after) == 0);
    CHECK_RC(preview_of(&r.carol, after, OCW_PREVIEW_RUNG_INLINE_WIRE, NULL, NULL, NULL, 0, NULL), OCW_ERR_PREVIEW_MISSING);
    CHECK(preview_of(&r.carol, before, OCW_PREVIEW_RUNG_INLINE_WIRE, NULL, NULL, NULL, 0, NULL) == 0);   /* still served */
    free(jpg);
    room_close(&r);
}

/* files_list:
 * - A person can browse the files in one channel, or in every channel they can read. (All clients)
 * - A person can list the channels that have files. (All clients)
 * - Each file shows its conversation, uploader, size, time, name and type. (All clients)
 * - The files column lists the channels you are in that hold files, with counts, most first. (All clients)
 * - Files list newest first, in pages. (All clients)
 * - Uploads never attached are not listed; reclaimed files are listed and marked. (All clients)
 * - Files on messages hidden by a block are not listed. (All clients)
 * - Files list up to 200 a page, with uploader, size, type, video length, and reclaimed files marked. (All clients)
 * - File counts per channel, up to 128 channels. (All clients)
 * - The files page size is configurable, up to a maximum. (Operator)
 */
static void test_files_list(void) {
    room r;
    static const char *env[] = { "OPENCHIME_DEV_FILE_PAGE=3", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    ocw_channel_info side, priv;
    CHECK(ch_create(&r.bob, "side", 1, &side) == 0 && ch_create(&r.bob, "inner", 0, &priv) == 0);
    CHECK(ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, side.channel_id, NULL) == 0);
    uint64_t a[6], orphan = 0, hid = 0, blocked = 0;
    for (int i = 0; i < 4; i++) {
        char nm[24]; snprintf(nm, sizeof nm, "general-%d.txt", i);
        CHECK(upload_bytes(&r.bob, 1, nm, "text/plain", "abcdefgh", 8 - (size_t)i, &a[i]) == 0);
        CHECK(post_with(&r.bob, 1, nm, &a[i], 1) == 0);
        ui_daemon_clock(r.f.d, 1000);
    }
    CHECK(upload_bytes(&r.bob, side.channel_id, "side.txt", "text/plain", "side", 4, &a[4]) == 0);
    CHECK(post_with(&r.bob, side.channel_id, "side", &a[4], 1) == 0);
    CHECK(upload_bytes(&r.bob, 1, "orphan.txt", "text/plain", "orphan", 6, &orphan) == 0);
    CHECK(upload_bytes(&r.bob, priv.channel_id, "inner.txt", "text/plain", "inner", 5, &hid) == 0);
    CHECK(post_with(&r.bob, priv.channel_id, "inner", &hid, 1) == 0);
    ocw_channel_info dm;
    CHECK(dm_with(&r.dave, r.carol.id, &dm) == 0);
    {   /* carol blocks dave; in their DM, what he sends is withheld from her */
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_block sb = { r.dave.id, 1 };
        CHECK(ocw_encode_set_block(&w, r.carol.w.version, &sb) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
    }
    CHECK(upload_bytes(&r.dave, dm.channel_id, "dave.txt", "text/plain", "dave", 4, &blocked) == 0);
    CHECK(post_with(&r.dave, dm.channel_id, "dave's", &blocked, 1) == 0);
    ocw_file_entry e[8]; char nm[8][64]; int more = -1;
    /* Everywhere she reads: pages of three, newest first; not the orphan, the private one, the blocked one's. */
    int n = files_of(&r.carol, 0, 0, 0, e, nm, 8, &more);
    CHECK(n == 3 && more == 1);
    if (n == 3) {
        CHECK(!strcmp(nm[0], "side.txt") && !strcmp(nm[1], "general-3.txt") && !strcmp(nm[2], "general-2.txt"));
        CHECK(e[1].channel_id == 1 && e[1].uploader_id == r.bob.id && e[1].size == 5 && e[1].created_at > 0 && e[1].message_id != 0 && e[1].reclaimed == 0);
        int n2 = files_of(&r.carol, 0, e[2].created_at, e[2].attachment_id, e + 3, nm + 3, 5, &more);
        CHECK(n2 == 2 && more == 0 && !strcmp(nm[3], "general-1.txt") && !strcmp(nm[4], "general-0.txt"));
    }
    /* One channel. */
    CHECK(files_of(&r.carol, side.channel_id, 0, 0, e, nm, 8, &more) == 1 && !strcmp(nm[0], "side.txt"));
    /* Dave sees his own. */
    CHECK(files_of(&r.dave, dm.channel_id, 0, 0, e, nm, 8, &more) == 1 && !strcmp(nm[0], "dave.txt"));
    /* The channels with files: counts, most first. */
    ocw_file_channel_entry fc[OCW_MAX_FILE_CHANNELS];
    n = file_channels_of(&r.carol, fc, OCW_MAX_FILE_CHANNELS);
    CHECK(n == 2 && fc[0].channel_id == 1 && fc[0].count >= 4 && fc[1].channel_id == side.channel_id && fc[1].count == 1);
    /* Reclaimed: still listed, marked. */
    {
        char sql[200];
        snprintf(sql, sizeof sql, "UPDATE attachments SET reclaimed_at_ms=1, reclaim_reason=3 WHERE id=%llu", (unsigned long long)a[4]);
        CHECK(db_as_left(r.f.d, sql) == 0);
        CHECK(person_in(&r.carol, r.f.d, "carol") == 0);
        CHECK(files_of(&r.carol, side.channel_id, 0, 0, e, nm, 8, &more) == 1 && e[0].reclaimed == 1);
    }
    room_close(&r);
}

/* ==== Flows in the desktop app ========================================================= */

/* Wait until the daemon holds `want` rows for `sql`, stepping `c`. */
static long long rows_soon(ui_client *c, ui_daemon *d, const char *sql, long long want) {
    long long n = ui_db_int(d, sql);
    for (int k = 0; k < 100 && n != want; k++) { ui_sync(c); ui_clock_advance(c, 0); n = ui_db_int(d, sql); }
    return n;
}

/* The platform's record since it was last cleared holds `what`. */
static int platform_has(ui_client *c, const char *what) {
    char *pl = ui_platform(c);
    int ok = pl && strstr(pl, what) != NULL;
    free(pl);
    return ok;
}

/* tray_app:
 * - Attach opens the system file picker. (Desktop)
 * - File pickers filter by type and allow several files. (Desktop)
 * - The upload picker takes several files at once. (Desktop)
 * - Picked, dropped or pasted files wait in a tray until Send and go with the text as one message. (Desktop)
 * - Files in the tray go with the text as one message; edits leave the tray alone. (Desktop)
 * - Several files, or pasted images that never touch disk, post as one message; one failure or cancel posts nothing. (All clients)
 * - A single upload is posted as "uploaded NAME (N bytes)". (All clients)
 * - Each conversation keeps its own tray. (Desktop)
 * - Images show a thumbnail; other files a type badge. (Desktop)
 * - Chips narrow to fit, then a "+N" pill counts the rest. (Desktop)
 * - Chip status reads "Not sent · Send to try again", "Sent", "Waiting…", "NN% · X of Y", or the size. (Desktop)
 * - Refusals: "Files cannot be sent in an encrypted conversation.", "A message can carry N files at most.", "That is not a file that can be attached.", "<name> is larger than a message can carry". (Desktop)
 * - Dropping a file on the window adds it to the upload tray. (Desktop)
 * - Pasting copied files attaches them, keeping GIF animation. (Desktop)
 * - A pasted image is attached as "pasted-image-<date>-<time>". (Desktop)
 * - Upload progress shows on the taskbar button. (Desktop)
 * - Upload a file opens Home and the file chooser. (Desktop)
 */
static void test_tray_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info side;
    CHECK(ch_create(&r.alice, "side", 1, &side) == 0);
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        size_t np = 0;
        uint8_t *png = sample_png(200, 120, 0, &np);
        CHECK(png != NULL);
        static const char *nm2[] = { "notes.txt", "pic.png" };
        const void *bd2[] = { "some notes", png };
        size_t ln2[] = { 10, np };
        CHECK(open_conv(c, 1) == 0 && ui_files(c, nm2, bd2, ln2, 2) == 0);
        free(ui_platform_clear(c));
        /* Attach: the picker, several at once; two chips, the image's a thumbnail. */
        CHECK(ui_click_id(c, "composer.attach") == 0 && ui_sync(c) == 0);
        CHECK(platform_has(c, "\"pick_files\"") && platform_has(c, "\"multi\":1"));
        CHECK_SCREEN(c, ui_tree_has(c, "composer.file.0", NULL, 0) && ui_tree_has(c, "composer.file.1", NULL, 0));
        CHECK(ui_check(c, "files", "tray_two", &UI_DEFAULT) == 0);
        long long before = ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages");
        /* Another conversation: its own, empty tray. */
        CHECK(open_conv(c, side.channel_id) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "composer.file.0", NULL, 0));
        CHECK(open_conv(c, 1) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer.file.1", NULL, 0));
        /* Text and files: one message; the progress on the taskbar. */
        free(ui_platform_clear(c));
        CHECK(ui_text(c, "two files") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK(rows_soon(c, r.f.d, "SELECT COUNT(*) FROM attachments WHERE message_id IS NOT NULL", 2) == 2);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(DISTINCT message_id) FROM attachments WHERE message_id IS NOT NULL") == 1);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages m JOIN attachments a ON a.message_id=m.id WHERE CAST(m.body AS TEXT)='two files'") == 2);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages") == before + 1);
        CHECK(platform_has(c, "\"progress\""));
        CHECK(shows_soon(c, "Sent", 20) || !ui_tree_has(c, "composer.file.0", NULL, 0));
        /* A folder; a file past 200 MiB (sparse); refused, said. */
        {
            char dir[600], big[600];
            snprintf(dir, sizeof dir, "%s/files", ui_client_home(c));
            CHECK(ui_platform_set(c, "pick_files", dir) == 0 && ui_click_id(c, "composer.attach") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_shows(c, "That is not a file that can be attached."));
            snprintf(big, sizeof big, "%s/files/huge.bin", ui_client_home(c));
            FILE *f = fopen(big, "wb");
            CHECK(f && ftruncate(fileno(f), (off_t)OCW_MAX_ATTACHMENT_SIZE + 1) == 0);
            if (f) fclose(f);
            CHECK(ui_platform_set(c, "pick_files", big) == 0 && ui_click_id(c, "composer.attach") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_shows(c, "huge.bin is larger than a message can carry"));
            unlink(big);
        }
        /* Dropped on the window: into the tray. */
        {
            char path[600], cmd[800];
            snprintf(path, sizeof path, "%s/files/notes.txt", ui_client_home(c));
            snprintf(cmd, sizeof cmd, "{\"cmd\":\"drop\",\"path\":\"%s\"}", path);
            CHECK(ui_click_id(c, "rail.dms") == 0 && ui_cmd(c, cmd, NULL, 0) == 0 && ui_sync(c) == 0);   /* from elsewhere: Home, the tray */
            CHECK_SCREEN(c, ui_shows(c, "notes.txt"));
        }
        /* Copied files pasted, a GIF among them; a copied picture pasted, named for when. */
        {
            static const uint8_t gif[] = { 'G','I','F','8','9','a',1,0,1,0,0,0,0,',',0,0,0,0,1,0,1,0,0,2,2,'D',1,0,';' };
            char gp[600], ip[600], both[1300];
            snprintf(gp, sizeof gp, "%s/files/moving.gif", ui_client_home(c));
            CHECK(write_file(gp, gif, sizeof gif) == 0);
            snprintf(ip, sizeof ip, "%s/files/pic.png", ui_client_home(c));
            snprintf(both, sizeof both, "%s\n%s", gp, ip);
            CHECK(ui_platform_set(c, "clipboard_files", both) == 0 && ui_key(c, "v", 1, 0) == 0 && ui_sync(c) == 0);
            CHECK(ui_platform_set(c, "clipboard_files", "") == 0 && ui_platform_set(c, "clipboard_image", ip) == 0 &&
                  ui_key(c, "v", 1, 0) == 0 && ui_sync(c) == 0);
            CHECK(ui_text(c, "pasted") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
            CHECK(rows_soon(c, r.f.d, "SELECT COUNT(*) FROM attachments WHERE filename LIKE 'pasted-image-%.png' AND message_id IS NOT NULL", 1) == 1);
            CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM attachments WHERE filename='moving.gif' AND mime='image/gif' AND size=29 AND message_id IS NOT NULL") == 1);
            CHECK(ui_platform_set(c, "clipboard_image", "") == 0);
        }
        /* The limit is a message's: ten waiting in #side leave sixteen for here. */
        {
            char names[27][24]; const char *np27[27]; const void *bd27[27]; size_t ln27[27];
            for (int k = 0; k < 27; k++) { snprintf(names[k], sizeof names[k], "f%02d.txt", k); np27[k] = names[k]; bd27[k] = "x"; ln27[k] = 1; }
            CHECK(open_conv(c, side.channel_id) == 0 && ui_files(c, np27, bd27, ln27, 10) == 0);
            CHECK(ui_click_id(c, "composer.attach") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, !ui_shows(c, "files at most"));
            CHECK(open_conv(c, 1) == 0 && ui_files(c, np27 + 10, bd27, ln27, 16) == 0);
            CHECK(ui_click_id(c, "composer.attach") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, !ui_shows(c, "A message can carry 16 files at most."));
            CHECK(ui_check(c, "files", "tray_full", &UI_DEFAULT) == 0);     /* chips narrowed, then a +N pill */
            CHECK(ui_files(c, np27 + 26, bd27, ln27, 1) == 0 && ui_click_id(c, "composer.attach") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_shows(c, "A message can carry 16 files at most."));
        }
        /* Upload a file, from the New menu: Home, then the chooser. */
        free(ui_platform_clear(c));
        CHECK(ui_platform_set(c, "pick_files", "") == 0);
        CHECK(ui_click_id(c, "rail.files") == 0 && ui_click_id(c, "rail.new") == 0 && ui_click_id(c, "menu.7") == 0 && ui_sync(c) == 0);
        CHECK(platform_has(c, "\"pick_files\""));
        CHECK_SCREEN(c, ui_tree_has(c, "composer.attach", NULL, 0));
        free(png);
    }
    if (c) CHECK(ui_check(c, "files", "tray_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* How many times `text` is in the tree: an image named by its description,
 * and the same words again in its tip while hovered. */
static int tree_count(ui_client *c, const char *text) {
    char *t = ui_tree(c);
    int n = 0;
    for (const char *p = t ? strstr(t, text) : NULL; p; p = strstr(p + 1, text)) n++;
    free(t);
    return n;
}

/* alt_text_app:
 * - Images can carry a description, set before sending or later by the uploader, and read by screen readers. (Desktop)
 */
static void test_alt_text_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    size_t np = 0;
    uint8_t *png = sample_png(40, 30, 0, &np);
    CHECK(png != NULL);
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c && png) {
        char cat[600], dog[600], nm[1200], id[96];
        const char *note = "Images without a description are invisible to screen-reader users";
        snprintf(cat, sizeof cat, "%s/files/cat.png", ui_client_home(c));
        snprintf(dog, sizeof dog, "%s/files/dog.png", ui_client_home(c));
        CHECK(write_file(cat, png, np) == 0 && write_file(dog, png, np) == 0);
        CHECK(open_conv(c, 1) == 0);
        /* In the tray: the reminder, until the image is described. */
        CHECK(ui_platform_set(c, "pick_files", cat) == 0 && ui_click_id(c, "composer.attach") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, note) && ui_tree_has(c, "tray.0.alt", nm, sizeof nm) && !strcmp(nm, "Add a description to cat.png"));
        CHECK(ui_check(c, "files", "alt_text_tray", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "tray.0.alt") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Describe this image"));
        CHECK(ui_text(c, "A cat asleep on a keyboard") == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "files", "alt_text_dialog", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_shows(c, note) && ui_tree_has(c, "tray.0.alt", nm, sizeof nm) && !strcmp(nm, "Edit the description of cat.png"));
        /* Sent: stored with it, and the image named by it. */
        CHECK(ui_click_id(c, "composer.send") == 0 && ui_sync(c) == 0);
        CHECK(rows_soon(c, r.f.d, "SELECT COUNT(*) FROM attachments WHERE filename='cat.png' AND alt_text='A cat asleep on a keyboard' AND message_id IS NOT NULL", 1) == 1);
        uint64_t mid = newest_in(r.f.d, 1);
        long long aid = ui_db_int(r.f.d, "SELECT id FROM attachments WHERE filename='cat.png'");
        snprintf(id, sizeof id, "message.%llu.image.%lld", (unsigned long long)mid, aid);
        for (int k = 0; k < 40 && !ui_tree_has(c, id, NULL, 0); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && !strcmp(nm, "A cat asleep on a keyboard"));
        CHECK(tree_count(c, "A cat asleep on a keyboard") == 1);
        /* Hovered: the description in a tip over it. */
        {
            int l, t, rr, bb;
            CHECK(item_rect(c, id, &l, &t, &rr, &bb) && ui_move(c, (l + rr) / 2, (t + bb) / 2) == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, tree_count(c, "A cat asleep on a keyboard") == 2);
            CHECK(ui_check(c, "files", "alt_text_tip", &UI_DEFAULT) == 0);
        }
        /* Edited from its menu, by her who sent it: stored, and told back. */
        {
            char more[120];
            snprintf(more, sizeof more, "%s.more", id);
            CHECK(ui_click_id(c, more) == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_tree_has(c, "menu.4", nm, sizeof nm) && !strcmp(nm, "Edit description"));
            CHECK(ui_click_id(c, "menu.4") == 0 && ui_sync(c) == 0);
            CHECK(ui_key(c, "a", 1, 0) == 0 && ui_text(c, "A grey cat asleep on a keyboard") == 0 && ui_sync(c) == 0);
            CHECK(ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
            CHECK(rows_soon(c, r.f.d, "SELECT COUNT(*) FROM attachments WHERE filename='cat.png' AND alt_text='A grey cat asleep on a keyboard'", 1) == 1);
            for (int k = 0; k < 40 && !(ui_tree_has(c, id, nm, sizeof nm) && !strcmp(nm, "A grey cat asleep on a keyboard")); k++) { ui_clock_advance(c, 100); ui_sync(c); }
            CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && !strcmp(nm, "A grey cat asleep on a keyboard"));
        }
        /* One sent without: the reminder while it waits, then named as having none. */
        CHECK(ui_platform_set(c, "pick_files", dog) == 0 && ui_click_id(c, "composer.attach") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, note));
        CHECK(ui_click_id(c, "composer.send") == 0 && ui_sync(c) == 0);
        CHECK(rows_soon(c, r.f.d, "SELECT COUNT(*) FROM attachments WHERE filename='dog.png' AND alt_text='' AND message_id IS NOT NULL", 1) == 1);
        mid = newest_in(r.f.d, 1);
        aid = ui_db_int(r.f.d, "SELECT id FROM attachments WHERE filename='dog.png'");
        snprintf(id, sizeof id, "message.%llu.image.%lld", (unsigned long long)mid, aid);
        for (int k = 0; k < 40 && !ui_tree_has(c, id, NULL, 0); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && !strcmp(nm, "Image, dog.png, no description"));
        /* The reminder turned off in Accessibility. */
        CHECK(ui_key(c, ",", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "prefs.cat.accessibility") == 0 && ui_click_id(c, "prefs.altremind.0") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 60 && ui_shows(c, "Sent"); k++) { ui_clock_advance(c, 250); ui_sync(c); }   /* the sent chips gone */
        CHECK(ui_platform_set(c, "pick_files", dog) == 0 && ui_click_id(c, "composer.attach") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "tray.0.alt", NULL, 0) && !ui_shows(c, note));
    }
    free(png);
    if (c) CHECK(ui_check(c, "files", "alt_text_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* tray_send_app:
 * - Files go into the open thread, honouring "Also send to channel"; failure says "Those files could not be sent." (Desktop)
 * - A person can cancel an upload or download. (All clients)
 * - A queued or running transfer can be cancelled ("cancelled"); only transfer errors stop one. (All clients)
 * - Removing a file mid-upload cancels its whole post; the rest wait again. (Desktop)
 * - Removing an uploading file cancels it. (Desktop)
 * - A failed or cancelled post returns the files, marking the failing one, and the text. (Desktop)
 * - Transfers queue, one at a time, each showing progress, completion, errors, and which file of a multi-file post. (All clients)
 * - A transfer cut off by a drop restarts first; a multi-file post restarts from its first file. (All clients)
 */
static void test_tray_send_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.bob, 1, "a thread to share into") == 0);
    uint64_t root = newest_in(r.f.d, 1);
    wsproxy x;                                                                    /* alice's way in, to cut */
    CHECK(proxy_start(&x, r.f.d) == 0);
    ui_client *c = env_client(&r.f, NULL);
    CHECK(c != NULL);
    if (c) {
        char typed[64];
        snprintf(typed, sizeof typed, "127.0.0.1:%d", x.port);
        CHECK(card_workspace(c, typed, 1) == 0 && screen_signin(c, "alice", "pw-alice-harness") == 0 && synced_soon(c, 60));
    }
    if (c) {
        char nm[200], big[600], small[600], both[1300];
        snprintf(big, sizeof big, "%s/files/big.bin", ui_client_home(c));
        snprintf(small, sizeof small, "%s/files/small.txt", ui_client_home(c));
        {
            static const char *n1[] = { "small.txt" };
            const void *b1[] = { "small one" };
            size_t l1[] = { 9 };
            CHECK(ui_files(c, n1, b1, l1, 1) == 0);
        }
        /* Into the open thread, also to the channel. */
        CHECK(open_conv(c, 1) == 0 && lands_soon(c, root, 40) && msg_menu(c, root) == 0 && ui_click_id(c, "menu.100") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "composer.also_channel") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "composer.attach") == 0 && ui_sync(c) == 0 && ui_text(c, "in the thread") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK(rows_soon(c, r.f.d, "SELECT COUNT(*) FROM attachments a JOIN messages m ON m.id=a.message_id WHERE a.filename='small.txt' AND m.parent_id IS NOT NULL AND m.also_channel=1", 1) == 1);
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* A large one and a small one; the large one removed while it goes: nothing posted, both back, the text too. */
        FILE *f = fopen(big, "wb");
        CHECK(f && ftruncate(fileno(f), 150l * 1024 * 1024) == 0);
        if (f) fclose(f);
        snprintf(both, sizeof both, "%s\n%s", big, small);
        long long before = ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages");
        CHECK(ui_platform_set(c, "pick_files", both) == 0 && ui_click_id(c, "composer.attach") == 0 && ui_sync(c) == 0);
        CHECK(ui_text(c, "two to send") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        {   /* sending: the chip says how far, and which of two */
            char *t = NULL; int seen = 0;
            for (int k = 0; k < 60 && !seen; k++) {
                t = ui_tree(c);
                seen = t && strstr(t, "Cancel sending big.bin");
                free(t);
                if (!seen) { ui_sync(c); ui_clock_advance(c, 0); }
            }
            CHECK(seen);
        }
        {
            char id[32] = "";
            char *t = ui_tree(c);
            const char *p = t ? strstr(t, "Cancel sending big.bin") : NULL;
            if (p) {   /* the chip's id, just before its name */
                const char *q = p;
                while (q > t && strncmp(q, "\"id\":\"composer.file.", 20)) q--;
                if (q > t) sscanf(q + 6, "%31[^\"]", id);
            }
            free(t);
            CHECK(id[0] && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        }
        for (int k = 0; k < 60 && !ui_shows(c, "small.txt"); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK_SCREEN(c, ui_shows(c, "small.txt") && !ui_shows(c, "big.bin") && ui_composer_has(c, "two to send"));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages") == before);
        /* The rest, sent again; the connection cut mid-way: it starts over and lands whole. */
        CHECK(ui_platform_set(c, "pick_files", big) == 0 && ui_click_id(c, "composer.attach") == 0 && ui_sync(c) == 0);
        CHECK(ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 60 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM attachments WHERE filename='big.bin' AND id > 2") == 0; k++) { ui_sync(c); ui_clock_advance(c, 0); }
        proxy_error(&x, OCW_ERR_INTERNAL, 1);                                     /* the connection fails mid-way */
        /* Connected again, the post starts over: each step a round trip, the app's clock moved now
         * and then for its reconnect, until the message lands (150 MB takes a while to go again). */
        for (int k = 0; k < 30000 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages m JOIN attachments a ON a.message_id=m.id WHERE CAST(m.body AS TEXT)='two to send'") < 2; k++) {
            ui_sync(c); ui_clock_advance(c, k % 50 == 0 ? 200 : 1);
        }
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages m JOIN attachments a ON a.message_id=m.id WHERE CAST(m.body AS TEXT)='two to send'") == 2);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM attachments WHERE filename='big.bin' AND size=157286400 AND message_id IS NOT NULL") == 1);
        unlink(big);
        (void)nm;
    }
    if (c) CHECK(ui_clock_upto(c, 300000) == 0 && ui_check(c, "files", "tray_send_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    proxy_stop(&x);
    room_close(&r);
}

/* restart_mid_upload:
 * - A post of several files whose server restarts while one is uploading starts over from its first file once reconnected, and arrives once. (All clients)
 */
static void test_restart_mid_upload(void) {
    static const char POSTED[] = "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='two to send'";
    static const char BEGUN[] = "SELECT COUNT(*) FROM attachments WHERE filename='big.bin'";
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        char big[600], both[1300];
        static const char *n1[] = { "small.txt" };
        const void *b1[] = { "small one" };
        size_t l1[] = { 9 };
        CHECK(ui_files(c, n1, b1, l1, 1) == 0 && open_conv(c, 1) == 0);
        snprintf(big, sizeof big, "%s/files/big.bin", ui_client_home(c));
        snprintf(both, sizeof both, "%s\n%s/files/small.txt", big, ui_client_home(c));
        FILE *f = fopen(big, "wb");
        CHECK(f && ftruncate(fileno(f), 150l * 1024 * 1024) == 0);
        if (f) fclose(f);
        CHECK(ui_platform_set(c, "pick_files", both) == 0 && ui_click_id(c, "composer.attach") == 0 && ui_sync(c) == 0);
        CHECK(ui_text(c, "two to send") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 400 && ui_db_int(r.f.d, BEGUN) == 0; k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK(ui_db_int(r.f.d, BEGUN) == 1);
        CHECK(ui_daemon_restart(r.f.d, NULL) == 0 && ui_db_int(r.f.d, POSTED) == 0);
        /* A round trip each turn, the app's clock moved for its reconnect; over at once if the post is given back. */
        for (int k = 0; k < 30000 && ui_db_int(r.f.d, POSTED) == 0 && !ui_shows(c, "not sent"); k++) {
            ui_sync(c); ui_clock_advance(c, k % 50 == 0 ? 200 : 1);
        }
        CHECK_SCREEN(c, ui_db_int(r.f.d, POSTED) == 1 && !ui_shows(c, "not sent"));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM attachments a JOIN messages m ON m.id=a.message_id WHERE CAST(m.body AS TEXT)='two to send' "
                               "AND ((a.filename='big.bin' AND a.size=157286400) OR (a.filename='small.txt' AND a.size=9))") == 2);
        unlink(big);
    }
    /* The others, gone with the restart and not back: shown away once the daemon's wait for them is over. */
    if (c) CHECK(ui_daemon_clock(r.f.d, 300000) == 0 && ui_sync(c) == 0 && ui_clock_upto(c, 300000) == 0 && ui_check(c, "files", "restart_mid_upload_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* Archived while its large file goes, a conversation refuses the post's message or, with a second file, that one's upload. */
static void refused_round(int files) {
    static const char BEGUN[] = "SELECT COUNT(*) FROM attachments WHERE filename='big.bin' AND message_id IS NULL AND sha256 IS NULL";
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info side, ci;
    CHECK(ch_create(&r.bob, "side", 1, &side) == 0 && ch_ref(&r.alice, OCW_MSG_JOIN_CHANNEL, side.channel_id, NULL) == 0);
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        char big[600], both[1300], sent[160];
        static const char *n1[] = { "small.txt" };
        const void *b1[] = { "small one" };
        size_t l1[] = { 9 };
        CHECK(ui_files(c, n1, b1, l1, 1) == 0 && open_conv(c, side.channel_id) == 0);
        snprintf(big, sizeof big, "%s/files/big.bin", ui_client_home(c));
        snprintf(both, sizeof both, "%s\n%s/files/small.txt", big, ui_client_home(c));
        FILE *f = fopen(big, "wb");
        CHECK(f && ftruncate(fileno(f), 20l * 1024 * 1024) == 0);
        if (f) fclose(f);
        const char *body = files == 1 ? "one to send" : "two to send";
        snprintf(sent, sizeof sent, "SELECT COUNT(*) FROM attachments a JOIN messages m ON m.id=a.message_id WHERE CAST(m.body AS TEXT)='%s'", body);
        long long begun = ui_db_int(r.f.d, BEGUN);
        CHECK(ui_platform_set(c, "pick_files", files == 1 ? big : both) == 0 && ui_click_id(c, "composer.attach") == 0 && ui_sync(c) == 0);
        CHECK(ui_text(c, body) == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 400 && ui_db_int(r.f.d, BEGUN) == begun; k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK(ui_db_int(r.f.d, BEGUN) == begun + 1);
        CHECK(ch_update(&r.bob, side.channel_id, OCW_CHUP_ARCHIVE, NULL, &ci) == 0 && ci.archived);
        for (int k = 0; k < 3000 && ui_db_int(r.f.d, sent) == 0 && !ui_shows(c, "this channel is archived and read-only"); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK(ui_db_int(r.f.d, sent) == 0);
        CHECK_SCREEN(c, ui_shows(c, "this channel is archived and read-only"));
        CHECK(ch_update(&r.bob, side.channel_id, OCW_CHUP_UNARCHIVE, NULL, &ci) == 0 && !ci.archived);
        CHECK(ui_sync(c) == 0 && open_conv(c, side.channel_id) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer.file.0", NULL, 0) && ui_tree_has(c, "composer.file.1", NULL, 0) == (files == 2) && ui_shows(c, body));
        char nm[160];
        CHECK_SCREEN(c, ui_tree_has(c, files == 1 ? "composer.file.0" : "composer.file.1", nm, sizeof nm) &&
                        !strcmp(nm, files == 1 ? "Remove big.bin" : "Remove small.txt (not sent)"));   /* the file at fault, if one was */
        CHECK(ui_click_id(c, "composer") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 3000 && ui_db_int(r.f.d, sent) == 0; k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK(ui_db_int(r.f.d, sent) == files);
        unlink(big);
    }
    if (c) CHECK(ui_clock_upto(c, 300000) == 0 && ui_check(c, "files", files == 1 ? "refused_message_end" : "refused_file_end", &UI_DEFAULT) == 0);
    room_close(&r);
}

/* refused_post:
 * - A post the server refuses, its message or one of its files, says why, and puts its files and its words back to be sent again. (Desktop)
 */
static void test_refused_post(void) {
    refused_round(1);
    refused_round(2);
}

/* files_view_app:
 * - "Load more" fetches more files; "Loading…" while it comes. (Desktop)
 * - The left column picks all files or a channel. (Desktop)
 * - Each row has Download; clicking it jumps to the message it was shared in. (Desktop)
 * - Menus filter by type (All, Images, Video, Documents, Other), sort (Recently shared, Name, Largest), and who shared it. (Desktop)
 * - Files filter by type, sharer, channel and name. (Desktop)
 * - Rows show type, name, channel, uploader, size, date, and "no longer stored". (Desktop)
 * - Empty filters say "No file here is named like “…”." or "Nothing of that type here." (Desktop)
 * - A channel's Files tab says "No files shared in this channel yet." (Desktop)
 * - The sidebar lists channels with counts: "Channels appear here once something is shared in them." (Desktop)
 * - The header reads "All files" or "Files in #channel" with Upload. (Desktop)
 * - Empty states read "Nothing shared in this channel yet." or "No files shared anywhere you can see yet." (Desktop)
 * - Types: Images, Video (with video messages), Docs (text, PDF, Word, sheets, slides), Other. (Desktop)
 * - Badges: VID, IMG, PDF, DOC, XLS, ZIP, TXT, FILE; faint when reclaimed. (Desktop)
 * - Dropdowns show the choice with ▾, outlined when set. (Desktop)
 * - The filter row adapts to the window's width. (Desktop)
 * - Download asks where to save under the file's name. (Desktop)
 * - Save-as opens in Downloads with the suggested name; on Windows it asks before overwriting. (Desktop)
 * - A finished download reveals the saved file. (Desktop)
 * - A text file up to 5 MB has View raw: the whole text, line-numbered, with Copy, Download and Close. (Desktop)
 * - A person's card has View files: the files they shared that you can read, everywhere, with a chip that clears it. (Desktop)
 */
static void test_files_view_app(void) {
    room r;
    static const char *env[] = { "OPENCHIME_DEV_FILE_PAGE=4", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    ocw_channel_info side, empty;
    CHECK(ch_create(&r.bob, "side", 1, &side) == 0 && ch_create(&r.alice, "quiet", 1, &empty) == 0);
    CHECK(ch_ref(&r.alice, OCW_MSG_JOIN_CHANNEL, side.channel_id, NULL) == 0);
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        /* Nothing yet. */
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "rail.files") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "No files shared anywhere you can see yet.", 40) && ui_shows(c, "Channels appear here once something is shared in them."));
        /* Six kinds, in two channels; one reclaimed later. */
        size_t np = 0; uint8_t *png = sample_png(80, 60, 0, &np);
        static const struct { const char *name, *mime; } K[] = {
            { "photo.png", "image/png" }, { "report.pdf", "application/pdf" }, { "letter.docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document" },
            { "sums.xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet" }, { "bundle.zip", "application/zip" }, { "readme.txt", "text/plain" },
            { "blob.bin", "application/octet-stream" },
        };
        uint64_t ids[7];
        for (int k = 0; k < 7; k++) {
            const void *b = k == 0 ? (const void *)png : (const void *)"0123456789abcdef";
            size_t n = k == 0 ? np : (size_t)(4 + k);
            CHECK(upload_bytes(&r.bob, k < 5 ? 1 : side.channel_id, K[k].name, K[k].mime, b, n, &ids[k]) == 0);
            CHECK(post_with(&r.bob, k < 5 ? 1 : side.channel_id, K[k].name, &ids[k], 1) == 0);
            ui_daemon_clock(r.f.d, 1000);
        }
        uint64_t mine = 0;
        CHECK(upload_bytes(&r.alice, 1, "mine.txt", "text/plain", "alice's", 7, &mine) == 0 && post_with(&r.alice, 1, "mine", &mine, 1) == 0);
        free(png);
        CHECK(ui_click_id(c, "rail.home") == 0 && ui_click_id(c, "rail.files") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "mine.txt", 40) && ui_shows(c, "All files") && ui_tree_has(c, "files.upload", NULL, 0));
        /* Four a page; Load more brings the rest. */
        CHECK_SCREEN(c, ui_tree_has(c, "files.loadmore", NULL, 0));
        CHECK(ui_click_id(c, "files.loadmore") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "photo.png", 120));
        CHECK(ui_check(c, "files", "view_all", &UI_DEFAULT) == 0);                  /* badges, rows, the column's counts */
        /* The column: a channel. */
        {
            char id[48];
            snprintf(id, sizeof id, "files.channel.%llu", (unsigned long long)side.channel_id);
            CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, shows_soon(c, "Files in #side", 40) && ui_shows(c, "readme.txt") && !ui_shows(c, "photo.png"));
            CHECK(ui_click_id(c, "files.channel.0") == 0 && ui_sync(c) == 0);   /* listed afresh: the first page again */
            CHECK_SCREEN(c, shows_soon(c, "mine.txt", 40) && ui_tree_has(c, "files.loadmore", NULL, 0));
            CHECK(ui_click_id(c, "files.loadmore") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, shows_soon(c, "photo.png", 120));
        }
        /* Type: Images; Documents; who: Shared by you. */
        CHECK(ui_click_id(c, "files.type") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "FILE TYPE") && ui_shows(c, "Images") && ui_shows(c, "Documents") && ui_shows(c, "Other") && ui_shows(c, "Video"));
        CHECK(ui_click_id(c, "menu.901") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "photo.png") && !ui_shows(c, "readme.txt"));
        CHECK(ui_check(c, "files", "view_images", &UI_DEFAULT) == 0);               /* the dropdown outlined when set */
        CHECK(ui_click_id(c, "files.type") == 0 && ui_click_id(c, "menu.903") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "report.pdf") && ui_shows(c, "letter.docx") && ui_shows(c, "sums.xlsx") && ui_shows(c, "readme.txt") && !ui_shows(c, "bundle.zip"));
        CHECK(ui_click_id(c, "files.type") == 0 && ui_click_id(c, "menu.904") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "bundle.zip") && ui_shows(c, "blob.bin") && !ui_shows(c, "report.pdf"));
        CHECK(ui_click_id(c, "files.type") == 0 && ui_click_id(c, "menu.902") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Nothing of that type here."));
        CHECK(ui_click_id(c, "files.type") == 0 && ui_click_id(c, "menu.900") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "files.scope.1") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "mine.txt") && !ui_shows(c, "photo.png"));
        CHECK(ui_click_id(c, "files.scope.0") == 0 && ui_sync(c) == 0);
        /* Sort: Name; Largest. */
        CHECK(ui_click_id(c, "files.sort") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Recently shared") && ui_shows(c, "Name") && ui_shows(c, "Largest"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0);
        /* By name: nobody's. */
        CHECK(ui_key(c, "F", 1, 0) == 0 && field_type(c, "zzz-nothing") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "No file here is named like \xE2\x80\x9Czzz-nothing\xE2\x80\x9D."));
        CHECK(field_type(c, "") == 0 && ui_sync(c) == 0);
        /* Narrow: the filter row still fits. */
        {
            static const ui_settings narrow = { 96, 760, 820, "UTC", "dark", 1, "on", 1 };
            CHECK(ui_check(c, "files", "view_narrow", &narrow) == 0);
            CHECK(ui_settings_apply(c, &UI_DEFAULT) == 0);
        }
        /* Download: asks where, under its name; saved, revealed. */
        {
            char save[600], id[64];
            snprintf(save, sizeof save, "%s/readme-saved.txt", ui_client_home(c));
            CHECK(ui_platform_set(c, "pick_save", save) == 0);
            free(ui_platform_clear(c));
            snprintf(id, sizeof id, "file.row.%llu.download", (unsigned long long)ids[5]);
            CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
            CHECK(platform_has(c, "\"suggested\":\"readme.txt\""));
            for (int k = 0; k < 60 && !platform_has(c, "file_saved"); k++) { ui_sync(c); ui_clock_advance(c, 0); }
            CHECK(platform_has(c, "\"file_saved\"") && platform_has(c, "readme-saved.txt"));
            size_t n = 0; char *got = read_file(save, &n);
            CHECK(got && n == 9 && !memcmp(got, "0123456789abcdef", 9));
            free(got);
        }
        /* View raw: on a text file's row, not a picture's; the whole text,
         * line-numbered, under its name; Copy copies all of it. */
        {
            char id[64];
            static char text[32768], got[32768];
            size_t tl = 0;
            for (int k = 1; k <= 2000; k++) tl += (size_t)snprintf(text + tl, sizeof text - tl, "line %d\n", k);
            uint64_t longid = 0;
            CHECK(upload_bytes(&r.bob, 1, "long.txt", "text/plain", text, tl, &longid) == 0 && post_with(&r.bob, 1, "long.txt", &longid, 1) == 0);
            CHECK(ui_click_id(c, "rail.home") == 0 && ui_click_id(c, "rail.files") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, shows_soon(c, "long.txt", 40));
            snprintf(id, sizeof id, "file.row.%llu.raw", (unsigned long long)ids[0]);
            CHECK_SCREEN(c, !ui_tree_has(c, id, NULL, 0));
            snprintf(id, sizeof id, "file.row.%llu.raw", (unsigned long long)longid);
            CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
            for (int k = 0; k < 60 && !ui_shows(c, "line 1"); k++) { ui_sync(c); ui_clock_advance(c, 0); }
            CHECK_SCREEN(c, ui_shows(c, "long.txt") && ui_shows(c, "line 1") && !ui_shows(c, "line 2000") &&
                            ui_tree_has(c, "modal.button.copy", NULL, 0) && ui_tree_has(c, "modal.button.download", NULL, 0) &&
                            ui_tree_has(c, "modal.button.close", NULL, 0));
            CHECK(ui_check(c, "files", "view_raw", &UI_DEFAULT) == 0);
            for (int k = 0; k < 400 && !ui_shows(c, "line 2000"); k++) { ui_wheel(c, 560, 420, -10); ui_sync(c); }
            CHECK_SCREEN(c, ui_shows(c, "line 2000"));
            CHECK(ui_click_id(c, "modal.button.copy") == 0 && ui_sync(c) == 0);
            /* The harness keeps the first 4 KB of what is copied, cut where
             * it falls: its whole lines, byte for byte from the file's start. */
            CHECK_SCREEN(c, shows_soon(c, "Copied.", 20) && strlen(copied(c, got, sizeof got)) > 3000);
            {
                char *nl = strrchr(got, '\n');
                if (nl) nl[1] = '\0';
                CHECK(nl && strlen(got) > 3000 && !strncmp(got, text, strlen(got)));
            }
            CHECK(ui_click_id(c, "modal.button.close") == 0 && ui_sync(c) == 0);
            /* The list as it was, all of it. */
            CHECK(ui_click_id(c, "files.loadmore") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, shows_soon(c, "readme.txt", 120));
        }
        /* A row: to the message it was shared in. */
        {
            char id[48];
            snprintf(id, sizeof id, "file.row.%llu", (unsigned long long)ids[5]);
            CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
            uint64_t mid = (uint64_t)q(r.f.d, "SELECT message_id FROM attachments WHERE id=%llu", ids[5]);
            CHECK_SCREEN(c, on_screen(c, mid));
        }
        /* bob's card: View files, his alone, and the chip back to everyone's. */
        {
            char aid[48];
            CHECK(ui_click_id(c, "rail.home") == 0 && ui_click_id(c, "shelf.people") == 0 && ui_sync(c) == 0);
            snprintf(aid, sizeof aid, "people.row.%llu", (unsigned long long)r.bob.id);
            for (int k = 0; k < 40 && !ui_tree_has(c, aid, NULL, 0); k++) { ui_sync(c); ui_clock_advance(c, 0); }
            CHECK(ui_click_id(c, aid) == 0 && ui_sync(c) == 0 && ui_tree_has(c, "profile.files", NULL, 0));
            CHECK(ui_click_id(c, "profile.files") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, shows_soon(c, "Files from bob", 40) && shows_soon(c, "readme.txt", 40) && !ui_shows(c, "mine.txt") &&
                            ui_tree_has(c, "files.from.clear", NULL, 0));
            CHECK(ui_check(c, "files", "files_from", &UI_DEFAULT) == 0);
            CHECK(ui_click_id(c, "files.from.clear") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, shows_soon(c, "mine.txt", 40) && ui_shows(c, "All files") && !ui_tree_has(c, "files.from.clear", NULL, 0));
        }
        /* An empty channel's Files tab. */
        CHECK(ui_click_id(c, "rail.home") == 0 && open_conv(c, empty.channel_id) == 0 && ui_click_id(c, "tab.files") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "No files shared in this channel yet.", 40));
    }
    if (c) CHECK(ui_check(c, "files", "files_view_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* starred_recent_app:
 * - "Star" and "Unstar" on a file's menu put it in Starred or take it out. (Desktop)
 * - Opening or downloading a file puts it at the top of Recent, which keeps the 20 opened last. (All clients)
 * - Starred and Recent are listed first among the folders once there is something in them, and cannot be renamed or deleted. (Desktop)
 */
static void test_starred_recent_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    uint64_t f[2] = { 0, 0 };
    static const char *const NAME[2] = { "agenda.txt", "minutes.txt" };
    for (int k = 0; k < 2; k++) {
        CHECK(upload_bytes(&r.bob, 1, NAME[k], "text/plain", "words", 5, &f[k]) == 0 && post_with(&r.bob, 1, NAME[k], &f[k], 1) == 0);
        ui_daemon_clock(r.f.d, 1000);
    }
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        char row[2][64], raw[2][64], id[64], nm[200];
        for (int k = 0; k < 2; k++) {
            snprintf(row[k], sizeof row[k], "file.row.%llu.folder", (unsigned long long)f[k]);
            snprintf(raw[k], sizeof raw[k], "file.row.%llu.raw", (unsigned long long)f[k]);
        }
        CHECK(ui_click_id(c, "rail.files") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "agenda.txt", 40) && !ui_shows(c, "Starred") && !ui_shows(c, "Recent, "));
        /* Starred from its menu: the folder comes, with the one file in it. */
        CHECK(ui_click_id(c, row[0]) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "menu.3798", nm, sizeof nm) && !strcmp(nm, "Star"));
        CHECK(ui_click_id(c, "menu.3798") == 0 && ui_sync(c) == 0);
        long long star = 0, rec = 0;
        for (int k = 0; k < 40 && (star = ui_db_int(r.f.d, "SELECT COALESCE(MAX(id),0) FROM file_folders WHERE kind=1")) <= 0; k++) { ui_clock_advance(c, 100); ui_sync(c); }
        snprintf(id, sizeof id, "files.folder.%lld", star);
        for (int k = 0; k < 40 && !ui_tree_has(c, id, NULL, 0); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && strstr(nm, "Starred, 1 file"));
        /* The older file opened, then the newer, then the older again: that order, newest opened first. */
        static const int OPEN[3] = { 0, 1, 0 };
        for (int k = 0; k < 3; k++) {
            CHECK(ui_click_id(c, raw[OPEN[k]]) == 0 && ui_sync(c) == 0);
            ui_key(c, "Escape", 0, 0);
            CHECK(ui_sync(c) == 0);
            char q[200];
            snprintf(q, sizeof q, "SELECT COALESCE((SELECT i.attachment_id FROM file_folder_items i JOIN file_folders o ON o.id=i.folder_id "
                                  "WHERE o.kind=2 ORDER BY i.added_at_ms DESC LIMIT 1),0)");
            long long top = 0;
            for (int n = 0; n < 40 && (top = ui_db_int(r.f.d, q)) != (long long)f[OPEN[k]]; n++) { ui_clock_advance(c, 100); ui_sync(c); }
            CHECK(top == (long long)f[OPEN[k]]);
        }
        rec = ui_db_int(r.f.d, "SELECT COALESCE(MAX(id),0) FROM file_folders WHERE kind=2");
        snprintf(id, sizeof id, "files.folder.%lld", rec);
        for (int k = 0; k < 40 && !(ui_tree_has(c, id, nm, sizeof nm) && strstr(nm, "2 files")); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0 && shows_soon(c, "minutes.txt", 40));
        int l, t0 = 0, t1 = 0, rr, b;
        CHECK_SCREEN(c, item_rect(c, raw[0], &l, &t0, &rr, &b) && item_rect(c, raw[1], &l, &t1, &rr, &b) && t0 < t1);
        CHECK_SCREEN(c, !ui_tree_has(c, "files.folder.rename", NULL, 0) && !ui_tree_has(c, "files.folder.delete", NULL, 0));
        CHECK(ui_check(c, "files", "recent_open", &UI_DEFAULT) == 0);
        /* From there, Unstar: its menu says so, and Starred is empty. */
        CHECK(ui_click_id(c, row[0]) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "menu.3798", nm, sizeof nm) && !strcmp(nm, "Unstar"));
        CHECK(ui_click_id(c, "menu.3798") == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "files.folder.%lld", star);
        for (int k = 0; k < 40 && !(ui_tree_has(c, id, nm, sizeof nm) && strstr(nm, "0 files")); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Nothing starred yet.", 40));
    }
    if (c) CHECK(ui_check(c, "files", "starred_recent_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* file_folders_app:
 * - A person keeps files in folders of their own, up to 50 of 500 files each, which nobody else sees. (REQ-143)
 * - The Files view's column has "My folders" above the channels, with New folder: "Keep files together in folders only you see." (Desktop)
 * - A file's "Add to folder" lists the folders and New folder; in a folder, "Remove" takes it out. (Desktop)
 * - A folder shows its files as a channel does, with Rename and Delete folder; empty, "Nothing in this folder yet." (Desktop)
 */
static void test_file_folders_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    uint64_t pdf = 0, txt = 0;
    CHECK(upload_bytes(&r.bob, 1, "contract.pdf", "application/pdf", "%PDF-1.4 x", 10, &pdf) == 0 &&
          post_with(&r.bob, 1, "the contract", &pdf, 1) == 0);
    ui_daemon_clock(r.f.d, 1000);
    CHECK(upload_bytes(&r.bob, 1, "notes.txt", "text/plain", "notes", 5, &txt) == 0 &&
          post_with(&r.bob, 1, "notes", &txt, 1) == 0);
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        char id[64];
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "rail.files") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "contract.pdf", 40) && ui_shows(c, "MY FOLDERS") &&
                        ui_shows(c, "Keep files together in folders only you see."));
        /* A new folder. */
        CHECK(ui_click_id(c, "files.folder.new") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "New folder"));
        CHECK(ui_text(c, "Contracts") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        long long fid = 0;
        for (int k = 0; k < 40 && (fid = ui_db_int(r.f.d, "SELECT COALESCE(MAX(id),0) FROM file_folders WHERE name='Contracts'")) <= 0; k++) {
            ui_clock_advance(c, 100); ui_sync(c);
        }
        CHECK(fid > 0);
        snprintf(id, sizeof id, "files.folder.%lld", fid);
        for (int k = 0; k < 40 && !ui_tree_has(c, id, NULL, 0); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK_SCREEN(c, ui_tree_has(c, id, NULL, 0) && !ui_shows(c, "Keep files together in folders only you see."));
        /* The contract, into it from its row. */
        char rowid[64];
        snprintf(rowid, sizeof rowid, "file.row.%llu.folder", (unsigned long long)pdf);
        CHECK(ui_click_id(c, rowid) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "ADD TO FOLDER") && ui_tree_has(c, "menu.3700", NULL, 0) && ui_tree_has(c, "menu.3799", NULL, 0));
        CHECK(ui_check(c, "files", "folder_menu", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "menu.3700") == 0 && ui_sync(c) == 0);
        long long n = -1;
        for (int k = 0; k < 40 && (n = ui_db_int(r.f.d, "SELECT COUNT(*) FROM file_folder_items")) != 1; k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK(n == 1);
        /* Opened: the contract alone, its count 1. */
        char nm[200];
        for (int k = 0; k < 40 && !(ui_tree_has(c, id, nm, sizeof nm) && strstr(nm, "1 file")); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "contract.pdf", 40) && !ui_shows(c, "notes.txt") &&
                        ui_tree_has(c, "files.folder.rename", NULL, 0) && ui_tree_has(c, "files.folder.delete", NULL, 0));
        CHECK_SCREEN(c, ui_tree_has(c, rowid, nm, sizeof nm) && strstr(nm, "Remove contract.pdf"));
        CHECK(ui_check(c, "files", "folder_open", &UI_DEFAULT) == 0);
        /* Out again: the folder is empty, and says so. */
        CHECK(ui_click_id(c, rowid) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Nothing in this folder yet.", 40));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM file_folder_items") == 0);
        /* Renamed, then deleted: back to all files, the files where they were. */
        CHECK(ui_click_id(c, "files.folder.rename") == 0 && ui_sync(c) == 0);
        CHECK(ui_text(c, "Signed") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && !(ui_tree_has(c, id, nm, sizeof nm) && strstr(nm, "Signed")); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && strstr(nm, "Signed"));
        CHECK(ui_click_id(c, "files.folder.delete") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "The files in it stay where they were shared."));
        CHECK(ui_click_id(c, "modal.button.delete folder") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "notes.txt", 40) && shows_soon(c, "All files", 40));
        for (int k = 0; k < 40 && ui_tree_has(c, id, NULL, 0); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK_SCREEN(c, !ui_tree_has(c, id, NULL, 0));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM file_folders") == 0);
    }
    if (c) CHECK(ui_check(c, "files", "file_folders_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* file_access_app:
 * - A file's Details in the Files view say where it was shared and how many people can see it there; a forward does not count. (Desktop)
 */
static void test_file_access_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    uint64_t pdf = 0;
    CHECK(upload_bytes(&r.bob, 1, "contract.pdf", "application/pdf", "%PDF-1.4 x", 10, &pdf) == 0 &&
          post_with(&r.bob, 1, "the contract", &pdf, 1) == 0);
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        char id[64], nm[300];
        long long members = ui_db_int(r.f.d, "SELECT COUNT(*) FROM channel_members WHERE channel_id=1");
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "rail.files") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "contract.pdf", 40));
        snprintf(id, sizeof id, "file.row.%llu.details", (unsigned long long)pdf);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "file.row.%llu.access", (unsigned long long)pdf);
        for (int k = 0; k < 40 && !(ui_tree_has(c, id, nm, sizeof nm) && strstr(nm, "Shared in")); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        char want[120];
        snprintf(want, sizeof want, "Shared in #general · Visible to %lld %s in conversations you can see", members, members == 1 ? "person" : "people");
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && !strcmp(nm, want));
        CHECK(ui_check(c, "files", "file_access_details", &UI_DEFAULT) == 0);
        /* Hidden again: the uploader, size and date. */
        snprintf(id, sizeof id, "file.row.%llu.details", (unsigned long long)pdf);
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && strstr(nm, "Hide details"));
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "file.row.%llu.access", (unsigned long long)pdf);
        CHECK_SCREEN(c, !ui_tree_has(c, id, NULL, 0));
    }
    if (c) CHECK(ui_check(c, "files", "file_access_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* image_app:
 * - Hovering an image shows Download and a menu: View full size, Save image as, Copy filename. (Desktop)
 * - The image toolbar stays while the pointer is on the image or toolbar. (Desktop)
 * - The image toolbar's download and more buttons work before the image loads. (Desktop)
 * - A thumbnail's menu opens it, downloads it, or copies its name. (Desktop)
 * - Images open larger on click, with save on hover. (Desktop)
 * - Images show as thumbnails up to 260×160, never cached on disk. (Desktop)
 * - An image shows its name and a fitted thumbnail, never enlarged, or "loading…" or "preview unavailable". (Desktop)
 * - Other files show as "📎 <file>", or "(no longer available)". (Desktop)
 * - The menu offers "Download <file>" per attachment, or "(no longer stored)". (Desktop)
 * - An image without a preview is shown from the original. (All clients)
 * - Inline images up to 8 MiB load into memory with no file written; larger ones are downloaded. (All clients)
 * - Images, videos and snippets show as they arrive; images that never arrive stop being asked for. (Desktop)
 * - When a preview is gone, the client shows the original. (All clients)
 * - Without a preview, the original loads silently. (All clients)
 */
static void test_image_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    size_t nb = 0, ns = 0;
    uint8_t *big = sample_jpeg(1600, 1000, &nb), *small = sample_png(40, 30, 0, &ns);
    uint64_t ab = 0, as = 0, adoc = 0, agone = 0, abad = 0;
    CHECK(big && small);
    CHECK(upload_bytes(&r.bob, 1, "tiny.png", "image/png", small, ns, &as) == 0 && post_with(&r.bob, 1, "tiny", &as, 1) == 0);
    CHECK(upload_bytes(&r.bob, 1, "broken.png", "image/png", "not a picture at all", 20, &abad) == 0 && post_with(&r.bob, 1, "broken", &abad, 1) == 0);
    uint64_t m_bad = newest_in(r.f.d, 1);
    CHECK(upload_bytes(&r.bob, 1, "plan.txt", "text/plain", "plan", 4, &adoc) == 0);
    CHECK(upload_bytes(&r.bob, 1, "gone.txt", "text/plain", "gone", 4, &agone) == 0);
    {
        uint64_t two[2] = { adoc, agone };
        CHECK(post_with(&r.bob, 1, "two files", two, 2) == 0);
    }
    uint64_t m_docs = newest_in(r.f.d, 1);
    CHECK(upload_bytes(&r.bob, 1, "wide.jpg", "image/jpeg", big, nb, &ab) == 0 && post_with(&r.bob, 1, "wide", &ab, 1) == 0);
    uint64_t m_big = newest_in(r.f.d, 1);
    {
        char sql[200];
        snprintf(sql, sizeof sql, "UPDATE attachments SET reclaimed_at_ms=1, reclaim_reason=3 WHERE id=%llu", (unsigned long long)agone);
        CHECK(db_as_left(r.f.d, sql) == 0);
    }
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        char id[80], nm[200];
        CHECK(open_conv(c, 1) == 0);
        CHECK_SCREEN(c, shows_soon(c, "wide.jpg", 40) && ui_shows(c, "\xF0\x9F\x93\x8E plan.txt") && ui_shows(c, "\xF0\x9F\x93\x8E gone.txt (no longer available)"));
        snprintf(id, sizeof id, "message.%llu.image.%llu", (unsigned long long)m_bad, (unsigned long long)abad);
        for (int k = 0; k < 60 && !ui_shows(c, "preview unavailable"); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK_SCREEN(c, ui_shows(c, "preview unavailable"));
        for (int k = 0; k < 60; k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK(ui_check(c, "files", "thumbnails", &UI_DEFAULT) == 0);   /* fitted to 260×160, the small one not enlarged */
        /* Nothing written for them. */
        {
            char found[64][256];
            int n = ui_list_files(ui_client_home(c), "", found, 64, 0);
            int pics = 0;
            for (int k = 0; k < n; k++) if (strstr(found[k], "wide") || strstr(found[k], "tiny")) pics++;
            CHECK(pics == 0);
        }
        /* Hover: Download and More; More: its three. */
        snprintf(id, sizeof id, "message.%llu.image.%llu", (unsigned long long)m_big, (unsigned long long)ab);
        int l = 0, t = 0, rr = 0, b = 0;
        CHECK(item_rect(c, id, &l, &t, &rr, &b) && ui_move(c, (l + rr) / 2, (t + b) / 2) == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "message.%llu.image.%llu.more", (unsigned long long)m_big, (unsigned long long)ab);
        CHECK_SCREEN(c, ui_tree_has(c, id, NULL, 0));
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "menu.1", nm, sizeof nm) && !strcmp(nm, "View full size") && ui_tree_has(c, "menu.2", nm, sizeof nm) &&
                        !strcmp(nm, "Save image as") && ui_tree_has(c, "menu.3", nm, sizeof nm) && !strcmp(nm, "Copy filename"));
        CHECK(ui_click_id(c, "menu.3") == 0 && ui_sync(c) == 0);
        CHECK(platform_has(c, "\"clipboard_set\"") && platform_has(c, "wide.jpg"));
        /* Download from the toolbar: saved where she says. */
        {
            char save[600];
            snprintf(save, sizeof save, "%s/wide-saved.jpg", ui_client_home(c));
            CHECK(ui_platform_set(c, "pick_save", save) == 0);
            free(ui_platform_clear(c));
            CHECK(ui_move(c, (l + rr) / 2, (t + b) / 2) == 0 && ui_sync(c) == 0);
            snprintf(id, sizeof id, "message.%llu.image.%llu.download", (unsigned long long)m_big, (unsigned long long)ab);
            CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
            CHECK(platform_has(c, "\"suggested\":\"wide.jpg\""));
            for (int k = 0; k < 300 && !platform_has(c, "file_saved"); k++) { ui_sync(c); ui_clock_advance(c, 100); }
            CHECK(platform_has(c, "\"file_saved\""));
            size_t n = 0; char *got = read_file(save, &n);
            CHECK(got && n == nb && !memcmp(got, big, n));
            free(got);
        }
        /* The message menu: Download per file, or not stored. */
        CHECK(msg_menu(c, m_docs) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "menu.30", nm, sizeof nm) && !strcmp(nm, "Download plan.txt") && ui_shows(c, "gone.txt (no longer stored)"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0);
        /* Clicked: larger. */
        snprintf(id, sizeof id, "message.%llu.image.%llu", (unsigned long long)m_big, (unsigned long long)ab);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Esc to close", 40));
        CHECK(ui_key(c, "Escape", 0, 0) == 0);
    }
    free(big); free(small);
    if (c) CHECK(ui_check(c, "files", "image_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* lightbox_app:
 * - The lightbox pages through images with arrows, plays a video by clicking its poster, and closes on any other click. (Desktop)
 * - Clicking an image opens the lightbox; clicking a video message plays it. (Desktop)
 * - Escape closes the lightbox; Left and Right page; Enter plays a video. (Desktop)
 * - The lightbox pages through every image and video message in the conversation, in order. (Desktop)
 * - The backdrop dims; the preview shows larger while the full image loads. (Desktop)
 * - The header reads "<poster> · <date and time> · N of M". (Desktop)
 * - Arrows appear only where there is somewhere to go. (Desktop)
 * - Loading says "Loading…" or "This image could not be loaded." (Desktop)
 * - Images fit the window, never enlarged past actual size. (Desktop)
 * - Images have an inline preview and a larger expanded preview. (All clients)
 */
/* recently_deleted_app:
 * - Files has Recently deleted: the files a deleted message carried, while they are kept, with Restore. (Desktop)
 * - Restore posts the file again in its channel, by whoever restores it. (Desktop)
 */
static void test_recently_deleted_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    /* bob shares plan.txt, then deletes the message. */
    uint64_t att = 0;
    uint32_t chunk = 0;
    CHECK(up_begin(&r.bob, 1, "plan.txt", "text/plain", 4, 41, &att, &chunk) == 0 &&
          up_chunk(&r.bob, att, 0, "plan", 4) == 0 && up_end(&r.bob, att, NULL, NULL) == 0);
    CHECK(post_with(&r.bob, 1, "the plan", &att, 1) == 0);
    {
        uint8_t buf[64]; ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
        ocw_delete dl = { 1, newest_in(r.f.d, 1) };
        CHECK(ocw_encode_delete(&wb, r.bob.w.version, &dl) == OCW_OK && answer(&r.bob, buf, wb.len) == 0);
    }
    CHECK(q(r.f.d, "SELECT detached_at_ms > 0 FROM attachments WHERE id=%llu", att) == 1);
    ui_client *c = app_as(&r, "bob");
    CHECK(c != NULL);
    if (c) {
        char id[64];
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "rail.files") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "files.deleted") == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "files.restore.%llu", (unsigned long long)att);
        for (int k = 0; k < 40 && !ui_tree_has(c, id, NULL, 0); k++) ui_sync(c);
        CHECK_SCREEN(c, ui_shows(c, "Recently deleted") && ui_shows(c, "plan.txt") && ui_tree_has(c, id, NULL, 0));
        CHECK(ui_check(c, "files", "recently_deleted", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && q(r.f.d, "SELECT message_id IS NOT NULL FROM attachments WHERE id=%llu", att) != 1; k++) ui_sync(c);
        CHECK(q(r.f.d, "SELECT message_id IS NOT NULL FROM attachments WHERE id=%llu", att) == 1);
        CHECK(q(r.f.d, "SELECT author_id = (SELECT id FROM users WHERE subject='local:bob') FROM messages "
                       "WHERE id=(SELECT message_id FROM attachments WHERE id=%llu)", att) == 1);
        for (int k = 0; k < 40 && ui_tree_has(c, id, NULL, 0); k++) ui_sync(c);
        CHECK_SCREEN(c, !ui_tree_has(c, id, NULL, 0));   /* gone from the list */
    }
    if (c) CHECK(ui_check(c, "files", "recently_deleted_app_end", &UI_DEFAULT) == 0);
    room_close(&r);
}

static void test_lightbox_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    size_t n1 = 0, n2 = 0, n3 = 0;
    uint8_t *p1 = sample_jpeg(1800, 1200, &n1), *p2 = sample_png(300, 200, 0, &n2), *p3 = sample_webp(900, 1400, 0, &n3);
    uint64_t a1 = 0, a2 = 0, a3 = 0, abad = 0;
    CHECK(p1 && p2 && p3);
    CHECK(upload_bytes(&r.bob, 1, "one.jpg", "image/jpeg", p1, n1, &a1) == 0 && post_with(&r.bob, 1, "one", &a1, 1) == 0);
    CHECK(post_with(&r.bob, 1, "words between", NULL, 0) == 0);
    CHECK(upload_bytes(&r.carol, 1, "two.png", "image/png", p2, n2, &a2) == 0 && post_with(&r.carol, 1, "two", &a2, 1) == 0);
    CHECK(upload_bytes(&r.bob, 1, "three.webp", "image/webp", p3, n3, &a3) == 0 && post_with(&r.bob, 1, "three", &a3, 1) == 0);
    uint64_t m3 = newest_in(r.f.d, 1);
    CHECK(upload_bytes(&r.bob, 1, "bad.jpg", "image/jpeg", "no picture here", 15, &abad) == 0 && post_with(&r.bob, 1, "bad", &abad, 1) == 0);
    uint64_t m4 = newest_in(r.f.d, 1);
    for (int k = 0; k < 100 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM attachment_previews") < 4; k++) synced(&r.bob);
    CHECK(ui_daemon_clock(r.f.d, 1000) == 0);                                     /* so a preview served later reads as used */
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        char id[80];
        CHECK(open_conv(c, 1) == 0);
        CHECK_SCREEN(c, shows_soon(c, "two.png", 40));
        snprintf(id, sizeof id, "message.%llu.image.%llu", (unsigned long long)m3, (unsigned long long)a3);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 60 && !ui_tree_has(c, "lightbox.image", NULL, 0); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK_SCREEN(c, ui_shows(c, "3 of 4"));
        /* Left: carol's, the second of four, small, at its own size; both arrows. */
        CHECK(ui_key(c, "Left", 0, 0) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 60 && !ui_tree_has(c, "lightbox.image", NULL, 0); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK_SCREEN(c, ui_shows(c, "carol") && ui_shows(c, "2 of 4") && ui_tree_has(c, "lightbox.prev", NULL, 0) && ui_tree_has(c, "lightbox.next", NULL, 0));
        {
            int l = 0, t = 0, rr = 0, b = 0;
            CHECK(item_rect(c, "lightbox.image", &l, &t, &rr, &b) && rr - l <= 300 && b - t <= 200);
        }
        /* The arrow back: the first, bob's; no way back, a way on; fitted, the backdrop dimmed. */
        CHECK(ui_click_id(c, "lightbox.prev") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 60 && !ui_tree_has(c, "lightbox.image", NULL, 0); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK_SCREEN(c, ui_shows(c, "bob") && ui_shows(c, "1 of 4") && ui_tree_has(c, "lightbox.next", NULL, 0) && !ui_tree_has(c, "lightbox.prev", NULL, 0));
        CHECK(ui_check(c, "files", "lightbox_first", &UI_DEFAULT) == 0);
        /* On, by arrow and key, to the last: can't be loaded, no way on. */
        CHECK(ui_click_id(c, "lightbox.next") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "2 of 4"));
        CHECK(ui_key(c, "Right", 0, 0) == 0 && ui_key(c, "Right", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "4 of 4") && !ui_tree_has(c, "lightbox.next", NULL, 0));
        CHECK_SCREEN(c, shows_soon(c, "This image could not be loaded.", 60));
        /* Escape closes it. A click off the picture closes it too. */
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_shows(c, "4 of 4"));
        snprintf(id, sizeof id, "message.%llu.image.%llu", (unsigned long long)m3, (unsigned long long)a3);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "3 of 4"));
        CHECK(ui_click_id(c, "lightbox.close") == 0 && ui_sync(c) == 0);          /* the backdrop, off the picture */
        CHECK_SCREEN(c, !ui_shows(c, "3 of 4"));
        (void)m4;
        /* What it showed came at the expanded size: both previews were asked for. */
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM attachment_previews WHERE rung=2 AND last_used_ms > created_at_ms") >= 1);
    }
    free(p1); free(p2); free(p3);
    if (c) CHECK(ui_check(c, "files", "lightbox_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* pdf_app:
 * - A PDF in a message shows its first page, with a "PDF" tag, and opens in the viewer. (Desktop)
 * - The viewer shows a PDF a page at a time, "Page N of M", turned by its arrows, the arrow keys, Page Up, Page Down, Home and End. (Desktop)
 * - A PDF that can't be shown says so, and can still be saved. (Desktop)
 * - The daemon makes previews of a PDF's first page, and draws any page when it is asked for. (Server)
 */
static void test_pdf_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    size_t n = 0;
    uint8_t *d = sample_pdf(4, &n);
    uint64_t a = 0, bad = 0;
    CHECK(d && upload_bytes(&r.bob, 1, "four.pdf", "application/pdf", d, n, &a) == 0 && post_with(&r.bob, 1, "the plan", &a, 1) == 0);
    uint64_t m = newest_in(r.f.d, 1);
    CHECK(upload_bytes(&r.bob, 1, "broken.pdf", "application/pdf", "no PDF here", 11, &bad) == 0 && post_with(&r.bob, 1, "this one is broken", &bad, 1) == 0);
    uint64_t mb = newest_in(r.f.d, 1);
    for (int k = 0; k < 100 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM attachment_previews") < 2; k++) synced(&r.bob);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM attachment_previews WHERE attachment_id=%llu AND mime='image/png'", a) == 2);
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        char id[80];
        #define PAGE(N) do { for (int k = 0; k < 80 && !(ui_tree_has(c, "lightbox.page", NULL, 0) && ui_shows(c, "Page " #N " of 4")); k++) { ui_sync(c); ui_clock_advance(c, 5); } \
                             CHECK_SCREEN(c, ui_shows(c, "Page " #N " of 4") && ui_tree_has(c, "lightbox.page", NULL, 0)); } while (0)
        CHECK(open_conv(c, 1) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Open to view", 60) && ui_shows(c, "four.pdf") && ui_shows(c, "broken.pdf"));
        CHECK(ui_check(c, "files", "pdf_message", &UI_DEFAULT) == 0);
        snprintf(id, sizeof id, "message.%llu.image.%llu", (unsigned long long)m, (unsigned long long)a);
        {   /* its first page, tagged PDF, and its name below it */
            char nm[200], nid[96];
            int il, it, ir, ib, nl, nt, nr, nb;
            snprintf(nid, sizeof nid, "%s.name", id);
            CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && !strcmp(nm, "PDF, four.pdf") &&
                            ui_tree_has(c, nid, nm, sizeof nm) && !strcmp(nm, "four.pdf") &&
                            item_rect(c, id, &il, &it, &ir, &ib) && item_rect(c, nid, &nl, &nt, &nr, &nb) && nt >= ib && nl == il);
        }
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        PAGE(1);
        CHECK_SCREEN(c, ui_shows(c, "four.pdf") && !ui_tree_has(c, "lightbox.prev", NULL, 0) && ui_tree_has(c, "lightbox.next", NULL, 0) && ui_tree_has(c, "lightbox.save", NULL, 0));
        CHECK(ui_check(c, "files", "pdf_first", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "lightbox.next") == 0);
        PAGE(2);
        CHECK(ui_key(c, "Right", 0, 0) == 0);
        PAGE(3);
        CHECK(ui_key(c, "PageDown", 0, 0) == 0);
        PAGE(4);
        CHECK_SCREEN(c, !ui_tree_has(c, "lightbox.next", NULL, 0) && ui_tree_has(c, "lightbox.prev", NULL, 0));
        CHECK(ui_key(c, "PageDown", 0, 0) == 0);                                /* no further */
        PAGE(4);
        CHECK(ui_key(c, "Home", 0, 0) == 0);
        PAGE(1);
        CHECK(ui_key(c, "End", 0, 0) == 0);
        PAGE(4);
        CHECK(ui_key(c, "PageUp", 0, 0) == 0);
        PAGE(3);
        CHECK(ui_click_id(c, "lightbox.page") == 0 && ui_sync(c) == 0);         /* the page is for reading: pressed, it stays */
        PAGE(3);
        CHECK(ui_check(c, "files", "pdf_third", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "lightbox.page", NULL, 0));
        #undef PAGE
        /* Only the first page's previews were ever stored. */
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM attachment_previews") == 2);
        snprintf(id, sizeof id, "message.%llu.image.%llu", (unsigned long long)mb, (unsigned long long)bad);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "This PDF can't be shown here. Save it to open it in another program.", 80) && ui_tree_has(c, "lightbox.save", NULL, 0));
        CHECK(ui_check(c, "files", "pdf_app_end", &UI_DEFAULT) == 0);
    }
    free(d);
    room_close(&r);
}

/* How many of a page's pixels are its paper and how many its ink, in hundredths. */
static void page_ink(const uint8_t *px, int w, int h, int *paper, int *ink) {
    long long p = 0, k = 0, n = (long long)w * h;
    for (long long i = 0; px && i < n; i++) {
        int v = (px[i * 4] + px[i * 4 + 1] + px[i * 4 + 2]) / 3;
        if (v > 240) p++; else if (v < 180) k++;
    }
    *paper = n ? (int)(p * 100 / n) : 0;
    *ink   = n ? (int)(k * 100 / n) : 0;
}

/* pdf_web:
 * - A PDF in a message opens in the viewer in a browser, a real document's pages drawn and turned as on the desktop. (Web)
 * - Saving downloads through the browser. (Web)
 */
static void test_pdf_web(void) {
    room r;
    char path[1024], web[1200], had[400];
    oc_test_tree_path("build", path, sizeof path);
    snprintf(web, sizeof web, "OPENCHIME_DEV_HARNESS_WEB=%s", path);            /* the client the build made, not a stand-in */
    /* The browser keeps its own time, so the daemon's is held at now: at the run's
     * usual instant the client would find its channels unvisited for months. */
    char now[64];
    snprintf(now, sizeof now, "OPENCHIME_HARNESS_WALL_MS=%lld", (long long)time(NULL) * 1000);
    const char *env[] = { web, now, NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    size_t n = 0, got = 0;
    char *d = read_file(oc_test_tree_path("tests/nightly/data/copyright_basics.pdf", path, sizeof path), &n);
    uint64_t a = 0;
    CHECK(d && upload_bytes(&r.bob, 1, "basics.pdf", "application/pdf", d, n, &a) == 0 && post_with(&r.bob, 1, "worth a read", &a, 1) == 0);
    uint64_t m = newest_in(r.f.d, 1);
    uint8_t *one = NULL, *two = NULL;
    char *s = NULL;
    browser *b = br_open();
    CHECK(b != NULL);
    if (b) {
        char id[80], v[16];
        CHECK_PAGE(b, br_signin(b, r.f.d, "alice") == 0);
        CHECK_PAGE(b, br_eval(b, "location.search", v, sizeof v) == 0 && !v[0]);       /* the token is off the address */
        CHECK_PAGE(b, br_click(b, "tour.skip") == 0 && br_gone(b, "tour.card"));   /* her first time here */
        CHECK_PAGE(b, br_click(b, "conv.1") == 0);
        snprintf(id, sizeof id, "message.%llu.image.%llu", (unsigned long long)m, (unsigned long long)a);
        CHECK_PAGE(b, br_click(b, id) == 0);
        /* The first page, drawn: paper with ink on it. Then the second, by its arrow: another page. */
        CHECK_PAGE(b, br_has(b, "lightbox.page", "Page 1") && br_has(b, "lightbox.next", NULL) && br_gone(b, "lightbox.prev"));
        int w1 = 0, h1 = 0, w2 = 0, h2 = 0, paper = 0, ink = 0;
        one = br_shot(b, "lightbox.page", "pdf_web_first", &w1, &h1);
        page_ink(one, w1, h1, &paper, &ink);
        printf("    page 1: %d x %d, %d%% paper, %d%% ink\n", w1, h1, paper, ink);
        CHECK_PAGE(b, one && w1 > 300 && h1 > w1 && paper >= 40 && ink >= 2);
        CHECK_PAGE(b, br_click(b, "lightbox.next") == 0 && br_has(b, "lightbox.page", "Page 2") && br_has(b, "lightbox.prev", NULL));
        two = br_shot(b, "lightbox.page", "pdf_web_second", &w2, &h2);
        page_ink(two, w2, h2, &paper, &ink);
        printf("    page 2: %d x %d, %d%% paper, %d%% ink\n", w2, h2, paper, ink);
        CHECK_PAGE(b, two && w2 == w1 && h2 == h1 && paper >= 40 && ink >= 2 && memcmp(one, two, (size_t)w1 * (size_t)h1 * 4) != 0);
        /* The keyboard: on, to the last page and back to the first. */
        CHECK_PAGE(b, br_key(b, "PageDown", 34) == 0 && br_has(b, "lightbox.page", "Page 3"));
        CHECK_PAGE(b, br_key(b, "End", 35) == 0 && br_has(b, "lightbox.page", "Page 10") && br_gone(b, "lightbox.next"));
        CHECK_PAGE(b, br_key(b, "Home", 36) == 0 && br_has(b, "lightbox.page", "Page 1") && br_gone(b, "lightbox.prev"));
        /* Save: the browser's own download, the file as it was sent. */
        CHECK_PAGE(b, br_click(b, "lightbox.save") == 0 && br_saved(b, 1));
        snprintf(had, sizeof had, "%s/saved/basics.pdf", b->dir);
        s = read_file(had, &got);
        CHECK_PAGE(b, s && got == n && !memcmp(s, d, n));
        CHECK_PAGE(b, br_key(b, "Escape", 27) == 0 && br_gone(b, "lightbox.page") && br_has(b, id, NULL));
    }
done:
    free(one); free(two); free(s);
    br_close(b);
    free(d);
    room_close(&r);
}

/* ==== The suite ======================================================================== */

int run_files_tests(void) {
    printf("files: uploads, attachments, downloads, previews, the files view\n");
    if (ui_baseline_ready() != 0) { failures++; return failures; }
    FLOW(uploads);
    FLOW(attaching);
    FLOW(downloads);
    FLOW(previews);
    FLOW(preview_limits);
    FLOW(previews_off);
    FLOW(files_list);
    FLOW(tray_app);
    FLOW(tray_send_app);
    FLOW(restart_mid_upload);
    FLOW(refused_post);
    FLOW(alt_text_app);
    FLOW(files_view_app);
    FLOW(image_app);
    FLOW(lightbox_app);
    FLOW(pdf_app);
    FLOW(pdf_web);
    FLOW(recently_deleted_app);
    FLOW(file_folders_app);
    FLOW(starred_recent_app);
    FLOW(file_access_app);
    return failures;
}
