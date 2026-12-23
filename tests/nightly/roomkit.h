/* The flows' people (tests/nightly): four seeded accounts signed in on the wire,
 * the steps they take there, and the app signed in as one of them, shared by
 * the suites that work on conversations (docs/details/TESTING.md §2.2c). */
#ifndef OC_NIGHTLY_ROOMKIT_H
#define OC_NIGHTLY_ROOMKIT_H

#include "check.h"
#include "driver.h"
#include "flowkit.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ocw/protocol.h"
#include <sqlite3.h>

/* ==== Steps on the wire ============================================================== */

/* CHECK that `expr` (a step's answer: 0, or an ERROR's code) is `want`, saying what it was when not. */
#define CHECK_RC(expr, want)                                                     \
    do {                                                                         \
        int rc_ = (expr);                                                        \
        if (rc_ != (int)(want)) printf("    answered %d, not %d\n", rc_, (int)(want)); \
        CHECK(rc_ == (int)(want));                                               \
    } while (0)

/* What the message box holds (the composer's, or New message's), said when a check on it fails. */
#define CHECK_BOX(c, expr)                                                                      \
    do {                                                                                        \
        int ok_box_ = (expr);                                                                   \
        if (!ok_box_) { char *t_ = ui_tree(c); const char *k_ = t_ ? strstr(t_, "\"composer\":") : NULL; \
                        printf("    the box: %.200s\n", k_ ? k_ + 11 : "?"); free(t_); }          \
        CHECK(ok_box_);                                                                         \
    } while (0)

/* A person's own connection, signed in. */
typedef struct { ui_wire w; uint64_t id; } person;

static inline int person_in(person *p, ui_daemon *d, const char *user) {
    char pw[64], sql[160];
    snprintf(pw, sizeof pw, "pw-%s-harness", user);
    snprintf(sql, sizeof sql, "SELECT id FROM users WHERE subject='local:%s'", user);
    if (ui_wire_signin(&p->w, d, user, pw, NULL, NULL, 0) != 0) return -1;
    p->id = (uint64_t)ui_db_int(d, sql);
    return 0;
}

/* `buf` sent on `p` and read to its answer: a frame of `want` (for channel
 * `ch`, when `ch`; decoded into `info` when it is a CHANNEL_INFO) -> 0, or an
 * ERROR -> its code. -1 when neither came. */
static inline int synced(person *p);
static inline int ask(person *p, const uint8_t *buf, size_t len, uint16_t want, uint64_t ch, ocw_channel_info *info) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    synced(p);                                          /* what was waiting is read: the answer is this request's */
    if (ui_wire_send(&p->w, buf, len) != 0) return -1;
    for (int i = 0; i < 400; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_ERROR) {
            ocw_error e;
            return ocw_decode_error(&r, &e) == OCW_OK ? (int)e.code : -1;
        }
        if (t != want) continue;
        if (want == OCW_MSG_CHANNEL_INFO) {
            ocw_channel_info ci;
            if (ocw_decode_channel_info(&r, &ci) != OCW_OK) continue;
            if (ch && ci.channel_id != ch) continue;
            if (info) *info = ci;
        }
        return 0;
    }
    return -1;
}

/* Then a SYNC, so anything it set off is done (a CHANNEL_INFO that answers
 * nothing in particular -- leaving twice -- is not waited for). */
static inline int synced(person *p) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf r;
    return ui_wire_sync(&p->w, 0, fr, sizeof fr, &h, &r) >= 0 ? 0 : -1;
}

static inline int ch_create(person *p, const char *name, int pub, ocw_channel_info *info) {
    uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_channel c = { ocw_slice_str(name), (uint8_t)pub, {0}, {0} };
    if (ocw_encode_create_channel(&w, p->w.version, &c) != OCW_OK) return -1;
    return ask(p, buf, w.len, OCW_MSG_CHANNEL_INFO, 0, info);
}

/* JOIN or LEAVE. */
static inline int ch_ref(person *p, uint16_t type, uint64_t ch, ocw_channel_info *info) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_channel_ref r = { ch };
    if ((type == OCW_MSG_JOIN_CHANNEL ? ocw_encode_join_channel(&w, p->w.version, &r)
                                      : ocw_encode_leave_channel(&w, p->w.version, &r)) != OCW_OK) return -1;
    return ask(p, buf, w.len, OCW_MSG_CHANNEL_INFO, ch, info);
}

/* INVITE, REMOVE, ADD_MANAGER or REMOVE_MANAGER of `user`. */
static inline int ch_member(person *p, uint16_t type, uint64_t ch, uint64_t user, ocw_channel_info *info) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_channel_member_op m = { ch, user };
    ocw_result rc = type == OCW_MSG_INVITE_TO_CHANNEL      ? ocw_encode_invite_to_channel(&w, p->w.version, &m)
                  : type == OCW_MSG_REMOVE_FROM_CHANNEL    ? ocw_encode_remove_from_channel(&w, p->w.version, &m)
                  : type == OCW_MSG_CHANNEL_ADD_MANAGER    ? ocw_encode_channel_add_manager(&w, p->w.version, &m)
                                                           : ocw_encode_channel_remove_manager(&w, p->w.version, &m);
    if (rc != OCW_OK) return -1;
    return ask(p, buf, w.len, OCW_MSG_CHANNEL_INFO, ch, info);
}

/* UPDATE_CHANNEL `op` with `value`; a description is answered with CHANNEL_DESCRIPTION. */
static inline int ch_update(person *p, uint64_t ch, uint8_t op, const char *value, ocw_channel_info *info) {
    static uint8_t buf[4096]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_update_channel u = { ch, op, ocw_slice_str(value ? value : "") };
    if (ocw_encode_update_channel(&w, p->w.version, &u) != OCW_OK) return -1;
    return ask(p, buf, w.len, op == OCW_CHUP_DESCRIPTION ? OCW_MSG_CHANNEL_DESCRIPTION : OCW_MSG_CHANNEL_INFO, ch, info);
}

/* CHANNEL_ADD_GROUP or CHANNEL_REMOVE_GROUP, answered by the channel's groups. */
static inline int ch_group(person *p, uint16_t type, uint64_t ch, uint64_t group) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_channel_group_op g = { ch, group };
    if (ocw_encode_channel_group_op(&w, p->w.version, type, &g) != OCW_OK) return -1;
    return ask(p, buf, w.len, OCW_MSG_CHANNEL_GROUPS, 0, NULL);
}

/* A group @handle holding `users` (an admin's connection): its id, or 0. */
static inline uint64_t group_new(person *p, ui_daemon *d, const char *handle, const uint64_t *users, int n) {
    uint8_t buf[2048]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_group g = { ocw_slice_str(handle), ocw_slice_str(handle), ocw_slice_str("") };
    if (ocw_encode_create_group(&w, p->w.version, &g) != OCW_OK || ask(p, buf, w.len, OCW_MSG_GROUP_INFO, 0, NULL) != 0) return 0;
    char sql[200];
    snprintf(sql, sizeof sql, "SELECT id FROM user_groups WHERE handle='%s'", handle);
    uint64_t id = (uint64_t)ui_db_int(d, sql);
    if (!id || !n) return id;
    ocw_group_members_op m;
    memset(&m, 0, sizeof m);
    m.group_id = id;
    m.count = (uint16_t)n;
    for (int i = 0; i < n; i++) m.user_ids[i] = users[i];
    ocw_wbuf_init(&w, buf, sizeof buf);
    if (ocw_encode_group_members_op(&w, p->w.version, OCW_MSG_GROUP_ADD_MEMBERS, &m) != OCW_OK ||
        ask(p, buf, w.len, OCW_MSG_GROUP_INFO, 0, NULL) != 0) return 0;
    return id;
}

/* A channel's members as LIST_MEMBERS answers: into `e` (up to `cap`), and
 * those in only through a group into `via`. The count, or -1 (or the ERROR's code, negated). */
static inline int members_of(person *p, uint64_t ch, ocw_member_entry *e, int cap, uint64_t *via, int *n_via) {
    static uint8_t buf[64], fr[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_list_members lm = { ch };
    if (n_via) *n_via = 0;
    if (ocw_encode_list_members(&w, p->w.version, &lm) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    int n = 0, done = 0;
    for (int i = 0; i < 2000; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_ERROR) { ocw_error er; return ocw_decode_error(&r, &er) == OCW_OK ? -(int)er.code : -1; }
        if (t == OCW_MSG_MEMBER_ENTRY) {
            ocw_member_entry me;
            if (ocw_decode_member_entry(&r, &me) == OCW_OK && me.channel_id == ch && n < cap) e[n++] = me;
        } else if (t == OCW_MSG_MEMBERS) {
            done = 1;
            if (!via) return n;
            /* CHANNEL_VIA_GROUP follows, if any: read up to a SYNC's answer. */
            static uint64_t token = 1ull << 46;
            uint8_t sb[64]; ocw_wbuf sw; ocw_wbuf_init(&sw, sb, sizeof sb);
            ocw_sync sy = { ++token };
            if (ocw_encode_sync(&sw, p->w.version, &sy) != OCW_OK || ui_wire_write(&p->w, sb, sw.len) != 0) return n;
            for (int k = 0; k < 400; k++) {
                int m = ui_wire_frame(&p->w, fr, sizeof fr);
                if (m < 0 || ocw_parse_frame(fr, (size_t)m, &h, &r) != OCW_OK) return n;
                if (h.msg_type == OCW_MSG_SYNC_DONE) { ocw_sync dn; if (ocw_decode_sync(&r, &dn) == OCW_OK && dn.token == sy.token) return n; continue; }
                ocw_channel_via_group vg;
                static uint64_t ids[OCW_MAX_MEMBER_LIST];
                if (h.msg_type == OCW_MSG_CHANNEL_VIA_GROUP && ocw_decode_channel_via_group(&r, &vg, ids, OCW_MAX_MEMBER_LIST) == OCW_OK && vg.channel_id == ch)
                    for (int q = 0; q < vg.count && *n_via < 64; q++) via[(*n_via)++] = ids[q];
            }
            return n;
        } else if (t == OCW_MSG_CHANNEL_VIA_GROUP && via && n_via) {
            ocw_channel_via_group vg;
            static uint64_t ids[OCW_MAX_MEMBER_LIST];
            if (ocw_decode_channel_via_group(&r, &vg, ids, OCW_MAX_MEMBER_LIST) == OCW_OK && vg.channel_id == ch)
                for (int k = 0; k < vg.count && *n_via < 64; k++) via[(*n_via)++] = ids[k];
        }
    }
    return done ? n : -1;
}

/* The CHANNEL_LIST, into `e` (up to `cap`): its count, or -1. */
static inline int channel_list(person *p, ocw_channel_list_entry *e, int cap) {
    static uint8_t buf[64], fr[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    if (ocw_encode_list_channels(&w, p->w.version) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    ocw_header h; ocw_rbuf r;
    if (ui_wire_until(&p->w, OCW_MSG_CHANNEL_LIST, fr, sizeof fr, &h, &r) != OCW_MSG_CHANNEL_LIST) return -1;
    uint16_t n = 0;
    return ocw_decode_channel_list(&r, e, (uint16_t)cap, &n) == OCW_OK ? n : -1;
}

/* The entry for `ch` in `p`'s channel list, into `out`; 1 when listed. */
static inline int listed(person *p, uint64_t ch, ocw_channel_list_entry *out) {
    static ocw_channel_list_entry e[512];
    int n = channel_list(p, e, 512);
    for (int i = 0; i < n; i++) if (e[i].channel_id == ch) { if (out) *out = e[i]; return 1; }
    return 0;
}

/* A channel's description as GET_CHANNEL_DESCRIPTION answers: 0, or the ERROR's code. */
static inline int description_of(person *p, uint64_t ch, char *out, size_t cap) {
    static uint8_t buf[64], fr[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_get_channel_description g = { ch };
    if (ocw_encode_get_channel_description(&w, p->w.version, &g) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    for (int i = 0; i < 400; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_ERROR) { ocw_error er; return ocw_decode_error(&r, &er) == OCW_OK ? (int)er.code : -1; }
        if (t == OCW_MSG_CHANNEL_DESCRIPTION) {
            ocw_channel_description cd;
            if (ocw_decode_channel_description(&r, &cd) != OCW_OK || cd.channel_id != ch) continue;
            snprintf(out, cap, "%.*s", (int)cd.description.len, (const char *)cd.description.ptr);
            return 0;
        }
    }
    return -1;
}

/* Whether `p` was sent a CHANNEL_INFO for `ch` since it last read, as the
 * fan-out sends it: read up to a SYNC's answer (the last one into `info`). */
static inline int told(person *p, uint64_t ch, ocw_channel_info *info) {
    static uint64_t token = 1ull << 44;
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    uint8_t buf[64]; ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
    ocw_sync sy = { ++token };
    if (ocw_encode_sync(&wb, p->w.version, &sy) != OCW_OK || ui_wire_write(&p->w, buf, wb.len) != 0) return 0;
    int seen = 0;
    for (;;) {
        ocw_header h; ocw_rbuf r;
        int n = ui_wire_frame(&p->w, fr, sizeof fr);
        if (n < 0 || ocw_parse_frame(fr, (size_t)n, &h, &r) != OCW_OK) return seen;
        if (h.msg_type == OCW_MSG_SYNC_DONE) {
            ocw_sync dn;
            if (ocw_decode_sync(&r, &dn) == OCW_OK && dn.token == sy.token) return seen;
            continue;
        }
        ocw_channel_info ci;
        if (h.msg_type == OCW_MSG_CHANNEL_INFO && ocw_decode_channel_info(&r, &ci) == OCW_OK && ci.channel_id == ch) {
            if (info) *info = ci;
            seen = 1;
        }
    }
}

/* A message `body` (exactly, or holding it when `like`) in channel `ch`, or anywhere when 0. */
static inline long long said(ui_daemon *d, uint64_t ch, const char *body) {
    char sql[700];
    if (ch) snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM messages WHERE channel_id=%llu AND CAST(body AS TEXT) LIKE '%%%s%%'", (unsigned long long)ch, body);
    else snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT) LIKE '%%%s%%'", body);
    return ui_db_int(d, sql);
}

static inline uint64_t user_id(ui_daemon *d, const char *user) {
    char sql[160];
    snprintf(sql, sizeof sql, "SELECT id FROM users WHERE subject='local:%s'", user);
    return (uint64_t)ui_db_int(d, sql);
}

/* `sql` run on the daemon's database while it is stopped, as an older daemon
 * left it: 0 or -1. The daemon is started again. */
static inline int db_as_left(ui_daemon *d, const char *sql) {
    char path[600];
    snprintf(path, sizeof path, "%s/openchime.db", ui_daemon_data(d));
    ui_daemon_end(d);
    sqlite3 *db = NULL;
    char *err = NULL;
    int ok = sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK &&
             sqlite3_exec(db, sql, NULL, NULL, &err) == SQLITE_OK;
    if (err) { fprintf(stderr, "db_as_left: %s\n", err); sqlite3_free(err); }    /* why a step's own SQL failed */
    sqlite3_close(db);
    return ok && ui_daemon_restart(d, NULL) == 0 ? 0 : -1;
}

/* `text` posted in `ch` by `p`: 0 once acknowledged, or the ERROR's code. */
static inline int chan_post(person *p, uint64_t ch, const char *text) {
    static unsigned tag;
    static uint8_t buf[OCW_MAX_FRAME_SIZE];   /* a message up to the body cap */
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s; memset(&s, 0, sizeof s);
    s.channel_id = ch; tag++;
    s.idem[0] = (uint8_t)tag; s.idem[1] = (uint8_t)(tag >> 8); s.idem[2] = 0xc7;
    s.body = ocw_slice_str(text);
    if (ocw_encode_send(&w, p->w.version, &s) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    for (int i = 0; i < 400; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_SEND_ACK) return 0;
        if (t == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(&r, &e) == OCW_OK ? (int)e.code : -1; }
    }
    return -1;
}

/* The flow's four, signed in on the wire. */
typedef struct { flow f; person alice, bob, carol, dave; } room;

static inline int room_open(room *r, const char *const *env) {
    memset(r, 0, sizeof *r);
    /* Many steps a second from one connection: the send rate's cap is the
     * messages suite's to test, not a wall these flows stop at. */
    static const char *all[16];
    int k = 0;
    int own_rate = 0;
    for (int i = 0; env && env[i]; i++) if (!strncmp(env[i], "OPENCHIME_DEV_SEND_RATE=", 24)) own_rate = 1;
    if (!own_rate) all[k++] = "OPENCHIME_DEV_SEND_RATE=0";     /* unless the flow tests the cap */
    for (int i = 0; env && env[i] && k < 15; i++) all[k++] = env[i];
    all[k] = NULL;
    if (flow_start(&r->f, all) != 0) return -1;
    return person_in(&r->alice, r->f.d, "alice") == 0 && person_in(&r->bob, r->f.d, "bob") == 0 &&
           person_in(&r->carol, r->f.d, "carol") == 0 && person_in(&r->dave, r->f.d, "dave") == 0 ? 0 : -1;
}

static inline void room_close(room *r) {
    ui_wire_close(&r->alice.w); ui_wire_close(&r->bob.w); ui_wire_close(&r->carol.w); ui_wire_close(&r->dave.w);
    flow_end(&r->f);
}

/* `buf` sent, then a SYNC: the code of an ERROR that came before its answer, or 0. */
static inline int quiet(person *p, const uint8_t *buf, size_t len) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf r;
    if (ui_wire_send(&p->w, buf, len) != 0) return -1;
    if (ui_wire_sync(&p->w, OCW_MSG_ERROR, fr, sizeof fr, &h, &r) <= 0) return 0;
    ocw_error e;
    return ocw_decode_error(&r, &e) == OCW_OK ? (int)e.code : -1;
}

static inline int leave_quietly(person *p, uint64_t ch) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_channel_ref r = { ch };
    return ocw_encode_leave_channel(&w, p->w.version, &r) == OCW_OK ? quiet(p, buf, w.len) : -1;
}

static inline int member_op_quietly(person *p, uint16_t type, uint64_t ch, uint64_t user) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_channel_member_op m = { ch, user };
    ocw_result rc = type == OCW_MSG_CHANNEL_ADD_MANAGER ? ocw_encode_channel_add_manager(&w, p->w.version, &m)
                                                        : ocw_encode_channel_remove_manager(&w, p->w.version, &m);
    return rc == OCW_OK ? quiet(p, buf, w.len) : -1;
}

/* Whether `info` names `user` a manager. */
static inline int manages(const ocw_channel_info *info, uint64_t user) {
    for (int i = 0; i < info->n_managers; i++) if (info->managers[i] == user) return 1;
    return 0;
}

/* A daemon with the four and `extra` more members, user01..userNN. */
static inline int crowd_start(flow *f, int extra, const char *const *env) {
    static char users[32768];
    int o = snprintf(users, sizeof users, "%s", UI_USERS);
    for (int i = 1; i <= extra && o + 64 < (int)sizeof users; i++)
        o += snprintf(users + o, sizeof users - (size_t)o, ",user%02d:pw-user%02d-harness:member", i, i);
    memset(f, 0, sizeof *f);
    f->now = UI_T0;
    f->d = ui_daemon_start_env(users, UI_T0, env);
    return f->d ? 0 : -1;
}

/* A reply to `parent` in `ch`, also to the channel when `also`: 0, or the ERROR's code. */
static inline int chan_reply(person *p, uint64_t ch, uint64_t parent, int also, const char *text) {
    static unsigned tag;
    uint8_t buf[4096]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send_reply r; memset(&r, 0, sizeof r);
    r.channel_id = ch; r.parent_id = parent; r.also_channel = (uint8_t)also; tag++;
    r.idem[0] = (uint8_t)tag; r.idem[1] = 0x5e; r.body = ocw_slice_str(text);
    if (ocw_encode_send_reply(&w, p->w.version, &r) != OCW_OK) return -1;
    return quiet(p, buf, w.len);
}

/* The newest message in `ch`, by id. */
static inline uint64_t newest_in(ui_daemon *d, uint64_t ch) {
    char sql[160];
    snprintf(sql, sizeof sql, "SELECT MAX(id) FROM messages WHERE channel_id=%llu", (unsigned long long)ch);
    return (uint64_t)ui_db_int(d, sql);
}

/* The workspace's people as LIST_USERS answers, into `e`: the count, or -1. */
static inline int people_of(person *p, ocw_user_list_entry *e, int cap) {
    static uint8_t buf[64], fr[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    synced(p);
    if (ocw_encode_list_users(&w, p->w.version) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    ocw_header h; ocw_rbuf r;
    if (ui_wire_until(&p->w, OCW_MSG_USER_LIST, fr, sizeof fr, &h, &r) != OCW_MSG_USER_LIST) return -1;
    uint16_t n = 0;
    return ocw_decode_user_list(&r, e, (uint16_t)cap, &n) == OCW_OK ? n : -1;
}

/* A named client signed in as `user`, on #general. */
static inline ui_client *app_as(room *r, const char *user) {
    ui_client *c = named_client(&r->f, r->f.now);
    char pw[64];
    snprintf(pw, sizeof pw, "pw-%s-harness", user);
    if (!c || card_signin(c, r->f.d, user, pw) != 0) return NULL;
    return c;
}

/* `c` on channel `ch`, its answers in. */
static inline int open_conv(ui_client *c, uint64_t ch) {
    char id[48];
    snprintf(id, sizeof id, "conv.%llu", (unsigned long long)ch);
    /* The DMs view lists only DMs: a channel is reached from Home. */
    if (!ui_tree_has(c, id, NULL, 0) && ui_tree_has(c, "dms.compose", NULL, 0)) ui_click_id(c, "rail.home");
    for (int i = 0; i < 40 && !ui_tree_has(c, id, NULL, 0); i++) { ui_sync(c); ui_clock_advance(c, 0); }
    return ui_click_id(c, id) == 0 && ui_sync(c) == 0 && ui_sync(c) == 0 ? 0 : -1;
}

/* `c`'s right-click menu on conversation `ch`. */
static inline int conv_menu(ui_client *c, uint64_t ch) {
    char cmd[160];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"conv.%llu\",\"button\":\"right\"}", (unsigned long long)ch);
    return ui_cmd(c, cmd, NULL, 0);
}

/* What the dialog's first field holds, typed fresh. */
static inline int field_type(ui_client *c, const char *text) {
    for (int i = 0; i < 80; i++) ui_key(c, "Backspace", 0, 0);
    return ui_text(c, text);
}

/* A tree item's rectangle by id: 1 when found. */
static inline int item_rect(ui_client *c, const char *id, int *l, int *t, int *rr, int *b) {
    char *tr = ui_tree(c), key[96];
    snprintf(key, sizeof key, "\"id\":\"%s\"", id);
    const char *p = tr ? strstr(tr, key) : NULL;
    int ok = 0;
    if (p) {
        const char *e = strchr(p, '}');
        const char *pl = strstr(p, "\"l\":"), *pt = strstr(p, "\"t\":"), *pr = strstr(p, "\"r\":"), *pb = strstr(p, "\"b\":");
        if (pl && pt && pr && pb && pb < e) { *l = atoi(pl + 4); *t = atoi(pt + 4); *rr = atoi(pr + 4); *b = atoi(pb + 4); ok = 1; }
    }
    free(tr);
    return ok;
}

/* ==== The app: messages ================================================================ */

/* What the app last put on the clipboard, into `out` ("" when nothing). */
static inline const char *copied(ui_client *c, char *out, size_t cap) {
    out[0] = 0;
    char *pl = ui_platform(c);
    const char *k = "\"what\":\"clipboard_set\",\"text\":\"", *p = pl, *last = NULL;
    while (p && (p = strstr(p, k))) { last = p + strlen(k); p = last; }
    if (last) {
        size_t o = 0;
        for (const char *q2 = last; *q2 && *q2 != '"' && o + 1 < cap; q2++) {
            if (*q2 == '\\' && q2[1] == 'u' && q2[2] && q2[3] && q2[4] && q2[5]) {   /* \u00XX: a control character */
                char hx[5] = { q2[2], q2[3], q2[4], q2[5], 0 };
                out[o++] = (char)strtol(hx, NULL, 16);
                q2 += 5;
                continue;
            }
            if (*q2 == '\\' && q2[1] == 't') { out[o++] = '\t'; q2++; continue; }
            if (*q2 == '\\' && q2[1] == 'n') { out[o++] = '\n'; q2++; continue; }
            if (*q2 == '\\' && q2[1]) q2++;
            out[o++] = *q2;
        }
        out[o] = 0;
    }
    free(pl);
    return out;
}

/* The name a message's row is read by, into `out`. */
static inline const char *msg_name(ui_client *c, uint64_t mid, char *out, size_t cap) {
    char id[48];
    snprintf(id, sizeof id, "message.%llu", (unsigned long long)mid);
    if (!ui_tree_has(c, id, out, cap)) out[0] = 0;
    return out;
}

/* Whether message `mid` is on `c`'s transcript (or its thread pane). */
static inline int on_screen(ui_client *c, uint64_t mid) {
    char id[48];
    snprintf(id, sizeof id, "message.%llu", (unsigned long long)mid);
    if (ui_tree_has(c, id, NULL, 0)) return 1;
    snprintf(id, sizeof id, "reply.%llu", (unsigned long long)mid);
    return ui_tree_has(c, id, NULL, 0);
}

/* Up to `tries` real waits, `c`'s clock stepped, until message `mid` is on its screen. */
static inline int lands_soon(ui_client *c, uint64_t mid, int tries) {
    for (int i = 0; i < tries; i++) {
        if (on_screen(c, mid)) return 1;
        ui_sync(c);
        ui_clock_advance(c, 0);
    }
    return on_screen(c, mid);
}

/* Right-click on message `mid` in `c`. */
static inline int msg_menu(ui_client *c, uint64_t mid) {
    char cmd[128];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"message.%llu\",\"button\":\"right\"}", (unsigned long long)mid);
    return ui_cmd(c, cmd, NULL, 0) == 0 && ui_sync(c) == 0 ? 0 : -1;
}

/* The names of New message's matches, comma-joined, into `out`. */
static inline const char *matches(ui_client *c, char *out, size_t cap) {
    size_t at = 0;
    out[0] = 0;
    for (int i = 0; i < 16; i++) {
        char id[32], nm[64];
        snprintf(id, sizeof id, "newmsg.match.%d", i);
        if (!ui_tree_has(c, id, nm, sizeof nm)) break;
        at += (size_t)snprintf(out + at, cap - at, "%s%s", at ? "," : "", nm);
    }
    return out;
}

/* Type `who` in To: and pick the match of that name; with `sync`, each step's
 * answers in (a SYNC goes to the daemon: not while it is stopped). */
static inline int pick_as(ui_client *c, const char *who, int sync) {
    if (ui_click_id(c, "newmsg.to") != 0 || ui_text(c, who) != 0 || (sync && ui_sync(c) != 0)) return -1;
    for (int i = 0; i < 16; i++) {
        char id[32], nm[64];
        snprintf(id, sizeof id, "newmsg.match.%d", i);
        if (!ui_tree_has(c, id, nm, sizeof nm)) break;
        if (!strcmp(nm, who)) return ui_click_id(c, id) == 0 && (!sync || ui_sync(c) == 0) ? 0 : -1;
    }
    return -1;
}

static inline int pick(ui_client *c, const char *who) { return pick_as(c, who, 1); }

/* A file of `n` bytes uploaded by `p` into `ch` as `name` (`mime`): its
 * attachment id into `att`; 0, or -1. */
static inline int upload_as(person *p, uint64_t ch, const char *name, const char *mime, const void *data, size_t n, uint64_t *att) {
    static uint8_t buf[OCW_MAX_FRAME_SIZE], fr[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_upload_begin ub; memset(&ub, 0, sizeof ub);
    ub.channel_id = ch; ub.filename = ocw_slice_str(name); ub.mime = ocw_slice_str(mime); ub.total_size = (uint64_t)n;
    { static unsigned up; up++; ub.idem[0] = (uint8_t)up; ub.idem[1] = (uint8_t)(up >> 8); ub.idem[2] = 0x75; }
    synced(p);
    if (ocw_encode_upload_begin(&w, p->w.version, &ub) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    ocw_header h; ocw_rbuf r;
    if (ui_wire_until(&p->w, OCW_MSG_UPLOAD_READY, fr, sizeof fr, &h, &r) != OCW_MSG_UPLOAD_READY) return -1;
    ocw_upload_ready rd;
    if (ocw_decode_upload_ready(&r, &rd) != OCW_OK) return -1;
    size_t off = 0;
    for (uint32_t seq = 0; off < n; seq++) {
        size_t k = n - off < rd.chunk_size ? n - off : rd.chunk_size;
        ocw_upload_chunk ck = { rd.attachment_id, seq, { (const uint8_t *)data + off, k } };
        ocw_wbuf_init(&w, buf, sizeof buf);
        if (ocw_encode_upload_chunk(&w, p->w.version, &ck) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
        off += k;
    }
    ocw_upload_end ue = { rd.attachment_id };
    ocw_wbuf_init(&w, buf, sizeof buf);
    if (ocw_encode_upload_end(&w, p->w.version, &ue) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    if (ui_wire_until(&p->w, OCW_MSG_UPLOAD_OK, fr, sizeof fr, &h, &r) != OCW_MSG_UPLOAD_OK) return -1;
    if (att) *att = rd.attachment_id;
    return 0;
}

/* Attachment `att` downloaded by `p`: its bytes into `out` (up to `cap`), how
 * many into `n`; 0, the ERROR's code, or -1. */
static inline int download_as(person *p, uint64_t att, uint8_t *out, size_t cap, size_t *n) {
    static uint8_t buf[64], fr[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_download_begin db = { att };
    *n = 0;
    synced(p);
    if (ocw_encode_download_begin(&w, p->w.version, &db) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    for (int i = 0; i < 100000; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(&r, &e) == OCW_OK ? (int)e.code : -1; }
        if (t == OCW_MSG_DOWNLOAD_END) return 0;
        if (t == OCW_MSG_DOWNLOAD_CHUNK) {
            ocw_download_chunk c;
            if (ocw_decode_download_chunk(&r, &c) != OCW_OK || c.attachment_id != att) continue;
            size_t k = c.data.len;
            if (*n + k > cap) k = cap - *n;
            if (out && k) memcpy(out + *n, c.data.ptr, k);
            *n += c.data.len;
        }
    }
    return -1;
}

/* OPEN_DM with `user`: 0 with the conversation in `info`, or the ERROR's code. */
static inline int dm_with(person *p, uint64_t user, ocw_channel_info *info) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_open_dm od = { user };
    if (ocw_encode_open_dm(&w, p->w.version, &od) != OCW_OK) return -1;
    return ask(p, buf, w.len, OCW_MSG_CHANNEL_INFO, 0, info);
}
/* OPEN_GROUP_DM with `n` people: as dm_with. */
static inline int group_with(person *p, const uint64_t *ids, int n, ocw_channel_info *info) {
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_open_group_dm g;
    memset(&g, 0, sizeof g);
    g.count = (uint16_t)n;
    for (int i = 0; i < n; i++) g.user_ids[i] = ids[i];
    if (ocw_encode_open_group_dm(&w, p->w.version, &g) != OCW_OK) return -1;
    return ask(p, buf, w.len, OCW_MSG_CHANNEL_INFO, 0, info);
}
/* The room's four signed in again, after the daemon restarted. */
static inline int room_back(room *r) {
    ui_wire_close(&r->alice.w); ui_wire_close(&r->bob.w); ui_wire_close(&r->carol.w); ui_wire_close(&r->dave.w);
    return person_in(&r->alice, r->f.d, "alice") == 0 && person_in(&r->bob, r->f.d, "bob") == 0 &&
           person_in(&r->carol, r->f.d, "carol") == 0 && person_in(&r->dave, r->f.d, "dave") == 0 ? 0 : -1;
}

/* The text a tree item's name holds, or "" (into `out`). */
static inline const char *item_name(ui_client *c, const char *id, char *out, size_t cap) {
    char *t = ui_tree(c), key[96];
    out[0] = 0;
    snprintf(key, sizeof key, "\"id\":\"%s\",\"name\":\"", id);
    const char *p = t ? strstr(t, key) : NULL;
    if (p) {
        p += strlen(key);
        const char *e = strchr(p, '"');
        if (e) snprintf(out, cap, "%.*s", (int)(e - p), p);
    }
    free(t);
    return out;
}
/* New message to `who`, picked from the To: field's matches. */
static inline int newmsg_to(ui_client *c, const char *who) {
    if (ui_click_id(c, "rail.dms") != 0 || ui_click_id(c, "dms.compose") != 0 || ui_sync(c) != 0) return -1;
    if (ui_text(c, who) != 0 || ui_sync(c) != 0) return -1;
    char nm[64];
    for (int i = 0; i < 8; i++) {
        char id[32];
        snprintf(id, sizeof id, "newmsg.match.%d", i);
        if (!strcmp(item_name(c, id, nm, sizeof nm), who)) return ui_click_id(c, id) == 0 && ui_sync(c) == 0 ? 0 : -1;
    }
    return -1;
}

/* The Threads view as LIST_THREADS answers it (`filter` 0 all, 1 unread), into
 * `rows`: how many, or -1. Previews are copied into `pv` (64 bytes each). */
static inline int threads_of(person *p, uint8_t filter, ocw_thread_summary *rows, char (*pv)[64], int cap) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_list_threads lt = { filter };
    synced(p);
    if (ocw_encode_list_threads(&w, p->w.version, &lt) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    int n = 0;
    for (int i = 0; i < 2000; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_THREADS) return n;
        if (t == OCW_MSG_THREAD_SUMMARY) {
            ocw_thread_summary s;
            if (ocw_decode_thread_summary(&r, &s) != OCW_OK) return -1;
            if (n < cap) {
                rows[n] = s;
                if (pv) snprintf(pv[n], 64, "%.*s", (int)s.preview.len, (const char *)s.preview.ptr);
                rows[n].preview = ocw_slice_str("");
            }
            n++;
        }
    }
    return -1;
}

/* Whether `root` is in `p`'s Threads view; its row into `out`. */
static inline int listed_thread(person *p, uint64_t root, ocw_thread_summary *out) {
    static ocw_thread_summary rows[OCW_MAX_THREADS];
    int n = threads_of(p, OCW_THREADF_ALL, rows, NULL, OCW_MAX_THREADS);
    for (int i = 0; i < n && i < (int)OCW_MAX_THREADS; i++)
        if (rows[i].root_id == root) { if (out) *out = rows[i]; return 1; }
    return 0;
}

#endif
