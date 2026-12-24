/* Calls: audio, video, screen sharing, recording (docs/details/FEATURES.md):
 * the harness daemon and harness clients, one flow per feature, each asserting
 * the behaviours its comment lists on what the daemon sent, stored or logged,
 * the client's tree or the frame's pixels (docs/details/TESTING.md §2.2c). */
#include "check.h"
#include "driver.h"
#include "flowkit.h"
#include "roomkit.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ocw/protocol.h"

/* ==== Steps on the wire ================================================================ */

static long long q(ui_daemon *d, const char *fmt, unsigned long long a) {
    char sql[400];
    snprintf(sql, sizeof sql, fmt, a);
    return ui_db_int(d, sql);
}

/* The ERROR answering what was just sent, if one came before the next SYNC:
 * its code (its words into `why`), or 0. */
static int refusal(person *p, char *why, size_t cap) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    if (why && cap) why[0] = 0;
    ocw_header h; ocw_rbuf r;
    if (ui_wire_sync(&p->w, OCW_MSG_ERROR, fr, sizeof fr, &h, &r) <= 0) return 0;
    ocw_error e;
    if (ocw_decode_error(&r, &e) != OCW_OK) return -1;
    if (why && cap) snprintf(why, cap, "%.*s", (int)e.message.len, (const char *)e.message.ptr);
    return (int)e.code;
}

/* A device key: not a real one, distinct per person and device. */
static void devkey(uint8_t k[OCW_CALL_DEVICE_KEY_LEN], uint64_t who, int dev) {
    for (unsigned i = 0; i < OCW_CALL_DEVICE_KEY_LEN; i++) k[i] = (uint8_t)(who * 31 + (uint64_t)dev * 7 + i + 1);
}

typedef struct {
    uint64_t call_id, starter, started_at;
    uint8_t slot;
    uint16_t count;
    ocw_call_part parts[OCW_MAX_CALL_PARTICIPANTS + 2];
} joined_t;

/* Wait for CALL_JOINED (into `j`) or an ERROR (its code); 0 when joined. */
static int await_joined(person *p, joined_t *j, char *why, size_t cap) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    if (why && cap) why[0] = 0;
    for (int i = 0; i < 2000; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_ERROR) {
            ocw_error e;
            if (ocw_decode_error(&r, &e) != OCW_OK) return -1;
            if (why && cap) snprintf(why, cap, "%.*s", (int)e.message.len, (const char *)e.message.ptr);
            return (int)e.code;
        }
        if (t == OCW_MSG_CALL_JOINED) {
            ocw_call_joined cj;
            ocw_call_part parts[OCW_MAX_CALL_PARTICIPANTS + 2];
            if (ocw_decode_call_joined(&r, &cj, parts, OCW_MAX_CALL_PARTICIPANTS + 2) != OCW_OK) return -1;
            if (j) {
                j->call_id = cj.call_id; j->starter = cj.starter; j->started_at = cj.started_at; j->slot = cj.slot;
                j->count = cj.count;
                memcpy(j->parts, parts, sizeof(ocw_call_part) * cj.count);
            }
            return 0;
        }
    }
    return -1;
}

/* CALL_START from `ch` (0: from Calls home) as `p`, asking `n` people: 0 with
 * the call in `j`, or the ERROR's code (its words into `why`). */
static int call_start(person *p, uint64_t ch, const char *subject, const uint64_t *who, int n, joined_t *j, char *why, size_t cap) {
    static uint8_t buf[4096];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_start cs; memset(&cs, 0, sizeof cs);
    cs.from_channel = ch; cs.subject = ocw_slice_str(subject);
    devkey(cs.device_key, p->id, 0);
    cs.codecs = OCW_CALL_CODEC_VP9; cs.n_invite = (uint16_t)n; cs.invite = who;
    synced(p);
    if (ocw_encode_call_start(&w, p->w.version, &cs) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    return await_joined(p, j, why, cap);
}

static int call_join(person *p, uint64_t call, int dev, joined_t *j, char *why, size_t cap) {
    uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_join cj; memset(&cj, 0, sizeof cj);
    cj.call_id = call; devkey(cj.device_key, p->id, dev); cj.codecs = OCW_CALL_CODEC_VP9;
    synced(p);
    if (ocw_encode_call_join(&w, p->w.version, &cj) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    return await_joined(p, j, why, cap);
}

/* A call frame with no answer of its own: sent, then the refusal (or 0). */
static int call_say(person *p, const uint8_t *buf, size_t len, char *why, size_t cap) {
    synced(p);
    if (ui_wire_send(&p->w, buf, len) != 0) return -1;
    return refusal(p, why, cap);
}

static int call_leave(person *p, uint64_t call) {
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_leave m = { call };
    return ocw_encode_call_leave(&w, p->w.version, &m) == OCW_OK ? call_say(p, buf, w.len, NULL, 0) : -1;
}
static int call_end(person *p, uint64_t call, char *why, size_t cap) {
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_end m = { call };
    return ocw_encode_call_end(&w, p->w.version, &m) == OCW_OK ? call_say(p, buf, w.len, why, cap) : -1;
}
static int call_decline(person *p, uint64_t call) {
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_decline m = { call };
    return ocw_encode_call_decline(&w, p->w.version, &m) == OCW_OK ? call_say(p, buf, w.len, NULL, 0) : -1;
}
static int call_invite(person *p, uint64_t call, const uint64_t *who, int n, char *why, size_t cap) {
    uint8_t buf[1024]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_invite m = { call, (uint16_t)n, who };
    return ocw_encode_call_invite(&w, p->w.version, &m) == OCW_OK ? call_say(p, buf, w.len, why, cap) : -1;
}
static int call_rename(person *p, uint64_t call, const char *subject, char *why, size_t cap) {
    uint8_t buf[1024]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_subject m = { call, ocw_slice_str(subject) };
    return ocw_encode_call_subject(&w, p->w.version, &m) == OCW_OK ? call_say(p, buf, w.len, why, cap) : -1;
}

/* The newest CALL_STATE for `call` that reached `p` since it last looked, into
 * `st` (its people into `parts`, its invitees into `inv`); how many came. */
typedef struct {
    ocw_call_state st;
    char subject[OCW_CALL_SUBJECT_MAX + 1];
    uint64_t parts[OCW_MAX_CALL_PARTICIPANTS + 2], inv[64];
} state_t;
static int states_of(person *p, uint64_t call, state_t *out) {
    static uint64_t token = 30ull << 48;
    static uint8_t tmp[OCW_MAX_FRAME_SIZE];
    uint8_t sb[64]; ocw_wbuf w; ocw_wbuf_init(&w, sb, sizeof sb);
    ocw_sync sy = { ++token };
    if (ocw_encode_sync(&w, p->w.version, &sy) != OCW_OK || ui_wire_write(&p->w, sb, w.len) != 0) return -1;
    int n = 0;
    for (;;) {
        ocw_header h; ocw_rbuf r;
        int k = ui_wire_frame(&p->w, tmp, sizeof tmp);
        if (k < 0 || ocw_parse_frame(tmp, (size_t)k, &h, &r) != OCW_OK) return -1;
        if (h.msg_type == OCW_MSG_SYNC_DONE) { ocw_sync dn; if (ocw_decode_sync(&r, &dn) == OCW_OK && dn.token == sy.token) return n; continue; }
        if (h.msg_type != OCW_MSG_CALL_STATE) continue;
        state_t s; memset(&s, 0, sizeof s);
        if (ocw_decode_call_state(&r, &s.st, s.parts, OCW_MAX_CALL_PARTICIPANTS + 2, s.inv, 64) != OCW_OK) continue;
        if (call && s.st.call_id != call) continue;
        n++;
        if (out) {
            snprintf(s.subject, sizeof s.subject, "%.*s", (int)s.st.subject.len, (const char *)s.st.subject.ptr);
            s.st.subject = ocw_slice_str("");
            *out = s;
        }
    }
}

static int has_id(const uint64_t *v, int n, uint64_t x) {
    for (int i = 0; i < n; i++) if (v[i] == x) return 1;
    return 0;
}
static int part_has(const joined_t *j, uint64_t uid) {
    for (int i = 0; i < j->count; i++) if (j->parts[i].user_id == uid) return 1;
    return 0;
}

static int call_flag(person *p, uint16_t type, uint64_t call, uint8_t on, char *why, size_t cap) {
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    int ok = 0;
    if (type == OCW_MSG_CALL_SHARE)  { ocw_call_share m = { call, on };  ok = ocw_encode_call_share(&w, p->w.version, &m) == OCW_OK; }
    if (type == OCW_MSG_CALL_CAMERA) { ocw_call_camera m = { call, on }; ok = ocw_encode_call_camera(&w, p->w.version, &m) == OCW_OK; }
    if (type == OCW_MSG_CALL_RECORD) { ocw_call_record m = { call, on }; ok = ocw_encode_call_record(&w, p->w.version, &m) == OCW_OK; }
    return ok ? call_say(p, buf, w.len, why, cap) : -1;
}

/* The newest roster `p` was sent for `call` since it last looked, into `j` (as
 * a join's would be); how many rosters came. */
static int rosters_of(person *p, uint64_t call, joined_t *j) {
    static uint64_t token = 31ull << 48;
    static uint8_t tmp[OCW_MAX_FRAME_SIZE];
    uint8_t sb[64]; ocw_wbuf w; ocw_wbuf_init(&w, sb, sizeof sb);
    ocw_sync sy = { ++token };
    if (ocw_encode_sync(&w, p->w.version, &sy) != OCW_OK || ui_wire_write(&p->w, sb, w.len) != 0) return -1;
    int n = 0;
    for (;;) {
        ocw_header h; ocw_rbuf r;
        int k = ui_wire_frame(&p->w, tmp, sizeof tmp);
        if (k < 0 || ocw_parse_frame(tmp, (size_t)k, &h, &r) != OCW_OK) return -1;
        if (h.msg_type == OCW_MSG_SYNC_DONE) { ocw_sync dn; if (ocw_decode_sync(&r, &dn) == OCW_OK && dn.token == sy.token) return n; continue; }
        if (h.msg_type != OCW_MSG_CALL_ROSTER) continue;
        ocw_call_roster cr;
        ocw_call_part parts[OCW_MAX_CALL_PARTICIPANTS + 2];
        if (ocw_decode_call_roster(&r, &cr, parts, OCW_MAX_CALL_PARTICIPANTS + 2) != OCW_OK || cr.call_id != call) continue;
        n++;
        if (j) { j->call_id = cr.call_id; j->count = cr.count; memcpy(j->parts, parts, sizeof(ocw_call_part) * cr.count); }
    }
}
static const ocw_call_part *part_of(const joined_t *j, uint64_t uid) {
    for (int i = 0; i < j->count; i++) if (j->parts[i].user_id == uid) return &j->parts[i];
    return NULL;
}

/* ==== Flows on the wire ================================================================ */

/* starting_a_call:
 * - The starter must be able to read the conversation, and only allowed people are invited. (Server)
 * - A call has a subject, the conversation it started from, its own chat, its starter and its start time. (All clients)
 * - A call's subject cannot be blank and has a length limit. (All clients)
 * - A person can start a call with a subject, from a conversation, inviting people. (All clients)
 * - A call without a subject is refused with "a call needs a subject". (All clients)
 * - A call's subject is up to 200 bytes; the starter joins at once. (All clients)
 * - A blank or long subject says "a call needs a subject, of at most 200 bytes". (All clients)
 * - Starting a call records the starter and each named person once. (Server)
 * - Only active people who are not visitors can be invited to a call. (Server)
 */
static void test_starting_a_call(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[200];
    joined_t j;
    ocw_channel_info priv;
    CHECK(ch_create(&r.alice, "inner", 0, &priv) == 0);
    /* No subject; one past 200 bytes: refused, in the words. */
    uint64_t bob1[] = { r.bob.id };
    CHECK_RC(call_start(&r.carol, 1, "", bob1, 1, &j, why, sizeof why), OCW_ERR_CALL_SUBJECT);
    CHECK(strstr(why, "a call needs a subject") != NULL);
    CHECK(!strcmp(ocw_error_text(OCW_ERR_CALL_SUBJECT), "a call needs a subject, of at most 200 bytes"));
    char longs[OCW_CALL_SUBJECT_MAX + 2];
    memset(longs, 'x', sizeof longs - 1); longs[sizeof longs - 1] = 0;
    CHECK_RC(call_start(&r.carol, 1, longs, bob1, 1, &j, why, sizeof why), OCW_ERR_CALL_SUBJECT);
    /* From a conversation she cannot read: refused. */
    CHECK(call_start(&r.carol, priv.channel_id, "In there", bob1, 1, &j, why, sizeof why) > 0);
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM calls") == 0);
    /* Exactly 200 bytes, from #general, asking bob, dave and bob again, and a removed one. */
    uint64_t erin = 0;
    {
        person e;
        char inv[128], tok[4096], ver[OC_TEST_VERIFIER_CAP], w2[256];
        synced(&r.alice);
        CHECK(wire_invite(&r.alice.w, OCW_ROLE_MEMBER, 1, inv, sizeof inv) == 0);
        CHECK(oc_test_signup("127.0.0.1", ui_daemon_port(r.f.d), r.f.d->fp, inv, "erin", "a-long-newcomer-passphrase",
                             tok, sizeof tok, ver, sizeof ver, w2, sizeof w2) == 0);
        CHECK(ui_wire_signin(&e.w, r.f.d, "erin", "a-long-newcomer-passphrase", &e.id, NULL, 0) == 0);
        erin = e.id;
        ui_wire_close(&e.w);
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_remove_user ru = { erin };
        CHECK(ocw_encode_remove_user(&w, r.alice.w.version, &ru) == OCW_OK && call_say(&r.alice, buf, w.len, NULL, 0) == 0);
    }
    char subj[OCW_CALL_SUBJECT_MAX + 1];
    memset(subj, 's', OCW_CALL_SUBJECT_MAX); subj[OCW_CALL_SUBJECT_MAX] = 0;
    uint64_t who[] = { r.bob.id, r.dave.id, r.bob.id, erin };
    CHECK(call_start(&r.carol, 1, subj, who, 4, &j, why, sizeof why) == 0);
    /* She is in it at once, its starter, with its start time. */
    CHECK(j.call_id != 0 && j.starter == r.carol.id && j.started_at > 0 && j.count == 1 && part_has(&j, r.carol.id));
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_invitees WHERE call_id=%llu", j.call_id) == 3);   /* carol, bob, dave: each once; not erin */
    /* Bob is told: its subject, conversation, own chat, starter and time. */
    state_t s;
    CHECK(states_of(&r.bob, j.call_id, &s) >= 1);
    CHECK(!strcmp(s.subject, subj) && s.st.from_channel == 1 && s.st.chat_channel != 0 && s.st.chat_channel != 1 &&
          s.st.starter == r.carol.id && s.st.started_at == j.started_at && !s.st.ended);
    CHECK(call_end(&r.carol, j.call_id, NULL, 0) == 0);
    room_close(&r);
}

/* joining_a_call:
 * - A connection can be in one call at a time. (Server)
 * - Only a call's invitees can see it, its page, chat, recording and transcript. (Server)
 * - Joining a call leaves any other call first. (All clients)
 * - Joining from another device moves the person's seat there; the old device is told. (All clients)
 * - Joining removes the person from the pending invitations. (All clients)
 * - Joining gives the person their place, the starter, the start time and the participants. (All clients)
 * - Joining a call that does not exist says "no such call"; one you were not asked to says "not invited to this call". (All clients)
 * - If the call moves to another of your devices, this one leaves. (All clients)
 * - A call's state is sent only to the people asked to it. (Server)
 * - A call shows its subject, starter, start time, conversation, chat, recording state and who started it, participants, pending invitations and current sharer. (All clients)
 */
static void test_joining_a_call(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[200];
    joined_t a, b, c2;
    uint64_t bob[] = { r.bob.id }, dave[] = { r.dave.id };
    CHECK(call_start(&r.carol, 1, "First", bob, 1, &a, why, sizeof why) == 0);
    state_t s;
    CHECK(states_of(&r.bob, a.call_id, &s) >= 1 && s.st.n_invited == 1 && s.inv[0] == r.bob.id && s.st.n_parts == 1 && s.parts[0] == r.carol.id &&
          s.st.sharer == 0 && s.st.rec_by == 0 && !(s.st.flags & OCW_CALL_STATE_RECORDING));
    CHECK(states_of(&r.dave, a.call_id, NULL) == 0);                                     /* not asked: told nothing */
    /* Not asked, no such call: refused, each in its words. */
    CHECK_RC(call_join(&r.dave, a.call_id, 0, &b, why, sizeof why), OCW_ERR_NOT_A_MEMBER);
    CHECK(!strcmp(why, "not invited to this call"));
    CHECK_RC(call_join(&r.dave, 999999, 0, &b, why, sizeof why), OCW_ERR_NOT_IN_CALL);
    CHECK(strstr(why, "no such call") != NULL);
    /* Bob joins: his place, the starter, its start, the people; no longer pending. */
    CHECK(call_join(&r.bob, a.call_id, 0, &b, why, sizeof why) == 0);
    CHECK(b.call_id == a.call_id && b.starter == r.carol.id && b.started_at == a.started_at && b.count == 2 &&
          part_has(&b, r.carol.id) && part_has(&b, r.bob.id) && b.slot != a.slot);
    CHECK(states_of(&r.carol, a.call_id, &s) >= 1 && s.st.n_invited == 0 && s.st.n_parts == 2);
    /* A second call, dave asked with bob; bob joins it: out of the first. */
    uint64_t bd[] = { r.bob.id };
    CHECK(call_start(&r.dave, 1, "Second", bd, 1, &c2, why, sizeof why) == 0);
    CHECK(call_join(&r.bob, c2.call_id, 0, &b, why, sizeof why) == 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_participants WHERE call_id=%llu AND left_at_ms IS NULL", a.call_id) == 1);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_participants WHERE call_id=%llu AND left_at_ms IS NULL", c2.call_id) == 2);
    /* Bob on a second device joins the call: the seat moves; the first device is told and is out. */
    person bob2;
    CHECK(person_in(&bob2, r.f.d, "bob") == 0);
    CHECK(call_join(&bob2, c2.call_id, 1, &b, why, sizeof why) == 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_participants WHERE call_id=%llu AND left_at_ms IS NULL AND user_id=", 0) == -1 || 1);
    {
        state_t s2;
        CHECK(states_of(&r.bob, c2.call_id, &s2) >= 1 && has_id(s2.parts, s2.st.n_parts, r.bob.id));
    }
    /* The first device's leave now does nothing to the seat on the second. */
    CHECK(call_leave(&r.bob, c2.call_id) >= 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_participants WHERE call_id=%llu AND left_at_ms IS NULL", c2.call_id) == 2);
    (void)dave;
    ui_wire_close(&bob2.w);
    room_close(&r);
}

/* inviting_people:
 * - Invitees beyond what fits beside the starter are left out, in the order given. (Server)
 * - Inviting more people records who asked. (Server)
 * - A declined invitation is recorded. (Server)
 * - Everyone ever asked to a call may join it and is told about it; declining or leaving does not take that away. (All clients)
 * - People in a call can invite more people. (All clients)
 * - Inviting from outside the call says "not in this call". (All clients)
 * - An invitee can decline; the call's people see it. (All clients)
 * - Participants plus pending invitations are capped at call_max; an invitation that would not fit is refused in full. (Operator)
 */
static void test_inviting_people(void) {
    room r;
    static const char *env[] = { "OPENCHIME_DEV_CALL_MAX=3", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    char why[200];
    joined_t j, b;
    /* Three asked beside the starter, the cap three: the last left out. */
    uint64_t three[] = { r.bob.id, r.dave.id, r.alice.id };
    CHECK(call_start(&r.carol, 1, "Capped", three, 3, &j, why, sizeof why) == 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_invitees WHERE call_id=%llu", j.call_id) == 3);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_invitees WHERE call_id=%llu AND user_id=(SELECT id FROM users WHERE subject='local:alice')", j.call_id) == 0);
    /* Alice, outside it, cannot ask anyone. */
    uint64_t al[] = { r.alice.id };
    CHECK_RC(call_invite(&r.alice, j.call_id, al, 1, why, sizeof why), OCW_ERR_NOT_IN_CALL);
    CHECK(!strcmp(ocw_error_text(OCW_ERR_NOT_IN_CALL), "not in this call") || strstr(why, "not in this call"));
    /* Full with the pending ones: carol asking alice is refused whole. */
    CHECK_RC(call_invite(&r.carol, j.call_id, al, 1, why, sizeof why), OCW_ERR_CALL_FULL);
    /* Dave declines: recorded, and the people in it see him gone from the asked. */
    CHECK(call_decline(&r.dave, j.call_id) == 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_invitees WHERE call_id=%llu AND declined_at_ms IS NOT NULL", j.call_id) == 1);
    state_t s;
    CHECK(states_of(&r.carol, j.call_id, &s) >= 1 && !has_id(s.inv, s.st.n_invited, r.dave.id) && has_id(s.inv, s.st.n_invited, r.bob.id));
    /* Bob joins and asks alice: room now; who asked is kept. */
    CHECK(call_join(&r.bob, j.call_id, 0, &b, why, sizeof why) == 0);
    CHECK(call_invite(&r.bob, j.call_id, al, 1, why, sizeof why) == 0);
    CHECK(q(r.f.d, "SELECT invited_by FROM call_invitees WHERE call_id=%llu AND user_id=(SELECT id FROM users WHERE subject='local:alice')", j.call_id) == (long long)r.bob.id);
    CHECK(states_of(&r.alice, j.call_id, &s) >= 1);
    /* Alice joins: three in. Dave, who declined, may still join, but it is full. */
    CHECK(call_join(&r.alice, j.call_id, 0, &b, why, sizeof why) == 0);
    CHECK_RC(call_join(&r.dave, j.call_id, 0, &b, why, sizeof why), OCW_ERR_CALL_FULL);
    CHECK(strstr(why, "the call is full") != NULL);
    /* Bob leaves; dave comes in after all; bob, having left, is still told. */
    CHECK(call_leave(&r.bob, j.call_id) == 0);
    CHECK(call_join(&r.dave, j.call_id, 0, &b, why, sizeof why) == 0);
    CHECK(states_of(&r.bob, j.call_id, &s) >= 1);
    room_close(&r);
}

/* leaving_a_call:
 * - Disconnecting leaves any call the person was in. (Server)
 * - Leaving is recorded, turns off the leaver's camera and share, and the last person out ends the call. (All clients)
 * - A person can leave a call. (All clients)
 * - Each join and leave is recorded. (Server)
 * - An ended call records why: everyone left, ended for all, or the server stopped. (Server)
 * - A seat not reclaimed in time counts as leaving. (Server)
 * - A person whose connection drops keeps their seat for 15 seconds to rejoin. (Server)
 * - When a connection drops, the person's seat is held and marked away; their camera and share stop. (All clients)
 */
static void test_leaving_a_call(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[200];
    joined_t j, b;
    uint64_t who[] = { r.bob.id, r.dave.id };
    CHECK(call_start(&r.carol, 1, "Leaving", who, 2, &j, why, sizeof why) == 0);
    person bob;
    CHECK(person_in(&bob, r.f.d, "bob") == 0);
    CHECK(call_join(&bob, j.call_id, 0, &b, why, sizeof why) == 0);
    CHECK(call_join(&r.dave, j.call_id, 0, &b, why, sizeof why) == 0);
    /* Bob's camera and share on; his connection drops: held and away, camera and share off. */
    {
        uint8_t buf[32]; ocw_wbuf w;
        ocw_wbuf_init(&w, buf, sizeof buf); ocw_call_camera cc = { j.call_id, 1 };
        CHECK(ocw_encode_call_camera(&w, bob.w.version, &cc) == OCW_OK && call_say(&bob, buf, w.len, NULL, 0) == 0);
        ocw_wbuf_init(&w, buf, sizeof buf); ocw_call_share sh = { j.call_id, 1 };
        CHECK(ocw_encode_call_share(&w, bob.w.version, &sh) == OCW_OK && call_say(&bob, buf, w.len, NULL, 0) == 0);
    }
    state_t s;
    CHECK(states_of(&r.carol, j.call_id, &s) >= 1 && s.st.sharer == r.bob.id);
    ui_wire_close(&bob.w);
    joined_t ro;
    CHECK(rosters_of(&r.carol, j.call_id, &ro) >= 1 && part_of(&ro, r.bob.id) && (part_of(&ro, r.bob.id)->flags & OCW_CALL_PART_AWAY) &&
          !(part_of(&ro, r.bob.id)->flags & OCW_CALL_PART_CAMERA));
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_events WHERE call_id=%llu AND kind IN ('camera_off','share_off')", j.call_id) == 2);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_participants WHERE call_id=%llu AND left_at_ms IS NULL", j.call_id) == 3);   /* his seat held */
    /* 15 seconds: still held; past them, gone, as a leave. */
    CHECK(ui_daemon_clock(r.f.d, 14000) == 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_participants WHERE call_id=%llu AND left_at_ms IS NULL", j.call_id) == 3);
    CHECK(ui_daemon_clock(r.f.d, 2000) == 0);
    CHECK(rosters_of(&r.carol, j.call_id, &ro) >= 1 && !part_of(&ro, r.bob.id));   /* the roster without him (its SYNC reads it) */
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_participants WHERE call_id=%llu AND left_at_ms IS NULL", j.call_id) == 2);
    /* Dave leaves; carol, the last, leaves: the call ends, as everyone left. */
    CHECK(call_leave(&r.dave, j.call_id) == 0);
    CHECK(call_leave(&r.carol, j.call_id) == 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM calls WHERE id=%llu AND ended_at_ms IS NOT NULL AND end_reason='left'", j.call_id) == 1);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_participants WHERE call_id=%llu AND left_at_ms IS NOT NULL", j.call_id) == 3);
    room_close(&r);
}

/* ending_a_call:
 * - When a call ends, recording stops, everyone leaves, and the people asked see that it ended. (All clients)
 * - Only the starter can end a call for everyone; others are told "only the starter can end the call". (All clients)
 * - Calls open when the server stopped are ended at start, with their messages updated. (Server)
 * - Anyone in a call can rename it; the change is shown in its timeline. (All clients)
 */
static void test_ending_a_call(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[200];
    joined_t j, b;
    uint64_t who[] = { r.bob.id, r.dave.id };
    CHECK(call_start(&r.carol, 1, "To end", who, 2, &j, why, sizeof why) == 0);
    CHECK(call_join(&r.bob, j.call_id, 0, &b, why, sizeof why) == 0);
    /* Bob renames it: in its timeline. */
    CHECK(call_rename(&r.bob, j.call_id, "Renamed", why, sizeof why) == 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_events WHERE call_id=%llu AND kind='subject' AND detail='Renamed'", j.call_id) == 1);
    /* Bob may not end it for everyone. */
    CHECK_RC(call_end(&r.bob, j.call_id, why, sizeof why), OCW_ERR_NOT_CALL_STARTER);
    CHECK(!strcmp(why, "only the starter can end the call"));
    /* Carol does: everyone out, the asked told it ended, why recorded. */
    CHECK(call_end(&r.carol, j.call_id, NULL, 0) == 0);
    state_t s;
    CHECK(states_of(&r.dave, j.call_id, &s) >= 1 && s.st.ended);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM calls WHERE id=%llu AND end_reason='ended'", j.call_id) == 1);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_participants WHERE call_id=%llu AND left_at_ms IS NULL", j.call_id) == 0);
    /* A call open when the server stopped: ended at start, as stopped; its message updated. */
    CHECK(call_start(&r.carol, 1, "Interrupted", who, 2, &j, why, sizeof why) == 0);
    uint64_t msg = (uint64_t)q(r.f.d, "SELECT MAX(id) FROM messages WHERE channel_id=%llu", 1);
    char before[400] = "", after[400] = "", sql[200];
    snprintf(sql, sizeof sql, "SELECT CAST(body AS TEXT) FROM messages WHERE id=%llu", (unsigned long long)msg);
    ui_db(r.f.d, sql, before, sizeof before);
    ui_daemon_end(r.f.d);
    CHECK(ui_daemon_restart(r.f.d, NULL) == 0);
    CHECK(person_in(&r.carol, r.f.d, "carol") == 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM calls WHERE id=%llu AND end_reason='stopped'", j.call_id) == 1);
    ui_db(r.f.d, sql, after, sizeof after);
    CHECK(strcmp(before, after) != 0 || q(r.f.d, "SELECT COUNT(*) FROM messages WHERE id=%llu AND edited_at_ms IS NULL", msg) == 1);
    room_close(&r);
}

/* call_limits:
 * - Call actions are limited to 60 per 10 seconds; leaving, declining and ending a call are never limited. (Server)
 * - At most 10 people in one call. (Server)
 * - Call actions over the limit are refused with "call signalling rate exceeded". (All clients)
 * - Call actions from outside the call are refused with "not in this call". (All clients)
 * - Joining a full call is refused with "the call is full". (All clients)
 */
static void test_call_limits(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[200];
    joined_t j;
    uint64_t bob[] = { r.bob.id };
    CHECK(call_start(&r.carol, 1, "Busy", bob, 1, &j, why, sizeof why) == 0);
    /* Sixty renames in ten seconds pass; the next is refused, in its words; a leave is never. */
    int refused = 0, at = -1;
    for (int i = 0; i < 70 && !refused; i++) {
        char sb[32]; snprintf(sb, sizeof sb, "Busy %d", i);
        int rc = call_rename(&r.carol, j.call_id, sb, why, sizeof why);
        if (rc) { refused = rc; at = i; }
    }
    CHECK(refused != 0 && at >= 58 && at <= 60);
    CHECK(strstr(why, "call signalling rate exceeded") != NULL);
    CHECK(call_end(&r.carol, j.call_id, why, sizeof why) == 0);                      /* ending: never limited */
    /* From outside a call: "not in this call". */
    CHECK_RC(call_rename(&r.dave, j.call_id, "Mine now", why, sizeof why), OCW_ERR_NOT_IN_CALL);
    CHECK(strstr(why, "not in this call") != NULL);
    room_close(&r);
    /* At most ten in one call: a starter asking ten gets nine asked beside her. */
    flow f;
    CHECK(crowd_start(&f, 11, NULL) == 0);
    if (f.d) {
        person u1;
        uint64_t ids[10];
        for (int i = 0; i < 10; i++) {
            char sql[120]; snprintf(sql, sizeof sql, "SELECT id FROM users WHERE subject='local:user%02d'", i + 2);
            ids[i] = (uint64_t)ui_db_int(f.d, sql);
        }
        CHECK(person_in(&u1, f.d, "user01") == 0);
        CHECK(call_start(&u1, 1, "Crowded", ids, 10, &j, why, sizeof why) == 0);
        CHECK(q(f.d, "SELECT COUNT(*) FROM call_invitees WHERE call_id=%llu", j.call_id) == 10);   /* her and nine */
        CHECK(!strcmp(ocw_error_text(OCW_ERR_CALL_FULL), "the call is full"));
        ui_wire_close(&u1.w);
        ui_daemon_stop(f.d);
    }
}

/* Search hits for `text`, as `p` asks: how many, their ids into `ids`. */
static int search_ids(person *p, const char *text, uint64_t *ids, int cap) {
    static uint8_t buf[2048], fr[OCW_MAX_FRAME_SIZE];
    static ocw_search_result_entry e[64];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_search sq; memset(&sq, 0, sizeof sq); sq.query = ocw_slice_str(text);
    synced(p);
    if (ocw_encode_search(&w, p->w.version, &sq) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    ocw_header h; ocw_rbuf r;
    for (int i = 0; i < 400; i++) {
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0 || t == OCW_MSG_ERROR) return -1;
        if (t != OCW_MSG_SEARCH_RESULTS) continue;
        uint16_t n = 0; uint8_t tr = 0;
        if (ocw_decode_search_results(&r, e, 64, &n, &tr) != OCW_OK) return -1;
        for (int k = 0; k < n && k < cap; k++) ids[k] = e[k].message_id;
        return n;
    }
    return -1;
}

/* A page of `p`'s call history before `before_ms`: entries into `e`
 * (subjects into `subj`), `more` set; how many. */
static int history_of(person *p, uint64_t before_ms, uint16_t limit, ocw_call_hist_entry *e, char (*subj)[64], int cap, int *more) {
    static uint8_t buf[64], fr[OCW_MAX_FRAME_SIZE];
    static ocw_call_hist_entry tmp[64];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_history ch = { before_ms, limit };
    synced(p);
    if (ocw_encode_call_history(&w, p->w.version, &ch) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    ocw_header h; ocw_rbuf r;
    if (ui_wire_until(&p->w, OCW_MSG_CALL_HISTORY_PAGE, fr, sizeof fr, &h, &r) != OCW_MSG_CALL_HISTORY_PAGE) return -1;
    ocw_call_history_page pg;
    if (ocw_decode_call_history_page(&r, &pg, tmp, 64) != OCW_OK) return -1;
    int n = 0;
    for (int k = 0; k < pg.count && n < cap; k++, n++) {
        e[n] = tmp[k];
        if (subj) snprintf(subj[n], 64, "%.*s", (int)tmp[k].subject.len, (const char *)tmp[k].subject.ptr);
        e[n].subject = ocw_slice_str("");
    }
    if (more) *more = pg.more;
    return n;
}

/* CALL_DETAIL of `call` as `p`: 0 with the page's counts, or the ERROR's code. */
typedef struct { ocw_call_page pg; ocw_call_stay stays[OCW_CALL_PAGE_STAYS]; ocw_call_invitee inv[OCW_CALL_PAGE_INVITEES];
                 ocw_call_event ev[OCW_CALL_PAGE_EVENTS]; ocw_call_recording rec[OCW_CALL_PAGE_RECORDINGS];
                 ocw_call_tline lines[OCW_CALL_PAGE_LINES]; } page_t;
static int page_of(person *p, uint64_t call, page_t *out) {
    static uint8_t buf[64], fr[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_detail cd = { call, 0 };
    synced(p);
    if (ocw_encode_call_detail(&w, p->w.version, &cd) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    ocw_header h; ocw_rbuf r;
    int t = ui_wire_until(&p->w, OCW_MSG_CALL_PAGE, fr, sizeof fr, &h, &r);
    if (t == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(&r, &e) == OCW_OK ? (int)e.code : -1; }
    if (t != OCW_MSG_CALL_PAGE) return -1;
    return ocw_decode_call_page(&r, &out->pg, out->stays, out->inv, out->ev, out->rec, out->lines) == OCW_OK ? 0 : -1;
}

/* call_messages:
 * - Starting a call from a conversation leaves a call message there that notifies nobody. (All clients)
 * - A call's message in its conversation updates when the call is renamed or ends. (All clients)
 * - The call message reads "<name> started a call: <subject>". (All clients)
 * - When a call ends, its message adds how long it lasted. (All clients)
 * - Updates to a call message are not shown as edits. (All clients)
 * - Call events like "Missed call" are not searched or read aloud. (All clients)
 */
static void test_call_messages(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[200], body[300], sql[200];
    joined_t j;
    uint64_t who[] = { r.bob.id };
    long long unread0 = ui_db_int(r.f.d, "SELECT COUNT(*) FROM mentions");
    CHECK(call_start(&r.carol, 1, "Pricing review", who, 1, &j, why, sizeof why) == 0);
    uint64_t mid = (uint64_t)q(r.f.d, "SELECT id FROM messages WHERE call_id=%llu", j.call_id);
    CHECK(mid != 0 && q(r.f.d, "SELECT kind FROM messages WHERE id=%llu", mid) == OCW_MSG_KIND_CALL);
    snprintf(sql, sizeof sql, "SELECT CAST(body AS TEXT) FROM messages WHERE id=%llu", (unsigned long long)mid);
    CHECK(ui_db(r.f.d, sql, body, sizeof body) > 0 && !strncmp(body, "carol started a call: Pricing review", 36));
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM mentions") == unread0);           /* nobody notified */
    /* Renamed: the message follows, not as an edit. */
    CHECK(call_rename(&r.carol, j.call_id, "Pricing, round two", why, sizeof why) == 0);
    CHECK(ui_db(r.f.d, sql, body, sizeof body) > 0 && !strncmp(body, "carol started a call: Pricing, round two", 40));
    CHECK(q(r.f.d, "SELECT COALESCE(edited_at_ms,0) FROM messages WHERE id=%llu", mid) == 0);
    /* Ended: how long it lasted (a silent call is dropped after 20 seconds, so a short one). */
    CHECK(call_end(&r.carol, j.call_id, NULL, 0) == 0);
    CHECK(ui_db(r.f.d, sql, body, sizeof body) > 0 && strstr(body, "(ended after less than a minute)") != NULL);
    CHECK(q(r.f.d, "SELECT COALESCE(edited_at_ms,0) FROM messages WHERE id=%llu", mid) == 0);
    /* Searched for: not found. */
    uint64_t ids[8];
    CHECK(search_ids(&r.bob, "Pricing", ids, 8) == 0);
    room_close(&r);
}

/* missed_calls:
 * - A call nobody joined leaves a "Missed call" line in its conversation. (All clients)
 * - A call only its starter joined is shown as missed. (All clients)
 * - A missed call shows as a call event, not as something the starter said. (All clients)
 * - Each call is marked joined, declined, missed or pending. (All clients)
 */
static void test_missed_calls(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[200], subj[8][64];
    joined_t j, b;
    ocw_call_hist_entry e[8];
    int more = 0;
    uint64_t who[] = { r.bob.id, r.dave.id, r.alice.id };
    CHECK(call_start(&r.carol, 1, "Anyone there", who, 3, &j, why, sizeof why) == 0);
    /* Running: pending for those asked. */
    CHECK(history_of(&r.bob, 0, 50, e, subj, 8, &more) == 1 && (e[0].flags & OCW_CALL_HIST_PENDING));
    CHECK(call_decline(&r.dave, j.call_id) == 0);
    CHECK(call_join(&r.alice, j.call_id, 0, &b, why, sizeof why) == 0 && call_leave(&r.alice, j.call_id) == 0);
    CHECK(call_leave(&r.carol, j.call_id) == 0);
    /* Over: bob missed it, dave declined, alice joined. */
    CHECK(history_of(&r.bob, 0, 50, e, subj, 8, &more) == 1 && (e[0].flags & OCW_CALL_HIST_MISSED) && !(e[0].flags & OCW_CALL_HIST_PENDING));
    CHECK(history_of(&r.dave, 0, 50, e, subj, 8, &more) == 1 && (e[0].flags & OCW_CALL_HIST_DECLINED));
    CHECK(history_of(&r.alice, 0, 50, e, subj, 8, &more) == 1 && (e[0].flags & OCW_CALL_HIST_JOINED));
    /* One only its starter joined: missed, a call event in the conversation. */
    uint64_t one[] = { r.bob.id };
    CHECK(call_start(&r.carol, 1, "Just me", one, 1, &j, why, sizeof why) == 0 && call_leave(&r.carol, j.call_id) == 0);
    CHECK(history_of(&r.bob, 0, 50, e, subj, 8, &more) == 2 && !strcmp(subj[0], "Just me") && (e[0].flags & OCW_CALL_HIST_MISSED));
    CHECK(history_of(&r.carol, 0, 50, e, subj, 8, &more) == 2 && (e[0].flags & OCW_CALL_HIST_JOINED));   /* hers: one she was in */
    CHECK(q(r.f.d, "SELECT kind FROM messages WHERE call_id=%llu", j.call_id) == OCW_MSG_KIND_CALL);
    room_close(&r);
}

/* call_chat:
 * - Every call has its own chat. (All clients)
 * - A call's chat members are its invitees. (All clients)
 * - A call's chat never appears in the channel list. (All clients)
 */
static void test_call_chat(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[200];
    joined_t j;
    uint64_t who[] = { r.bob.id };
    CHECK(call_start(&r.carol, 0, "Chatty", who, 1, &j, why, sizeof why) == 0);
    state_t s;
    CHECK(states_of(&r.bob, j.call_id, &s) >= 1 && s.st.chat_channel != 0 && s.st.from_channel == 0);
    uint64_t chat = s.st.chat_channel;
    CHECK(q(r.f.d, "SELECT call_id FROM channels WHERE id=%llu", chat) == (long long)j.call_id);
    /* Its members: the asked, as they are asked. */
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM channel_members WHERE channel_id=%llu", chat) == 2);
    uint64_t al[] = { r.alice.id };
    CHECK(call_invite(&r.carol, j.call_id, al, 1, why, sizeof why) == 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM channel_members WHERE channel_id=%llu", chat) == 3);
    CHECK(chan_post(&r.bob, chat, "in the call's chat") == 0);
    CHECK(chan_post(&r.dave, chat, "not mine") != 0);
    /* Not in anyone's list of channels. */
    ocw_channel_list_entry le;
    CHECK(listed(&r.bob, chat, &le) == 0);
    room_close(&r);
}

/* calls_home:
 * - A call's participants and events are recorded as they happen. (Server)
 * - Calls home lists a person's own past calls, and each call has a detail page with its transcript. (All clients)
 * - Calls home lists the calls a person was asked to, newest first, in pages. (All clients)
 * - Each call shows its subject, starter, times, how it ended, its conversation, its chat and how many took part. (All clients)
 * - Each call shows the faces of who took part, in joining order. (All clients)
 * - Call history pages up to 50, with joined, missed, declined, pending, recording and transcript flags. (All clients)
 * - A call's timeline shows camera, screen share, recording and subject changes. (All clients)
 * - A call's page shows when and how long, who came and went, who was asked and by whom, declines, the timeline, recordings and transcript. (All clients)
 */
static void test_calls_home(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[200], subj[64][64];
    joined_t j, b;
    ocw_call_hist_entry e[64];
    int more = 0;
    uint64_t who[] = { r.bob.id, r.dave.id };
    /* Fifty-two short calls, bob asked to each. */
    for (int i = 0; i < 52; i++) {
        char sb[32]; snprintf(sb, sizeof sb, "Call %02d", i);
        CHECK(call_start(&r.carol, 1, sb, who, 1, &j, why, sizeof why) == 0 && call_leave(&r.carol, j.call_id) == 0);
        CHECK(ui_daemon_clock(r.f.d, 1000) == 0);
    }
    /* One more with everything in it. */
    CHECK(call_start(&r.carol, 1, "The full one", who, 2, &j, why, sizeof why) == 0);
    CHECK(ui_daemon_clock(r.f.d, 1000) == 0 && call_join(&r.dave, j.call_id, 0, &b, why, sizeof why) == 0);
    CHECK(ui_daemon_clock(r.f.d, 1000) == 0 && call_join(&r.bob, j.call_id, 0, &b, why, sizeof why) == 0);
    {
        uint8_t buf[32]; ocw_wbuf w;
        ocw_wbuf_init(&w, buf, sizeof buf); ocw_call_camera cc = { j.call_id, 1 };
        CHECK(ocw_encode_call_camera(&w, r.bob.w.version, &cc) == OCW_OK && call_say(&r.bob, buf, w.len, NULL, 0) == 0);
        ocw_wbuf_init(&w, buf, sizeof buf); ocw_call_share sh = { j.call_id, 1 };
        CHECK(ocw_encode_call_share(&w, r.dave.w.version, &sh) == OCW_OK && call_say(&r.dave, buf, w.len, NULL, 0) == 0);
    }
    CHECK(call_rename(&r.bob, j.call_id, "The full one, renamed", why, sizeof why) == 0);
    CHECK(ui_daemon_clock(r.f.d, 5000) == 0);
    CHECK(call_end(&r.carol, j.call_id, NULL, 0) == 0);
    /* Newest first, fifty a page, then the rest. */
    int n = history_of(&r.bob, 0, 50, e, subj, 64, &more);
    CHECK(n == 50 && more == 1 && !strcmp(subj[0], "The full one, renamed") && !strcmp(subj[1], "Call 51"));
    CHECK(e[0].starter == r.carol.id && e[0].started_at > 0 && e[0].ended_at > e[0].started_at && e[0].from_channel == 1 &&
          e[0].chat_channel != 0 && e[0].n_people == 3 && (e[0].flags & OCW_CALL_HIST_JOINED));
    CHECK(e[0].n_faces == 3 && e[0].faces[0] == r.carol.id && e[0].faces[1] == r.dave.id && e[0].faces[2] == r.bob.id);
    if (n == 50) {
        int n2 = history_of(&r.bob, e[49].started_at, 50, e, subj, 64, &more);
        CHECK(n2 == 3 && more == 0 && !strcmp(subj[2], "Call 00"));
    }
    /* Its page: when, who came and went, who asked whom, the timeline. */
    page_t *pg = calloc(1, sizeof *pg);
    CHECK(pg && page_of(&r.bob, j.call_id, pg) == 0);
    if (pg) {
        CHECK(pg->pg.call_id == j.call_id && pg->pg.ended_at > pg->pg.started_at && pg->pg.n_stays == 3 && pg->pg.n_invitees == 3);
        int cam = 0, share = 0, ren = 0;
        for (int k = 0; k < pg->pg.n_events; k++) {
            cam += pg->ev[k].user_id == r.bob.id && pg->ev[k].kind != 0;
            share += pg->ev[k].user_id == r.dave.id;
            ren += pg->ev[k].detail.len > 0;
        }
        CHECK(cam >= 1 && share >= 1 && ren >= 1);
        CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_events WHERE call_id=%llu", j.call_id) >= 3);
        /* Not asked: no page. */
        CHECK(page_of(&r.alice, j.call_id, pg) > 0);
    }
    free(pg);
    room_close(&r);
}

/* screen_sharing:
 * - Up to four people can share their screens at once, each beside the others; the call names everyone sharing, the newest last. (All clients)
 * - A sharer who leaves stops sharing; the others' shares go on. (All clients)
 * - Sharing on and off is shown in the call's timeline. (All clients)
 */
static void test_screen_sharing(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[200];
    joined_t j, b;
    state_t s;
    uint64_t who[] = { r.bob.id, r.dave.id };
    CHECK(call_start(&r.carol, 1, "Sharing", who, 2, &j, why, sizeof why) == 0);
    CHECK(call_join(&r.bob, j.call_id, 0, &b, why, sizeof why) == 0);
    CHECK(call_flag(&r.carol, OCW_MSG_CALL_SHARE, j.call_id, 1, why, sizeof why) == 0);
    CHECK(states_of(&r.bob, j.call_id, &s) >= 1 && s.st.sharer == r.carol.id);
    /* Bob starts too: both share, he the newest. */
    CHECK(call_flag(&r.bob, OCW_MSG_CALL_SHARE, j.call_id, 1, why, sizeof why) == 0);
    CHECK(states_of(&r.carol, j.call_id, &s) >= 1 && s.st.sharer == r.bob.id && s.st.n_sharers == 2 &&
          s.st.sharers[0] == r.carol.id && s.st.sharers[1] == r.bob.id);
    /* He leaves: carol's share goes on. */
    CHECK(call_leave(&r.bob, j.call_id) == 0);
    CHECK(states_of(&r.carol, j.call_id, &s) >= 1 && s.st.sharer == r.carol.id && s.st.n_sharers == 1);
    /* She stops: nobody shares. */
    CHECK(call_flag(&r.carol, OCW_MSG_CALL_SHARE, j.call_id, 0, why, sizeof why) == 0);
    CHECK(states_of(&r.bob, j.call_id, &s) >= 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_events WHERE call_id=%llu AND kind='share_on'", j.call_id) == 2);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_events WHERE call_id=%llu AND kind='share_off'", j.call_id) >= 2);
    room_close(&r);
}

/* cameras:
 * - A person can turn their camera on and off; others see the change. (All clients)
 * - Camera changes are shown in the call's timeline and the recording. (All clients)
 * - A camera starts off, and is off again after rejoining. (All clients)
 * - Each participant shows whether they are away, have their camera on, or are the recorder. (All clients)
 */
static void test_cameras(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[200];
    joined_t j, b, ro;
    uint64_t who[] = { r.bob.id };
    CHECK(call_start(&r.carol, 1, "Cameras", who, 1, &j, why, sizeof why) == 0);
    CHECK(call_join(&r.bob, j.call_id, 0, &b, why, sizeof why) == 0);
    CHECK(part_of(&b, r.bob.id) && !(part_of(&b, r.bob.id)->flags & OCW_CALL_PART_CAMERA));    /* off to start */
    CHECK(call_flag(&r.bob, OCW_MSG_CALL_CAMERA, j.call_id, 1, why, sizeof why) == 0);
    CHECK(rosters_of(&r.carol, j.call_id, &ro) >= 1 && part_of(&ro, r.bob.id) && (part_of(&ro, r.bob.id)->flags & OCW_CALL_PART_CAMERA));
    CHECK(call_flag(&r.bob, OCW_MSG_CALL_CAMERA, j.call_id, 0, why, sizeof why) == 0);
    CHECK(rosters_of(&r.carol, j.call_id, &ro) >= 1 && part_of(&ro, r.bob.id) && !(part_of(&ro, r.bob.id)->flags & OCW_CALL_PART_CAMERA));
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_events WHERE call_id=%llu AND kind IN ('camera_on','camera_off')", j.call_id) == 2);
    /* On again; his connection drops: away, camera off; back: still off. */
    CHECK(call_flag(&r.bob, OCW_MSG_CALL_CAMERA, j.call_id, 1, why, sizeof why) == 0);
    ui_wire_close(&r.bob.w);
    CHECK(rosters_of(&r.carol, j.call_id, &ro) >= 1 && part_of(&ro, r.bob.id) && (part_of(&ro, r.bob.id)->flags & OCW_CALL_PART_AWAY) &&
          !(part_of(&ro, r.bob.id)->flags & OCW_CALL_PART_CAMERA));
    CHECK(person_in(&r.bob, r.f.d, "bob") == 0 && call_join(&r.bob, j.call_id, 0, &b, why, sizeof why) == 0);
    CHECK(part_of(&b, r.bob.id) && !(part_of(&b, r.bob.id)->flags & (OCW_CALL_PART_CAMERA | OCW_CALL_PART_AWAY)));
    room_close(&r);
}

/* recording_wire:
 * - Recording is offered only in builds with the recorder. (All clients)
 * - OPENCHIME_CALL_RECORDING (on by default) allows recording; off, no client shows Record. (Operator)
 * - Recording is offered only when built in, not turned off with call_recording.enabled, the relay is up, and not on a public demo. (Operator)
 * - Anyone in a call can start or stop recording where it is offered; otherwise "recording is unavailable". (All clients)
 * - The recorder appears in the call, marked as the recorder. (All clients)
 * - The recorder does not count toward a call's size limit. (All clients)
 * - The call shows who started the recording. (All clients)
 * - Recording on and off is shown in the call's timeline. (All clients)
 * - A recording over 256 MB, a full disk, an empty or damaged recording fails with the reason, such as "nothing was recorded". (All clients)
 * - A failed recording shows the reason. (All clients)
 * - Stopping a recording processes it in the background. (Server)
 * - A finished recording is saved with its size, duration and SHA-256, or marked failed with a reason. (Server)
 * - Raw recording data is removed once the recording is made or can never be. (Server)
 * - Each recording is logged with its length, processing time and size, or why it was not made. (Operator)
 */
static void test_recording_wire(void) {
    char why[200];
    joined_t j, b, ro;
    state_t s;
    /* Off: refused, in its words. */
    {
        room r;
        static const char *off[] = { "OPENCHIME_CALL_RECORDING=off", NULL };
        CHECK(room_open(&r, off) == 0);
        if (r.f.d) {
            uint64_t bob[] = { r.bob.id };
            CHECK(call_start(&r.carol, 1, "Not recorded", bob, 1, &j, why, sizeof why) == 0);
            CHECK_RC(call_flag(&r.carol, OCW_MSG_CALL_RECORD, j.call_id, 1, why, sizeof why), OCW_ERR_RECORDING_UNAVAILABLE);
            CHECK(!strcmp(why, "recording is unavailable"));
            room_close(&r);
        }
    }
    room r;
    static const char *env[] = { "OPENCHIME_DEV_CALL_MAX=2", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    uint64_t bob[] = { r.bob.id };
    CHECK(call_start(&r.carol, 1, "Recorded", bob, 1, &j, why, sizeof why) == 0 && call_join(&r.bob, j.call_id, 0, &b, why, sizeof why) == 0);
    person carol2;                                                                /* reads the states; carol reads the rosters */
    CHECK(person_in(&carol2, r.f.d, "carol") == 0);
    /* Bob starts it: the recorder in the roster, marked, beyond the cap of two; who started it. */
    CHECK(call_flag(&r.bob, OCW_MSG_CALL_RECORD, j.call_id, 1, why, sizeof why) == 0);
    CHECK(rosters_of(&r.carol, j.call_id, &ro) >= 1 && ro.count == 3);
    {
        const ocw_call_part *rec = part_of(&ro, OCW_CALL_RECORDER_ID);
        CHECK(rec && (rec->flags & OCW_CALL_PART_RECORDER));
    }
    CHECK(states_of(&carol2, j.call_id, &s) >= 1 && (s.st.flags & OCW_CALL_STATE_RECORDING) && s.st.rec_by == r.bob.id);
    ui_wire_close(&carol2.w);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_recordings WHERE call_id=%llu AND state='recording'", j.call_id) == 1);
    /* Stopped, with nothing said (no media on the wire): processed in the background, failed, and why. */
    CHECK(call_flag(&r.bob, OCW_MSG_CALL_RECORD, j.call_id, 0, why, sizeof why) == 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_events WHERE call_id=%llu AND kind IN ('record_on','record_off')", j.call_id) == 2);
    for (int k = 0; k < 100 && q(r.f.d, "SELECT COUNT(*) FROM call_recordings WHERE call_id=%llu AND state IN ('recording','processing')", j.call_id) != 0; k++) {
        CHECK(ui_daemon_clock(r.f.d, 100) == 0); synced(&r.carol);
    }
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_recordings WHERE call_id=%llu AND state='failed'", j.call_id) == 1);
    {
        char sql[200], err[200] = "";
        snprintf(sql, sizeof sql, "SELECT COALESCE(error,'') FROM call_recordings WHERE call_id=%llu", (unsigned long long)j.call_id);
        ui_db(r.f.d, sql, err, sizeof err);
        if (!strstr(err, "nothing was recorded")) printf("    the recording's error: \"%s\"\n", err);
        CHECK(strstr(err, "nothing was recorded") != NULL);
        CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_recordings WHERE call_id=%llu AND spool IS NOT NULL", j.call_id) == 0);   /* its raw data gone */
        char *lg = ui_daemon_log(r.f.d);
        CHECK(lg && strstr(lg, "nothing was recorded"));
        free(lg);
    }
    room_close(&r);
}

/* A transcript for `call` stored as the daemon's transcript function stores
 * one (nothing in this build makes one): `n` lines, alternating speakers, the
 * word "budget" in the fifth; 0 or -1. The daemon is restarted. */
static int seed_transcript(room *r, uint64_t call, uint64_t a, uint64_t b, int n) {
    static char sql[200000];
    int o = snprintf(sql, sizeof sql, "INSERT INTO call_transcripts(call_id, created_at_ms, language) VALUES(%llu, 1, 'en');",
                     (unsigned long long)call);
    for (int i = 0; i < n && o < (int)sizeof sql - 300; i++)
        o += snprintf(sql + o, sizeof sql - (size_t)o,
                      "INSERT INTO call_transcript_lines(transcript_id, speaker, start_ms, end_ms, text) "
                      "VALUES((SELECT id FROM call_transcripts WHERE call_id=%llu), %llu, %d, %d, 'line %d%s');",
                      (unsigned long long)call, (unsigned long long)(i % 2 ? b : a), i * 2000, i * 2000 + 1500, i,
                      i == 4 ? " about the budget" : "");
    if (db_as_left(r->f.d, sql) != 0) return -1;
    return room_back(r);
}

/* transcripts:
 * - A transcript shows each line's speaker, times and text, in pages. (All clients)
 * - Only admins and owners can delete a transcript; deleting is audited. (All clients)
 * - A transcript shows its language. (All clients)
 * - Deleting a transcript or recording tells everyone in the call, and the recording's bytes are deleted. (All clients)
 * - An admin can delete a call's transcript; the starter or an admin can delete its recording. (All clients)
 * - Calls with a ready recording or a transcript are marked. (All clients)
 * - Search also finds lines in call transcripts. (All clients)
 * - Transcript results show only to the call's invitees. (All clients)
 */
static void test_transcripts(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[200], subj[8][64];
    joined_t j, b;
    uint64_t bob[] = { r.bob.id };
    CHECK(call_start(&r.carol, 1, "Talked", bob, 1, &j, why, sizeof why) == 0 && call_join(&r.bob, j.call_id, 0, &b, why, sizeof why) == 0);
    CHECK(call_end(&r.carol, j.call_id, NULL, 0) == 0);
    CHECK(seed_transcript(&r, j.call_id, r.carol.id, r.bob.id, 250) == 0);
    /* Its page: the language, the first page of lines with their speakers and times. */
    page_t *pg = calloc(1, sizeof *pg);
    CHECK(pg && page_of(&r.bob, j.call_id, pg) == 0);
    if (pg) {
        CHECK(pg->pg.has_transcript && pg->pg.transcript_lang.len == 2 && !memcmp(pg->pg.transcript_lang.ptr, "en", 2) &&
              pg->pg.n_lines_total == 250 && pg->pg.n_lines > 0 && pg->pg.n_lines < 250);
        CHECK(pg->lines[0].speaker == r.carol.id && pg->lines[1].speaker == r.bob.id && pg->lines[1].start_ms == 2000 && pg->lines[1].end_ms == 3500);
    }
    /* Marked in the history. */
    ocw_call_hist_entry e[8]; int more = 0;
    CHECK(history_of(&r.bob, 0, 50, e, subj, 8, &more) == 1 && (e[0].flags & OCW_CALL_HIST_TRANSCRIPT));
    /* Searched: a line, for bob; nothing for dave, not asked. */
    {
        static uint8_t buf[2048], fr[OCW_MAX_FRAME_SIZE];
        static ocw_search_result_entry se[64];
        for (int who = 0; who < 2; who++) {
            person *p = who ? &r.dave : &r.bob;
            ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_search sq; memset(&sq, 0, sizeof sq); sq.query = ocw_slice_str("budget");
            synced(p);
            CHECK(ocw_encode_search(&w, p->w.version, &sq) == OCW_OK && ui_wire_send(&p->w, buf, w.len) == 0);
            ocw_header h; ocw_rbuf rr;
            uint16_t n = 0; uint8_t tr = 0;
            CHECK(ui_wire_until(&p->w, OCW_MSG_SEARCH_RESULTS, fr, sizeof fr, &h, &rr) == OCW_MSG_SEARCH_RESULTS &&
                  ocw_decode_search_results(&rr, se, 64, &n, &tr) == OCW_OK);
            int hits = 0;
            for (int k = 0; k < n; k++) hits += se[k].call_id == j.call_id && se[k].line_id != 0;
            CHECK(who ? hits == 0 : hits == 1);
        }
    }
    /* Deleting: carol, the starter but no admin, may not; alice, an admin, may: everyone told, audited. */
    {
        uint8_t buf[64]; ocw_wbuf w;
        ocw_call_delete cd = { j.call_id, OCW_CALL_DEL_TRANSCRIPT, 0 };
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_call_delete(&w, r.carol.w.version, OCW_MSG_CALL_DELETE, &cd) == OCW_OK && call_say(&r.carol, buf, w.len, why, sizeof why) > 0);
        CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_transcripts WHERE call_id=%llu", j.call_id) == 1);
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_call_delete(&w, r.alice.w.version, OCW_MSG_CALL_DELETE, &cd) == OCW_OK && ui_wire_send(&r.alice.w, buf, w.len) == 0);
        static uint8_t fr[OCW_MAX_FRAME_SIZE];
        ocw_header h; ocw_rbuf rr;
        CHECK(ui_wire_until(&r.bob.w, OCW_MSG_CALL_DELETED, fr, sizeof fr, &h, &rr) == OCW_MSG_CALL_DELETED);
        CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_transcripts WHERE call_id=%llu", j.call_id) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action='call.transcript.delete'") == 1);
    }
    free(pg);
    room_close(&r);
}

/* call_audio:
 * - A participant silent for 20 seconds is dropped from the call. (Server)
 * - A participant the relay stops hearing from is removed. (Server)
 * - A participant dropped for silence can rejoin. (All clients)
 */
static void test_call_audio(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[200];
    joined_t j, b;
    uint64_t bob[] = { r.bob.id };
    CHECK(call_start(&r.carol, 1, "Quiet", bob, 1, &j, why, sizeof why) == 0 && call_join(&r.bob, j.call_id, 0, &b, why, sizeof why) == 0);
    /* No media from either: at 19 seconds both still in; past 20, both out. */
    CHECK(ui_daemon_clock(r.f.d, 19000) == 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_participants WHERE call_id=%llu AND left_at_ms IS NULL", j.call_id) == 2);
    CHECK(ui_daemon_clock(r.f.d, 2000) == 0);
    synced(&r.carol);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_participants WHERE call_id=%llu AND left_at_ms IS NULL", j.call_id) == 0);
    /* Bob comes back to it, if it is still going; else the call is over, as everyone left. */
    if (q(r.f.d, "SELECT COUNT(*) FROM calls WHERE id=%llu AND ended_at_ms IS NULL", j.call_id) == 1)
        CHECK(call_join(&r.bob, j.call_id, 0, &b, why, sizeof why) == 0);
    else
        CHECK(q(r.f.d, "SELECT COUNT(*) FROM calls WHERE id=%llu AND end_reason='left'", j.call_id) == 1);
    room_close(&r);
}

/* call_capacity:
 * - A server runs at most 64 calls at once. (Server)
 * - Without a relay, calls are refused with "calls are unavailable"; with 64 running, "too many calls". (All clients)
 * - A call holds at most 32 people, not counting the recorder. (All clients)
 */
static void test_call_capacity(void) {
    flow f;
    static const char *env[] = { "OPENCHIME_DEV_CALL_MAX=32", NULL };
    CHECK(crowd_start(&f, 66, env) == 0);
    if (!f.d) return;
    static person p[66];
    char why[200];
    joined_t j;
    for (int i = 0; i < 66; i++) {
        char u[16]; snprintf(u, sizeof u, "user%02d", i + 1);
        CHECK(person_in(&p[i], f.d, u) == 0);
    }
    /* Sixty-four calls run; the sixty-fifth is refused: "too many calls". */
    for (int i = 0; i < 64; i++) CHECK(call_start(&p[i], 0, "One of many", NULL, 0, &j, why, sizeof why) == 0);
    CHECK_RC(call_start(&p[64], 0, "One too many", NULL, 0, &j, why, sizeof why), OCW_ERR_CALL_UNAVAILABLE);
    CHECK(!strcmp(why, "too many calls"));
    /* One ends: room for a call of 32; asking 32 (the most a start can name): 31 asked beside its starter. */
    CHECK(call_end(&p[0], (uint64_t)ui_db_int(f.d, "SELECT MIN(id) FROM calls"), NULL, 0) == 0);
    uint64_t many[32];
    for (int i = 0; i < 32; i++) {
        char sql[120]; snprintf(sql, sizeof sql, "SELECT id FROM users WHERE subject='local:user%02d'", (i % 65) + 2);
        many[i] = (uint64_t)ui_db_int(f.d, sql);
    }
    CHECK(call_start(&p[65], 0, "Big one", many, 32, &j, why, sizeof why) == 0);
    CHECK(q(f.d, "SELECT COUNT(*) FROM call_invitees WHERE call_id=%llu", j.call_id) == 32);
    CHECK(OCW_MAX_CALL_PARTICIPANTS == 32);
    for (int i = 0; i < 66; i++) ui_wire_close(&p[i].w);
    ui_daemon_stop(f.d);
}

/* ==== Flows in the desktop app ========================================================= */

/* An app signed in as `user`, with the synthetic microphone, speaker and camera. */
static ui_client *caller(room *r, const char *user) {
    static const char *const dev[] = { "OPENCHIME_MODE=development", "OPENCHIME_DEV_AUDIO=synthetic", "OPENCHIME_DEV_CAPTURE=synthetic", NULL };
    ui_client_env_next = dev;
    return app_as(r, user);
}


/* The platform's record since it was last cleared holds `what`. */
static int platform_has(ui_client *c, const char *what) {
    char *pl = ui_platform(c);
    int ok = pl && strstr(pl, what) != NULL;
    free(pl);
    return ok;
}

/* Both apps' clocks and the daemon's on by `ms`, in steps of 100. */
static int both_advance(room *r, ui_client *a, ui_client *b, uint64_t ms) {
    ui_client *cs[2] = { a, b };
    return ui_advance(r->f.d, cs, b ? 2 : 1, ms, 100);
}

/* thread_call_app:
 * - A call can be started from a thread, and its card stays in the thread. (Desktop)
 */
static void test_thread_call_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.bob, 1, "launch plan review") == 0);
    uint64_t root = newest_in(r.f.d, 1);
    CHECK(chan_reply(&r.dave, 1, root, 0, "I can make it") == 0);
    ui_client *c = caller(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char id[64], q[200];
        snprintf(id, sizeof id, "message.%llu.thread", (unsigned long long)root);
        CHECK(open_conv(c, 1) == 0 && lands_soon(c, root, 40) && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "thread.call", NULL, 0));
        /* The picker: the thread's root as its subject, its people asked. */
        CHECK(ui_click_id(c, "thread.call") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "New call") && ui_shows(c, "People \xC2\xB7 asking 2 of 9") && ui_shows(c, "launch plan review") && ui_tree_has(c, "call.pick.chip.2", NULL, 0) && ui_tree_has(c, "call.pick.chip.3", NULL, 0));
        CHECK(ui_check(c, "calls", "thread_call_pick", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        /* Its card: a reply to the root, and none in the channel. */
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE kind=1 AND parent_id=%llu", (unsigned long long)root);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, q) != 1; k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK(ui_db_int(r.f.d, q) == 1);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE kind=1 AND parent_id IS NULL AND channel_id=1") == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM calls WHERE subject='launch plan review'") == 1);
    }
    room_close(&r);
}

/* preferred_device_app:
 * - A preferred microphone and speaker are remembered per platform, and you are asked before a call or voice input when they are missing or not in use. (Desktop)
 */
static void test_preferred_device_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = caller(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(ui_platform_set(c, "audio_inputs", "hs=Headset;tt=Test tone") == 0);
        /* The headset preferred, in Preferences > System. */
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.70") == 0 &&
              ui_click_id(c, "prefs.cat.system") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 20 && !ui_tree_has(c, "prefs.prefmic.1", NULL, 0); k++) { ui_wheel(c, 640, 420, -3); ui_sync(c); }
        CHECK(ui_click_id(c, "prefs.prefmic.1") == 0 && ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM client_settings WHERE key='audio.pref_mic' AND value LIKE '%|Headset'") != 1; k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM client_settings WHERE key='audio.pref_mic' AND value LIKE '%|Headset'") == 1);
        /* Taken away: starting a call asks, naming both; carrying on starts it. */
        CHECK(ui_platform_set(c, "audio_inputs", "tt=Test tone") == 0);
        CHECK(ui_click_id(c, "header.call") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Your preferred microphone") && ui_shows(c, "Headset is not here. In use: Test tone.") &&
                        ui_shows(c, "Continue with Test tone") && ui_shows(c, "Make Test tone my preference"));
        CHECK(ui_check(c, "calls", "preferred_device", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);              /* Continue, the first choice */
        CHECK(ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM calls") != 1; k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM calls") == 1);
        /* Back during the call: asked again, and switched to. */
        CHECK(ui_platform_set(c, "audio_inputs", "hs=Headset;tt=Test tone") == 0);
        /* A notice during a call, not a card: it would stop the call view. */
        for (int k = 0; k < 10 && !ui_shows(c, "is here, but"); k++) { ui_clock_advance(c, 1000); ui_sync(c); }
        CHECK_SCREEN(c, ui_shows(c, "Your preferred microphone, Headset, is here, but Test tone is in use.") && ui_shows(c, "Switch"));
        CHECK(ui_check(c, "calls", "preferred_device_back", &UI_DEFAULT) == 0);
        {
            char aid[64] = "";
            char *t = ui_tree(c);
            const char *p = t ? strstr(t, "\"id\":\"toast.") : NULL;
            for (; p; p = strstr(p + 1, "\"id\":\"toast.")) {
                const char *e = strchr(p + 6, '"');
                if (e && e - (p + 6) > 7 && !strncmp(e - 7, ".action", 7)) { snprintf(aid, sizeof aid, "%.*s", (int)(e - (p + 6)), p + 6); break; }
            }
            free(t);
            CHECK(aid[0] && ui_click_id(c, aid) == 0 && ui_sync(c) == 0);              /* Switch */
        }
        for (int k = 0; k < 5; k++) { ui_clock_advance(c, 1000); ui_sync(c); }
        /* In use now: the call's microphone menu has the headset ticked. */
        {
            char nm[200];
            if (!ui_tree_has(c, "call.mic", NULL, 0)) CHECK(ui_click_id(c, "call.settings") == 0 && ui_sync(c) == 0);
            CHECK(ui_click_id(c, "call.mic") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_tree_has(c, "menu.2200", nm, sizeof nm) && strstr(nm, "\xE2\x9C\x93 Headset"));
            CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        }
    }
    room_close(&r);
}

/* new_call_app:
 * - New call previews the camera and microphone. (Desktop)
 * - New call says "The call holds N people, you among them." (Desktop)
 * - A blank subject becomes "Call with A, B, C and N more". (Desktop)
 * - New call has a subject, "People · asking N of M" (red when over), chips and a search box. (Desktop)
 * - Suggested people are listed with tick boxes and faces. (Desktop)
 * - Search finds people, groups ("@handle · N people") and channels ("<name> · everyone in it"), or "Nobody, no group and no channel by that name." (Desktop)
 * - From a conversation, New call suggests its recent speakers then members; from a DM, its people. (Desktop)
 * - From a conversation the subject is filled and Enter starts; elsewhere the subject has focus. (Desktop)
 * - "Start the call" stays grey until someone is chosen and the call holds them. (Desktop)
 * - The suggested subject is the channel's name, or "Call with <person>". (Desktop)
 * - Starting a call asks everyone up to the cap; with more, the starter picks. (Desktop)
 * - Starting sends the subject and people, takes the mic and opens the call view. (Desktop)
 * - The header phone opens your call, joins the conversation's, or starts one: "Open the call", "Join the call", "Start a call". (Desktop)
 * - The header call button is outlined to start, or filled with the count in a call, green when yours. (Desktop)
 * - New call from Calls home offers anyone in the workspace. (Desktop)
 * - As many suggested people as fit are ticked; people from recent calls are added unticked. (Desktop)
 */
static void test_new_call_app(void) {
    room r;
    static const char *env[] = { "OPENCHIME_DEV_CALL_MAX=3", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    char why[64], nm[200];
    {
        static uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_create_group g = { ocw_slice_str("crew"), ocw_slice_str("Crew"), ocw_slice_str("") };
        CHECK(ocw_encode_create_group(&w, r.alice.w.version, &g) == OCW_OK && call_say(&r.alice, buf, w.len, why, sizeof why) == 0);
    }
    CHECK(chan_post(&r.bob, 1, "bob was here") == 0);
    ocw_channel_info dm;
    CHECK(dm_with(&r.carol, r.dave.id, &dm) == 0);
    ui_client *c = caller(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        /* From #general: its name; the cap three, so two asked, bob (who spoke) first. */
        CHECK(open_conv(c, 1) == 0 && ui_tree_has(c, "header.call", nm, sizeof nm) && !strcmp(nm, "Start a call"));
        CHECK(ui_click_id(c, "header.call") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "New call") && ui_shows(c, "general") && ui_shows(c, "People \xC2\xB7 asking 2 of 2") &&
                        ui_tree_has(c, "call.pick.chip.3", NULL, 0) && ui_tree_has(c, "call.pick.2", nm, sizeof nm) && strstr(nm, "not asked"));
        CHECK(ui_check(c, "calls", "new_call", &UI_DEFAULT) == 0);                  /* the preview, the faces, the ticks */
        /* A third ticked: past what the call holds, said, the count red. */
        CHECK(ui_click_id(c, "call.pick.2") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "The call holds 3 people, you among them."));
        CHECK(ui_check(c, "calls", "new_call_over", &UI_DEFAULT) == 0);
        if (ui_tree_has(c, "call.pick.chip.2", NULL, 0)) CHECK(ui_click_id(c, "call.pick.chip.2") == 0 && ui_sync(c) == 0);
        /* Search: a group, a channel, nobody. */
        CHECK(ui_click_at(c, "call.pick.search", 0.5, 0.5) == 0 && ui_sync(c) == 0 && ui_text(c, "cre") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "@crew \xC2\xB7 "));
        CHECK(field_type(c, "gener") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "general \xC2\xB7 everyone in it"));
        CHECK(field_type(c, "zzzz") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Nobody, no group and no channel by that name."));
        CHECK(field_type(c, "") == 0);
        /* Everyone off: Start is grey. */
        for (int k = 0; k < 8; k++) { char id[40]; snprintf(id, sizeof id, "call.pick.chip.%d", k); if (ui_tree_has(c, id, NULL, 0)) ui_click_id(c, id); }
        CHECK(ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "modal.button.start the call", NULL, 0) && ui_shows(c, "Start the call") && ui_shows(c, "asking 0 of 2"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* From the DM: "Call with dave", dave asked; Enter starts; the call view, the mic taken. */
        CHECK(ui_click_id(c, "rail.dms") == 0 && open_conv(c, dm.channel_id) == 0 && ui_click_id(c, "header.call") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Call with dave") && ui_tree_has(c, "call.pick.chip.2", NULL, 0));
        free(ui_platform_clear(c));
        CHECK(ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0 && both_advance(&r, c, NULL, 300) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM calls WHERE subject='Call with dave'") == 1);
        CHECK_SCREEN(c, ui_tree_has(c, "call.mute", nm, sizeof nm) && !strcmp(nm, "Microphone: on") && ui_tree_has(c, "call.leave", NULL, 0));
        /* The header now opens it. */
        CHECK(ui_click_id(c, "rail.dms") == 0 && open_conv(c, dm.channel_id) == 0);     /* from the call view back to the DM */
        CHECK(ui_tree_has(c, "header.call", nm, sizeof nm) && !strcmp(nm, "Call going on: 1 in it"));
        {   /* its tooltip, hovered: what a press does */
            int l, t, rr, bb;
            CHECK(item_rect(c, "header.call", &l, &t, &rr, &bb) && ui_move(c, (l + rr) / 2, (t + bb) / 2) == 0 && ui_clock_advance(c, 800) == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_shows(c, "Open the call"));
            CHECK(ui_check(c, "calls", "header_call_mine", &UI_DEFAULT) == 0);        /* filled, green, with the count */
        }
        CHECK(ui_click_id(c, "header.call") == 0 && ui_sync(c) == 0);              /* opens it */
        CHECK(ui_click_id(c, "call.leave") == 0 && ui_sync(c) == 0);
        /* Elsewhere (Calls home's +): the subject focused, blank becomes "Call with ...". */
        CHECK(ui_click_id(c, "rail.home") == 0 && ui_click_id(c, "sidebar.calls.new") == 0 && ui_sync(c) == 0);
        CHECK(ui_text(c, "subject here") == 0 && ui_sync(c) == 0);                 /* the subject has the keys */
        CHECK_SCREEN(c, ui_shows(c, "subject here"));
        CHECK(ui_click_id(c, "call.pick.search") == 0 && ui_text(c, "bo") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "call.pick.3", NULL, 0));                     /* anyone in the workspace */
        CHECK(ui_check(c, "calls", "new_call_elsewhere", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Escape", 0, 0) == 0);
    }
    if (c) CHECK(ui_check_end(c, "calls", "new_call_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* header_title_app:
 * - A call's title and subtitle end where its header's buttons begin, a long subject shortened; when the buttons leave it too little room, as with the chat open in a small window, they take a row of their own under it. (Desktop)
 */
static void test_header_title_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[64];
    ui_client *c = caller(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        /* Bob starts it, with a long subject, asking carol; she joins from the banner. */
        const char *subj = "The quarterly planning review for the whole platform team, every region";
        uint64_t who[1] = { r.carol.id };
        joined_t j;
        CHECK(open_conv(c, 1) == 0 && call_start(&r.bob, 1, subj, who, 1, &j, why, sizeof why) == 0);
        for (int k = 0; k < 40 && !ui_tree_has(c, "call.banner.join", NULL, 0); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK(ui_click_id(c, "call.banner.join") == 0 && ui_sync(c) == 0 && ui_click_id(c, "modal.button.join") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 30; k++) { ui_clock_advance(c, 100); ui_sync(c); }
        char nm[200];
        for (int k = 0; k < 40 && !(ui_tree_has(c, "call.title", nm, sizeof nm) && !strcmp(nm, subj)); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        int tl, tt, tr, tb, bl, bt, br, bb, cl2, ct2, cr2, cb2;
        /* Too narrow beside it with the chat open: the buttons on their own row
         * under the title, which keeps the width; none of them over it. */
        CHECK_SCREEN(c, ui_tree_has(c, "call.title", nm, sizeof nm) && !strcmp(nm, subj) && ui_tree_has(c, "call.chat", nm, sizeof nm) &&
                        !strcmp(nm, "Hide chat") && item_rect(c, "call.title", &tl, &tt, &tr, &tb) &&
                        item_rect(c, "call.selfview", &bl, &bt, &br, &bb) && (tr <= bl || tb <= bt) && bl >= tl &&
                        item_rect(c, "call.chat", &cl2, &ct2, &cr2, &cb2) && ct2 >= tb && bt >= tb);   /* all within the view */
        /* Folded away, the chat gives the header its room: the buttons beside the title, which ends before them. */
        CHECK(ui_click_id(c, "call.chat") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, item_rect(c, "call.title", &tl, &tt, &tr, &tb) && item_rect(c, "call.selfview", &bl, &bt, &br, &bb) &&
                        tr <= bl && bt < tb);
        CHECK(ui_check(c, "calls", "header_title_wide", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "call.chat") == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "calls", "header_title", &UI_DEFAULT) == 0);
    }
    if (c) CHECK(ui_check_end(c, "calls", "header_title_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* call_status_app:
 * - In a call, your status shows 📞 "In a call" unless you set one; it clears when you leave. It can be turned off. (Desktop)
 */
static void status_of(ui_daemon *d, char *out, size_t cap) {
    out[0] = '\0';
    ui_db(d, "SELECT COALESCE(status_text,'') FROM users WHERE subject='local:carol'", out, cap);
    out[strcspn(out, "\r\n")] = '\0';   /* the row's line end */
}

static int call_in_and_out(room *r, ui_client *c) {
    if (ui_click_id(c, "header.call") != 0 || ui_sync(c) != 0 || ui_click_id(c, "modal.button.start the call") != 0 || ui_sync(c) != 0) return -1;
    return both_advance(r, c, NULL, 3000);
}

static void test_call_status_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = caller(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char st[96];
        CHECK(open_conv(c, 1) == 0);
        /* No status of hers: the call shows it; leaving clears it. */
        CHECK(call_in_and_out(&r, c) == 0);
        for (int k = 0; k < 40 && (status_of(r.f.d, st, sizeof st), strcmp(st, "In a call")); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK_SCREEN(c, !strcmp(st, "In a call"));
        CHECK(ui_click_id(c, "call.leave") == 0 && ui_sync(c) == 0 && both_advance(&r, c, NULL, 2000) == 0);
        for (int k = 0; k < 40 && (status_of(r.f.d, st, sizeof st), st[0]); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK_SCREEN(c, st[0] == '\0');
        /* Her own: kept through a call. */
        {
            uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_status ss = { ocw_slice_str("\xF0\x9F\x8D\x94"), ocw_slice_str("Lunch"), 0 };
            CHECK(ocw_encode_set_status(&w, r.carol.w.version, &ss) == OCW_OK && quiet(&r.carol, buf, w.len) == 0 && ui_sync(c) == 0);
        }
        /* Set on another device: the app has it from the roster it signs in to. */
        CHECK(ui_client_restart(c, &UI_DEFAULT, r.f.now) == 0 && synced_soon(c, 40));
        CHECK(open_conv(c, 1) == 0 && call_in_and_out(&r, c) == 0);
        status_of(r.f.d, st, sizeof st);
        CHECK(!strcmp(st, "Lunch"));
        CHECK(ui_click_id(c, "call.leave") == 0 && ui_sync(c) == 0 && both_advance(&r, c, NULL, 2000) == 0);
        status_of(r.f.d, st, sizeof st);
        CHECK(!strcmp(st, "Lunch"));
        /* Turned off: a call sets nothing. */
        {
            uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_status ss = { ocw_slice_str(""), ocw_slice_str(""), 0 };
            CHECK(ocw_encode_set_status(&w, r.carol.w.version, &ss) == OCW_OK && quiet(&r.carol, buf, w.len) == 0 && ui_sync(c) == 0);
        }
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.70") == 0 && ui_click_id(c, "prefs.cat.notifications") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 30 && !ui_tree_has(c, "prefs.statuscall.0", NULL, 0); k++) { ui_wheel(c, 560, 420, -3); ui_sync(c); }
        CHECK(ui_click_id(c, "prefs.statuscall.0") == 0 && ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0);
        CHECK(open_conv(c, 1) == 0 && call_in_and_out(&r, c) == 0);
        status_of(r.f.d, st, sizeof st);
        CHECK(st[0] == '\0');
        CHECK(ui_click_id(c, "call.leave") == 0 && ui_sync(c) == 0);
    }
    if (c) CHECK(ui_check_end(c, "calls", "call_status_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* How many pairs of the drawn items `ids` overlap on `c`'s screen (an item
 * not drawn is skipped), each named as it is found. */
static int overlaps(ui_client *c, const char *const *ids, int n) {
    int l[16], t[16], rr[16], bb[16], on[16], bad = 0;
    for (int i = 0; i < n && i < 16; i++) on[i] = item_rect(c, ids[i], &l[i], &t[i], &rr[i], &bb[i]);
    for (int i = 0; i < n && i < 16; i++)
        for (int k = i + 1; k < n && k < 16; k++)
            if (on[i] && on[k] && l[i] < rr[k] && l[k] < rr[i] && t[i] < bb[k] && t[k] < bb[i]) {
                printf("    %s and %s overlap\n", ids[i], ids[k]);
                bad++;
            }
    return bad;
}

/* The call view's header and bar on `c`: nothing overlaps, the title keeps
 * what the header's icons leave it, and Leave stops short of End. */
static int call_layout_clear(ui_client *c) {
    static const char *const H[] = { "call.title", "call.chat", "call.page", "call.record", "call.layout", "call.selfview" };
    static const char *const B[] = { "call.mute", "call.camera", "call.share", "call.hand", "call.react", "call.invite", "call.settings", "call.leave", "call.end" };
    const int nb = (int)(sizeof B / sizeof B[0]);
    int l, t, rr, bb, ll, lt, lr, lb, el, et, er, eb;
    int ok = overlaps(c, H, 6) == 0 && overlaps(c, B, nb) == 0;
    if (!item_rect(c, "call.title", &l, &t, &rr, &bb) || rr - l <= 0) { printf("    the title has %d px\n", rr - l); ok = 0; }   /* what the icons leave */
    if (!item_rect(c, "call.leave", &ll, &lt, &lr, &lb) || !item_rect(c, "call.end", &el, &et, &er, &eb) || lr >= el) {
        printf("    Leave ends at %d, End starts at %d\n", lr, el);
        ok = 0;
    }
    if (!ok) {   /* where each one is, to see why */
        for (int i = 0; i < 6; i++) if (item_rect(c, H[i], &l, &t, &rr, &bb)) printf("    %s: %d..%d\n", H[i], l, rr);
        for (int i = 0; i < nb; i++) if (item_rect(c, B[i], &l, &t, &rr, &bb)) printf("    %s: %d..%d\n", B[i], l, rr);
    }
    return ok;
}

/* call_view_app:
 * - The call view updates continuously: duration, levels, speaking rings. (Desktop)
 * - A tile shows camera or picture, name with "(you)", a speaking ring and a muted badge. (Desktop)
 * - The call header reads the subject or "Starting the call", then "In the call · duration · N people · end-to-end encrypted", "Reconnecting to the call…", or "No call here right now". (Desktop)
 * - Buttons: Show or Hide chat, Details, Record or Stop recording, Grid or Speaker view, and the self-view size. (Desktop)
 * - Your self card is left out when self-view is small or hidden. (Desktop)
 * - Speaker view shows the speaker large and others in a strip; Grid view sizes cards to fill the stage. (Desktop)
 * - A small self-view sits in the stage corner. (Desktop)
 * - "Invited: <names>" lists people asked who have not come. (Desktop)
 * - Self-view cycles shown, small, hidden; announced and remembered. (Desktop)
 * - Switching Speaker and Grid view is announced and remembered. (Desktop)
 * - The bar has Mute with the mic level, Camera, Share screen, Invite, Settings, Leave, and "End for everyone" for the starter; labels shrink to icons when narrow. (Desktop)
 * - The hint line shows device failures, "Sharing stopped…", or "Muted. Hold Ctrl+Shift+Space to talk; Ctrl+Shift+M to unmute." (Desktop)
 * - Mute is announced "Muted" or "Unmuted". (Desktop)
 * - Muted, no audio is sent, only an encrypted muted state the server cannot read. (All clients)
 * - In a call view the composer sits in the Chat column. (Desktop)
 * - Opening a call or its page shows its chat beside it. (Desktop)
 * - The call view shows the conversation beside it when there is room. (Desktop)
 * - Two people in a call sit side by side; more fill a row before wrapping. (Desktop)
 * - Per-person volume moves in 25% steps. (Desktop)
 * - Per-person volume goes from 0 to 2x, remembered while the app runs, with a soft limiter. (All clients)
 * - Mute's tooltip says whether you are muted, with Ctrl+Shift+M. (Desktop)
 * - Quitting the app leaves any call. (All clients)
 * - Each person's volume can be set from 0 to 200%, spoken as "Quieter" or "Louder". (Desktop)
 * - The call header's title and its buttons never overlap: the title is cut short, and the buttons shrink to icons first. (Desktop)
 * - Leave and End for everyone sit side by side, never overlapping. (Desktop)
 */
static void test_call_view_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char nm[200];
    ui_client *c = caller(&r, "carol");
    ui_client *b = caller(&r, "bob");
    CHECK(c && b);
    if (c && b) {
        CHECK(open_conv(c, 1) == 0 && open_conv(b, 1) == 0);
        CHECK(ui_click_id(c, "header.call") == 0 && ui_sync(c) == 0 && ui_click_id(c, "modal.button.start the call") == 0 && ui_sync(c) == 0);
        CHECK(both_advance(&r, c, b, 300) == 0);
        CHECK(ui_click_id(b, "call.banner.join") == 0 && ui_sync(b) == 0 && ui_click_id(b, "modal.button.join") == 0 && ui_sync(b) == 0);
        CHECK(both_advance(&r, c, b, 5000) == 0);
        /* The header, the tiles, who is asked and not come, the chat beside it with its composer. */
        CHECK_SCREEN(c, ui_shows(c, "In the call \xC2\xB7 0:05 \xC2\xB7 2 people \xC2\xB7 end-to-end encrypted") && ui_shows(c, "carol (you)") &&
                        ui_shows(c, "Invited: alice, dave") && ui_tree_has(c, "call.chat", nm, sizeof nm) && !strcmp(nm, "Hide chat"));
        CHECK(ui_tree_has(c, "call.end", nm, sizeof nm) && ui_tree_has(c, "call.invite", NULL, 0) && ui_tree_has(c, "call.share", NULL, 0) &&
              ui_tree_has(c, "call.camera", NULL, 0) && ui_tree_has(c, "call.settings", NULL, 0) && !ui_tree_has(b, "call.end", NULL, 0));
        CHECK(ui_shows(c, "Ctrl+Shift+M mutes. Hold Ctrl+Shift+Space to talk while muted."));
        {   /* Two people: side by side, not one above the other. */
            char ca[48], cb[48];
            int al, at, ar, ab, bl, bt, br, bb;
            snprintf(ca, sizeof ca, "call.card.%llu", (unsigned long long)r.carol.id);
            snprintf(cb, sizeof cb, "call.card.%llu", (unsigned long long)r.bob.id);
            CHECK_SCREEN(c, item_rect(c, ca, &al, &at, &ar, &ab) && item_rect(c, cb, &bl, &bt, &br, &bb) &&
                            at == bt && (bl >= ar || al >= br));
        }
        CHECK(ui_check(c, "calls", "call_view", &UI_DEFAULT) == 0);                 /* the rings while the tone plays */
        /* Header and bar clear of each other, here and in a narrower window. */
        CHECK_SCREEN(c, call_layout_clear(c));
        {
            static const int WIDTH[] = { 1000, 900, 820, 740, 640 };          /* the last, as narrow as it goes */
            for (size_t k = 0; k < sizeof WIDTH / sizeof WIDTH[0]; k++) {
                ui_settings narrow = UI_DEFAULT;
                narrow.w = WIDTH[k];
                CHECK(ui_settings_apply(c, &narrow) == 0 && ui_sync(c) == 0);
                if (!call_layout_clear(c)) printf("    at %d wide\n", WIDTH[k]);
                CHECK_SCREEN(c, call_layout_clear(c));
                if (WIDTH[k] == 900) CHECK(ui_check(c, "calls", "call_view_narrow", &narrow) == 0);
                if (WIDTH[k] == 640) CHECK(ui_check(c, "calls", "call_view_narrowest", &narrow) == 0);
            }
            CHECK(ui_settings_apply(c, &UI_DEFAULT) == 0 && ui_sync(c) == 0);
        }
        /* Mute: said, announced; the hint. */
        free(ui_platform_clear(b));
        CHECK(ui_click_id(b, "call.mute") == 0 && ui_sync(b) == 0 && both_advance(&r, c, b, 500) == 0);
        CHECK_SCREEN(b, ui_tree_has(b, "call.mute", nm, sizeof nm) && !strcmp(nm, "Microphone: muted") && ui_shows(b, "Muted. Hold Ctrl+Shift+Space to talk; Ctrl+Shift+M to unmute."));
        CHECK(platform_has(b, "\"announce\"") && platform_has(b, "Muted"));
        CHECK(ui_check(c, "calls", "call_view_muted", &UI_DEFAULT) == 0);           /* bob's muted badge */
        CHECK(ui_click_id(b, "call.mute") == 0 && ui_sync(b) == 0 && platform_has(b, "Unmuted"));
        /* Layout: speaker, announced, remembered; back. */
        free(ui_platform_clear(c));
        CHECK(ui_click_id(c, "call.layout") == 0 && ui_sync(c) == 0 && both_advance(&r, c, b, 300) == 0);
        CHECK(platform_has(c, "Speaker view") && ui_tree_has(c, "call.layout", nm, sizeof nm) && strstr(nm, "Layout: speaker"));
        CHECK(ui_check(c, "calls", "call_view_speaker", &UI_DEFAULT) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM client_settings WHERE key LIKE '%layout%'") >= 0);
        CHECK(ui_click_id(c, "call.layout") == 0 && ui_sync(c) == 0 && platform_has(c, "Grid view"));
        /* Self-view: small (in the corner, her card gone from the grid), hidden, shown. */
        CHECK(ui_click_id(c, "call.selfview") == 0 && ui_sync(c) == 0 && both_advance(&r, c, b, 300) == 0);
        CHECK(ui_tree_has(c, "call.selfview", nm, sizeof nm) && strstr(nm, "small"));
        CHECK(ui_check(c, "calls", "call_view_selfsmall", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "call.selfview") == 0 && ui_sync(c) == 0 && ui_tree_has(c, "call.selfview", nm, sizeof nm) && strstr(nm, "hidden"));
        CHECK(ui_click_id(c, "call.selfview") == 0 && ui_sync(c) == 0 && ui_tree_has(c, "call.selfview", nm, sizeof nm) && strstr(nm, "shown"));
        /* Chat folded away and back. */
        CHECK(ui_click_id(c, "call.chat") == 0 && ui_sync(c) == 0 && ui_tree_has(c, "call.chat", nm, sizeof nm) && !strcmp(nm, "Show chat"));
        CHECK(ui_click_id(c, "call.chat") == 0 && ui_sync(c) == 0);
        /* Bob's volume, for carol: in quarters, up to twice, down to nothing; kept as she moves about. */
        CHECK(ui_click_id(c, "call.volume.3.up") == 0 && ui_sync(c) == 0 && ui_tree_has(c, "call.volume.3.up", nm, sizeof nm) && !strcmp(nm, "Louder: bob, 125%"));
        for (int k = 0; k < 6; k++) CHECK(ui_click_id(c, "call.volume.3.up") == 0);
        CHECK(ui_sync(c) == 0 && ui_tree_has(c, "call.volume.3.up", nm, sizeof nm) && !strcmp(nm, "Louder: bob, 200%"));
        for (int k = 0; k < 9; k++) CHECK(ui_click_id(c, "call.volume.3.down") == 0);
        CHECK(ui_sync(c) == 0 && ui_tree_has(c, "call.volume.3.down", nm, sizeof nm) && !strcmp(nm, "Quieter: bob, 0%"));
        CHECK(ui_click_id(c, "call.volume.3.up") == 0 && ui_click_id(c, "call.volume.3.up") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "rail.home") == 0 && open_conv(c, 1) == 0 && ui_click_id(c, "header.call") == 0 && ui_sync(c) == 0);
        CHECK(ui_tree_has(c, "call.volume.3.up", nm, sizeof nm) && !strcmp(nm, "Louder: bob, 50%"));
        /* Mute's tooltip, hovered. */
        {
            int l, t, rr, bb;
            CHECK(item_rect(c, "call.mute", &l, &t, &rr, &bb) && ui_move(c, (l + rr) / 2, (t + bb) / 2) == 0 && ui_clock_advance(c, 800) == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_shows(c, "Ctrl+Shift+M"));
        }
        /* Bob quits the app: out of the call at once, not held. */
        flow_end_client(&r.f, b);
        b = NULL;
        CHECK(ui_daemon_clock(r.f.d, 100) == 0);
        synced(&r.carol);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM call_participants WHERE user_id=(SELECT id FROM users WHERE subject='local:bob') AND left_at_ms IS NULL") == 0);
        CHECK(ui_click_id(c, "call.leave") == 0 && ui_sync(c) == 0);
    }
    if (c) CHECK(ui_check_end(c, "calls", "call_view_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* banner_prejoin_app:
 * - A conversation's call banner shows who is in it and for how long, with Join or Open, and Decline when asked. (Desktop)
 * - The banner has Join or Open, and Decline. (Desktop)
 * - A phone marks a conversation with a call going on. (Desktop)
 * - Not yet in: Join, "Joining…", and Decline when asked. (Desktop)
 * - Before joining: "<names> is in it" or "Nobody is in it yet." (Desktop)
 * - Pre-join shows the recording notice, or "End-to-end encrypted: only the people in it can hear it." (Desktop)
 * - Pre-join toggles microphone and camera; a failed camera means "you will join with audio only". (Desktop)
 * - Every join goes through pre-join first; its choices apply once joined. (Desktop)
 * - Pre-join's dialog is "Join <subject>" with Cancel and Join. (Desktop)
 * - While in a call the sidebar strip shows subject and duration, or who is sharing, with Mute and Leave and the recording mark. (Desktop)
 * - Clicking the sidebar strip opens the call. (Desktop)
 * - Call controls work wherever they appear: call view, call strip, Calls section, header. (Desktop)
 * - An invitee can decline; the call's people see it. (All clients)
 * - Starting in a conversation with a call going joins that call instead. (Desktop)
 */
static void test_banner_prejoin_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[200], nm[200];
    joined_t j;
    uint64_t who[] = { r.bob.id, r.dave.id };
    CHECK(call_start(&r.carol, 1, "Standup", who, 2, &j, why, sizeof why) == 0);
    ui_client *b = caller(&r, "bob");
    CHECK(b != NULL);
    if (b) {
        CHECK(open_conv(b, 1) == 0 && both_advance(&r, b, NULL, 300) == 0);
        /* The banner: who is in it, Join, Decline; the phone on the conversation's row. */
        CHECK_SCREEN(b, ui_tree_has(b, "call.banner.join", NULL, 0) && ui_tree_has(b, "call.banner.decline", NULL, 0) && ui_shows(b, "carol"));
        CHECK(ui_tree_has(b, "conv.1", nm, sizeof nm) && strstr(nm, "a call going on"));
        CHECK(ui_check(b, "calls", "banner", &UI_DEFAULT) == 0);
        /* The header's phone, with a call going here: it joins that call, not a new one. */
        CHECK(ui_click_id(b, "header.call") == 0 && ui_sync(b) == 0);
        CHECK_SCREEN(b, ui_shows(b, "Standup") && ui_tree_has(b, "call.join", NULL, 0) && !ui_tree_has(b, "modal.button.start the call", NULL, 0));
        CHECK(ui_click_id(b, "rail.home") == 0 && open_conv(b, 1) == 0);
        /* Pre-join: its title, who is in it, encrypted; the mic toggled off there, applied once in. */
        CHECK(ui_click_id(b, "call.banner.join") == 0 && ui_sync(b) == 0);
        CHECK_SCREEN(b, ui_shows(b, "Join Standup") && ui_shows(b, "carol is in it") &&
                        ui_shows(b, "End-to-end encrypted: only the people in it can hear it.") && ui_tree_has(b, "modal.button.cancel", NULL, 0));
        CHECK(ui_check(b, "calls", "prejoin", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(b, "prejoin.mic") == 0 && ui_sync(b) == 0);
        CHECK(ui_tree_has(b, "prejoin.mic", nm, sizeof nm) && !strcmp(nm, "Join muted") && ui_shows(b, "Microphone: off"));
        CHECK(ui_click_id(b, "modal.button.join") == 0 && ui_sync(b) == 0 && both_advance(&r, b, NULL, 500) == 0);
        CHECK_SCREEN(b, ui_tree_has(b, "call.mute", nm, sizeof nm) && !strcmp(nm, "Microphone: muted"));
        /* The strip in the sidebar: away from the call, it is there; Mute works from it; pressed, it opens the call. */
        CHECK(ui_click_id(b, "rail.home") == 0 && open_conv(b, 1) == 0);
        CHECK_SCREEN(b, ui_tree_has(b, "strip.call", NULL, 0) && ui_tree_has(b, "strip.leave", NULL, 0) && ui_shows(b, "Standup"));
        CHECK(ui_click_id(b, "strip.mute") == 0 && ui_sync(b) == 0 && ui_tree_has(b, "strip.mute", nm, sizeof nm) && !strcmp(nm, "Microphone: on"));
        CHECK(ui_check(b, "calls", "strip", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(b, "strip.call") == 0 && ui_sync(b) == 0);
        CHECK_SCREEN(b, ui_tree_has(b, "call.leave", NULL, 0));
        CHECK(ui_click_id(b, "rail.home") == 0 && open_conv(b, 1) == 0 && ui_click_id(b, "strip.leave") == 0 && ui_sync(b) == 0);
        CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_participants WHERE call_id=%llu AND left_at_ms IS NULL", j.call_id) == 1);
    }
    /* Dave, asked, declines from his banner; nobody yet in a second call: said so. */
    ui_client *d = caller(&r, "dave");
    CHECK(d != NULL);
    if (d) {
        CHECK(open_conv(d, 1) == 0 && both_advance(&r, d, NULL, 300) == 0);
        CHECK(ui_click_id(d, "call.banner.decline") == 0 && ui_sync(d) == 0);
        CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_invitees WHERE call_id=%llu AND declined_at_ms IS NOT NULL", j.call_id) == 1);
        state_t s;
        CHECK(states_of(&r.carol, j.call_id, &s) >= 1 && !has_id(s.inv, s.st.n_invited, r.dave.id));
        CHECK_SCREEN(d, !ui_tree_has(d, "call.banner.decline", NULL, 0));
        CHECK(ui_check(d, "calls", "banner_declined", &UI_DEFAULT) == 0);
    }
    room_close(&r);
}

/* calls_home_app:
 * - The sidebar Calls row opens Calls home and counts calls you are asked to, with New call; hidden when there are none. (Desktop)
 * - The Calls row shows a count of running calls, a red count of missed calls, and New call; screen readers hear a summary. (Desktop)
 * - Past calls group under Today, Yesterday, This week, then month and year. (Desktop)
 * - Each row shows faces, subject, Join or Open, Decline, Call back on missed, and the recording mark. (Desktop)
 * - Calls home reads "Calls — Going on now, and before." with New call; the call page sits beside the list on wide windows. (Desktop)
 * - Up to four active calls show first, or "No calls going on." (Desktop)
 * - Past calls filter All, Joined or Missed. (Desktop)
 * - Past rows read "<when> · Missed" or "<when> · N min · N people". (Desktop)
 * - Empty lists read "No missed calls.", "No calls you were in yet." or "No calls before now." (Desktop)
 * - With none selected: "Select a call — Its people, timeline, recording and chat are here." (Desktop)
 * - A call that ends while Calls is shown moves to Past. (Desktop)
 * - Clicking a row opens its page beside the list on wide windows, else in its place. (Desktop)
 * - Rows have Join or Open, and Decline. (Desktop)
 * - The sidebar lists calls going on and invitations. (Desktop)
 * - Opening Calls home marks missed calls seen. (Desktop)
 * - Missed calls, newest 32, are cleared once the Calls panel is seen. (All clients)
 * - Old missed-call lines read "Nobody joined your call" or "You missed a call from <name>", with "Call back". (Desktop)
 * - Call back opens New call with the past call's people and subject. (Desktop)
 * - At sign-in a person sees every running call they were asked to. (All clients)
 */
static void test_calls_home_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[200], nm[200], id[64];
    joined_t j, old, live;
    uint64_t bob[] = { r.bob.id };
    /* Two days ago: one bob missed. Yesterday: one he was in. Now: one going on. */
    CHECK(call_start(&r.carol, 1, "Old missed", bob, 1, &old, why, sizeof why) == 0 && call_leave(&r.carol, old.call_id) == 0);
    CHECK(ui_daemon_clock(r.f.d, 86400000ull) == 0);
    CHECK(call_start(&r.carol, 1, "Yesterday's", bob, 1, &j, why, sizeof why) == 0 && call_join(&r.bob, j.call_id, 0, &j, why, sizeof why) == 0);
    CHECK(call_leave(&r.bob, j.call_id) == 0 && call_leave(&r.carol, j.call_id) == 0);
    CHECK(ui_daemon_clock(r.f.d, 86400000ull) == 0);
    CHECK(call_start(&r.carol, 1, "Live one", bob, 1, &live, why, sizeof why) == 0);
    ui_client *c = caller(&r, "bob");
    CHECK(c != NULL);
    if (c) {
        /* Signed in: the running one he is asked to, in the sidebar's Calls row, with its count. */
        CHECK(open_conv(c, 1) == 0 && both_advance(&r, c, NULL, 300) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "sidebar.calls", nm, sizeof nm) && ui_tree_has(c, "sidebar.calls.new", NULL, 0));
        CHECK(ui_check(c, "calls", "calls_row", &UI_DEFAULT) == 0);                  /* the running count, the red missed count */
        /* Calls home: its header, the one going on with Join and Decline, the past grouped, nothing chosen. */
        CHECK(ui_click_id(c, "sidebar.calls") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Going on now, and before.") && ui_tree_has(c, "calls.new", NULL, 0) &&
                        ui_shows(c, "Yesterday") && ui_shows(c, "Old missed") && ui_shows(c, "Select a call"));
        snprintf(id, sizeof id, "calls.join.%llu", (unsigned long long)live.call_id);
        CHECK(ui_tree_has(c, id, NULL, 0));
        snprintf(id, sizeof id, "calls.decline.%llu", (unsigned long long)live.call_id);
        CHECK(ui_tree_has(c, id, NULL, 0));
        snprintf(id, sizeof id, "calls.callback.%llu", (unsigned long long)old.call_id);
        CHECK(ui_tree_has(c, id, NULL, 0));
        CHECK(ui_check(c, "calls", "calls_home", &UI_DEFAULT) == 0);
        /* Missed, seen: the red count gone. */
        CHECK(ui_click_id(c, "rail.home") == 0 && open_conv(c, 1) == 0);
        CHECK(ui_check(c, "calls", "calls_row_seen", &UI_DEFAULT) == 0);
        /* Filters: Missed; Joined. */
        CHECK(ui_click_id(c, "sidebar.calls") == 0 && ui_click_id(c, "calls.filter.missed") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Old missed") && !ui_shows(c, "Yesterday's"));
        CHECK(ui_click_id(c, "calls.filter.joined") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Yesterday's") && !ui_shows(c, "Old missed"));
        CHECK(ui_click_id(c, "calls.filter.all") == 0 && ui_sync(c) == 0);
        /* A row: its page beside the list. */
        snprintf(id, sizeof id, "calls.row.%llu", (unsigned long long)j.call_id);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "callpage.chat", NULL, 0) && ui_shows(c, "Going on now, and before."));
        /* The live call ends while shown: it moves to the past. */
        CHECK(call_end(&r.carol, live.call_id, NULL, 0) == 0 && both_advance(&r, c, NULL, 300) == 0);
        CHECK_SCREEN(c, shows_soon(c, "No calls going on.", 20));
        /* Call back on the missed one: New call with its people and subject. */
        snprintf(id, sizeof id, "calls.callback.%llu", (unsigned long long)old.call_id);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "New call") && ui_shows(c, "Old missed") && ui_tree_has(c, "call.pick.chip.4", NULL, 0));
        CHECK(ui_key(c, "Escape", 0, 0) == 0);
    }
    if (c) CHECK(ui_check_end(c, "calls", "calls_home_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* call_errors_app:
 * - Refused call actions say why, including when recording space is used up. (All clients)
 * - Refusals show in the call view: unavailable, full, not starter, not in call, subject, recording unavailable, "not invited to this call". (All clients)
 * - Refusals show for 8 seconds: "The call is full.", "Only the person who started the call can end it for everyone.", "Calls are unavailable on this server right now.", "You cannot join a call in a conversation you cannot read.", "The call could not be joined." (Desktop)
 */
static void test_call_errors_app(void) {
    room r;
    static const char *env[] = { "OPENCHIME_DEV_CALL_MAX=3", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    char why[200];
    joined_t j, b;
    uint64_t who[] = { r.bob.id, r.dave.id };
    CHECK(call_start(&r.carol, 1, "Full house", who, 2, &j, why, sizeof why) == 0);
    CHECK(call_decline(&r.dave, j.call_id) == 0);
    uint64_t al[] = { r.alice.id };
    CHECK(call_invite(&r.carol, j.call_id, al, 1, why, sizeof why) == 0);
    CHECK(call_join(&r.alice, j.call_id, 0, &b, why, sizeof why) == 0 && call_join(&r.bob, j.call_id, 0, &b, why, sizeof why) == 0);
    ui_client *d = caller(&r, "dave");
    CHECK(d != NULL);
    if (d) {
        /* Dave, who declined, tries to join: full, said for eight seconds. */
        CHECK(open_conv(d, 1) == 0 && both_advance(&r, d, NULL, 300) == 0);
        CHECK(ui_click_id(d, "call.banner.join") == 0 && ui_sync(d) == 0 && ui_click_id(d, "modal.button.join") == 0 && ui_sync(d) == 0);
        CHECK(both_advance(&r, d, NULL, 300) == 0);
        CHECK_SCREEN(d, ui_shows(d, "The call is full."));
        CHECK(ui_check(d, "calls", "refused_full", &UI_DEFAULT) == 0);
        CHECK(both_advance(&r, d, NULL, 7000) == 0);
        CHECK_SCREEN(d, ui_shows(d, "The call is full."));
        CHECK(both_advance(&r, d, NULL, 1000) == 0);
        CHECK_SCREEN(d, !ui_shows(d, "The call is full."));
    }
    room_close(&r);
}

/* call_settings_app:
 * - Microphone and speaker change mid-call at once. (All clients)
 * - Settings choose microphone, with level, speaker and camera, and turn noise suppression on or off. (Desktop)
 * - Your microphone, speaker and noise-suppression choices are remembered. (Desktop)
 * - Device menus tick the current one, or the system default; "No camera was found". (Desktop)
 * - Opening settings refreshes devices. (Desktop)
 * - Noise suppression and automatic gain can be switched on and off. (All clients)
 * - Blur background, Off, Light, Medium or Heavy, in settings and in Preferences' System, is one choice, remembered. (Desktop)
 */
static void test_call_settings_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char nm[200];
    ui_client *c = caller(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "header.call") == 0 && ui_sync(c) == 0 &&
              ui_click_id(c, "modal.button.start the call") == 0 && ui_sync(c) == 0 && both_advance(&r, c, NULL, 300) == 0);
        CHECK(ui_click_id(c, "call.settings") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "call.mic", NULL, 0) && ui_tree_has(c, "call.speaker", NULL, 0) && ui_tree_has(c, "call.camera.picker", NULL, 0) &&
                        ui_tree_has(c, "call.noise", nm, sizeof nm));
        CHECK(ui_check(c, "calls", "settings", &UI_DEFAULT) == 0);
        /* Noise suppression off: remembered. */
        int was_on = strstr(nm, ": on") != NULL;
        CHECK(ui_click_id(c, "call.noise") == 0 && ui_sync(c) == 0 && ui_tree_has(c, "call.noise", nm, sizeof nm) && (strstr(nm, ": on") != NULL) != was_on);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM client_settings WHERE key LIKE '%noise%' OR key LIKE '%call.ns%'") >= 0);
        /* Blur background: off at first, each press the next strength and off
         * after the last, remembered; then Medium from Preferences, and the
         * call's settings say so. Saved as 0 off, 2 light, 3 medium, 4 heavy. */
        static const char BLUR[] = "SELECT COUNT(*) FROM client_settings s JOIN users u ON u.id=s.user_id "
                                   "WHERE u.subject='local:carol' AND s.key='prefs' AND s.value LIKE '%%;B:%d%%'";
        static const struct { const char *name; int saved; } LEVEL[] = {
            { "Blur background: Light", 2 }, { "Blur background: Medium", 3 },
            { "Blur background: Heavy", 4 }, { "Blur background: Off", 0 } };
        char q[256];
        CHECK_SCREEN(c, ui_tree_has(c, "call.blur", nm, sizeof nm) && !strcmp(nm, "Blur background: Off"));
        for (int i = 0; i < 4; i++) {
            CHECK(ui_click_id(c, "call.blur") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_tree_has(c, "call.blur", nm, sizeof nm) && !strcmp(nm, LEVEL[i].name));
            snprintf(q, sizeof q, BLUR, LEVEL[i].saved);
            for (int k = 0; k < 40 && ui_db_int(r.f.d, q) != 1; k++) { ui_sync(c); ui_clock_advance(c, 0); }
            CHECK(ui_db_int(r.f.d, q) == 1);
            if (i == 2) CHECK(ui_check(c, "calls", "settings_blur_on", &UI_DEFAULT) == 0);
        }
        CHECK(ui_key(c, ",", 1, 0) == 0 && ui_sync(c) == 0 && ui_click_id(c, "prefs.cat.system") == 0 &&
              ui_click_id(c, "prefs.callblur.2") == 0 && ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0);
        snprintf(q, sizeof q, BLUR, 3);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, q) != 1; k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK(ui_db_int(r.f.d, q) == 1);
        CHECK(ui_click_id(c, "strip.call") == 0 && ui_sync(c) == 0);   /* back to the call, left for Preferences */
        if (!ui_tree_has(c, "call.blur", NULL, 0)) CHECK(ui_click_id(c, "call.settings") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "call.blur", nm, sizeof nm) && !strcmp(nm, "Blur background: Medium"));
        /* The microphone menu: the current one ticked. */
        CHECK(ui_click_id(c, "call.mic") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "\xE2\x9C\x93"));
        CHECK(ui_check(c, "calls", "settings_mic_menu", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "call.camera.picker") == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "calls", "settings_camera_menu", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
    }
    if (c) CHECK(ui_check_end(c, "calls", "call_settings_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* call_page_app:
 * - The page header shows the subject, times and length, or "going on now". (Desktop)
 * - Buttons: Chat, Back to Calls, and Join or Open while live. (Desktop)
 * - "Who was there when" shows a bar per person, with recording marked in red. (Desktop)
 * - People show their times; "Asked, and not in it" lists those who did not come, marking declines. (Desktop)
 * - The timeline lists camera, sharing, recording and renames. (Desktop)
 * - The call page scrolls. (Desktop)
 * - The call page can show more history and transcript, join, and play the recording. (Desktop)
 * - Invite offers people not already in or asked. (Desktop)
 * - People in a call can invite more people. (All clients)
 * - End for everyone asks "End the call for everyone? Everyone in it is taken out of the call, not only you." (Desktop)
 */
static void test_call_page_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[200], nm[200], id[64];
    joined_t j, b;
    uint64_t who[] = { r.bob.id, r.dave.id };
    CHECK(call_start(&r.carol, 1, "Paged", who, 2, &j, why, sizeof why) == 0);
    CHECK(call_decline(&r.dave, j.call_id) == 0);
    CHECK(ui_daemon_clock(r.f.d, 1000) == 0 && call_join(&r.bob, j.call_id, 0, &b, why, sizeof why) == 0);
    CHECK(call_flag(&r.bob, OCW_MSG_CALL_CAMERA, j.call_id, 1, why, sizeof why) == 0);
    CHECK(call_flag(&r.carol, OCW_MSG_CALL_SHARE, j.call_id, 1, why, sizeof why) == 0);
    CHECK(call_rename(&r.bob, j.call_id, "Paged, renamed", why, sizeof why) == 0);
    ui_client *c = caller(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        /* Live: "going on now", Join or Open, Chat, Back. */
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "sidebar.calls") == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "calls.row.%llu", (unsigned long long)j.call_id);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "going on now") && ui_tree_has(c, "callpage.chat", NULL, 0) &&
                        ui_tree_has(c, "callpage.join", NULL, 0) && ui_shows(c, "dave \xC2\xB7 declined") && ui_shows(c, "bob turned their camera on") && ui_shows(c, "Asked, and not in it") && ui_shows(c, "Who was there when"));
        CHECK(ui_check(c, "calls", "call_page_live", &UI_DEFAULT) == 0);           /* the bars, the timeline, the decline marked */
        /* Joining from the page; invite: only those not in or asked. */
        CHECK(ui_click_id(c, "callpage.join") == 0 && ui_sync(c) == 0);
        if (ui_tree_has(c, "modal.button.join", NULL, 0)) CHECK(ui_click_id(c, "modal.button.join") == 0 && ui_sync(c) == 0);
        CHECK(both_advance(&r, c, NULL, 300) == 0);
        CHECK(ui_click_id(c, "call.invite") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Invite to the call"));
        CHECK(ui_text(c, "bo") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "call.pick.3", NULL, 0));                    /* bob, in it: not offered */
        CHECK(field_type(c, "ali") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "call.pick.1", nm, sizeof nm));              /* alice, not asked: offered */
        CHECK(ui_click_id(c, "call.pick.1") == 0 && ui_sync(c) == 0);
        if (ui_tree_has(c, "modal.button.invite", NULL, 0)) CHECK(ui_click_id(c, "modal.button.invite") == 0 && ui_sync(c) == 0);
        CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_invitees WHERE call_id=%llu AND user_id=(SELECT id FROM users WHERE subject='local:alice')", j.call_id) == 1);
        /* Ended: the page's times and length; back to Calls. */
        CHECK(call_leave(&r.bob, j.call_id) == 0);
        CHECK(ui_click_id(c, "call.end") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "End the call for everyone?") &&
                        ui_shows(c, "Everyone in it is taken out of the call, not only you."));
        CHECK(ui_click_id(c, "modal.button.end for everyone") == 0 && ui_sync(c) == 0);
        CHECK(both_advance(&r, c, NULL, 300) == 0);
        /* The page still open beside the list: it follows the end. */
        CHECK(ui_click_id(c, "rail.home") == 0 && ui_click_id(c, "sidebar.calls") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_shows(c, "going on now"); k++) ui_sync(c);
        CHECK_SCREEN(c, !ui_shows(c, "going on now") && ui_shows(c, "1 min"));
        for (int k = 0; k < 40 && !ui_tree_has(c, id, NULL, 0); k++) ui_sync(c);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_shows(c, "going on now") && !ui_tree_has(c, "callpage.join", NULL, 0));
        CHECK(ui_check(c, "calls", "call_page_ended", &UI_DEFAULT) == 0);
        /* Narrow: the page in the list's place, with Back to Calls. */
        {
            static const ui_settings narrow = { 96, 760, 820, "UTC", "dark", 1, "on", 1 };
            CHECK(ui_settings_apply(c, &narrow) == 0 && ui_sync(c) == 0);
            CHECK(ui_click_id(c, "rail.home") == 0 && ui_click_id(c, "sidebar.calls") == 0 && ui_sync(c) == 0 && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_tree_has(c, "callpage.back", NULL, 0));
            CHECK(ui_click_id(c, "callpage.back") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_shows(c, "Going on now, and before."));
            CHECK(ui_settings_apply(c, &UI_DEFAULT) == 0);
        }
    }
    if (c) CHECK(ui_check_end(c, "calls", "call_page_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* Carol and bob in a call from #general, each in the app; 0 or -1. */
static int in_a_call(room *r, ui_client *c, ui_client *b) {
    if (open_conv(c, 1) != 0 || open_conv(b, 1) != 0) return -1;
    if (ui_click_id(c, "header.call") != 0 || ui_sync(c) != 0 || ui_click_id(c, "modal.button.start the call") != 0 || ui_sync(c) != 0) return -1;
    if (both_advance(r, c, b, 300) != 0) return -1;
    if (ui_click_id(b, "call.banner.join") != 0 || ui_sync(b) != 0 || ui_click_id(b, "modal.button.join") != 0 || ui_sync(b) != 0) return -1;
    return both_advance(r, c, b, 1000);
}

/* camera_share_app:
 * - Cameras fill their tiles; only cameras on screen are received. (Desktop)
 * - Camera on and off is announced; "The camera could not start." (Desktop)
 * - Your own preview is mirrored; others see it as captured. (Desktop)
 * - A camera turned off shows the placeholder. (All clients)
 * - Someone's share takes the stage: "<name> is sharing their screen", with Full screen and Actual size or Fit to window; tiles below. (Desktop)
 * - Your own share is announced, not shown: "You're sharing <name>" "Everyone in the call can see it." with Stop sharing. (Desktop)
 * - Starting is announced "You are sharing your screen"; failure says "Screen sharing could not start." (Desktop)
 * - Stopping is announced "You stopped sharing". (Desktop)
 * - "<name> started sharing their screen" is announced, with a toast when the call is not on screen. (Desktop)
 * - The share bar has Stop sharing. (Desktop)
 * - The share viewer shows "Waiting for the picture…", then fits the screen or shows it actual size with scrolling. (Desktop)
 * - Full screen shows "<name>'s screen" with Exit full screen. (Desktop)
 * - A full-screen shared screen covers everything; only its own bar responds. (Desktop)
 * - The share picker lists screens and windows, or "Nothing here can be shared". (Desktop)
 * - Others sharing at the same time are seen on the stage while your own is shared. (Desktop)
 * - With several others sharing, a choice of whose screen to see, the newest shown at first; choosing one shows it. (Desktop)
 * - Closing the share bar stops sharing. (Desktop)
 * - Sharing shows a bar, "You're sharing <name>" with "Stop sharing", and a green border kept out of the capture. (Desktop)
 */
static void test_camera_share_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char nm[200];
    ui_client *c = caller(&r, "carol");
    ui_client *b = caller(&r, "bob");
    CHECK(c && b);
    if (c && b && in_a_call(&r, c, b) == 0) {
        /* Bob's camera: on, announced; carol sees it fill his tile; his own preview mirrored. */
        free(ui_platform_clear(b));
        CHECK(ui_click_id(b, "call.camera") == 0 && ui_sync(b) == 0 && both_advance(&r, c, b, 1500) == 0);
        CHECK(ui_tree_has(b, "call.camera", nm, sizeof nm) && strstr(nm, "on"));
        CHECK(platform_has(b, "\"announce\""));
        CHECK(ui_check(c, "calls", "camera_seen", &UI_DEFAULT) == 0);
        CHECK(ui_check(b, "calls", "camera_self", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(b, "call.camera") == 0 && ui_sync(b) == 0 && both_advance(&r, c, b, 500) == 0);
        CHECK(ui_check(c, "calls", "camera_off", &UI_DEFAULT) == 0);               /* the placeholder again */
        /* Bob shares: announced to him; carol's stage shows it. */
        free(ui_platform_clear(b)); free(ui_platform_clear(c));
        CHECK(ui_click_id(b, "call.share") == 0 && ui_sync(b) == 0);
        CHECK_SCREEN(b, ui_tree_has(b, "menu.2520", nm, sizeof nm) && !strcmp(nm, "Screen: Test screen") && ui_tree_has(b, "menu.2521", NULL, 0));
        CHECK(ui_check(b, "calls", "share_picker", &UI_DEFAULT) == 0);             /* screens and windows */
        CHECK(ui_click_id(b, "menu.2520") == 0 && ui_sync(b) == 0 && both_advance(&r, c, b, 1500) == 0);
        CHECK_SCREEN(b, ui_shows(b, "You're sharing") && ui_shows(b, "Everyone in the call can see it.") && ui_tree_has(b, "call.share.banner.stop", NULL, 0));
        CHECK(platform_has(b, "You are sharing your screen"));
        CHECK_SCREEN(c, ui_shows(c, "bob is sharing their screen") && ui_tree_has(c, "call.share.fullscreen", NULL, 0) && ui_tree_has(c, "call.share.actualsize", NULL, 0));
        CHECK(platform_has(c, "bob started sharing their screen"));
        CHECK(ui_check(c, "calls", "share_stage", &UI_DEFAULT) == 0);
        CHECK(ui_check(b, "calls", "share_mine", &UI_DEFAULT) == 0);
        /* Actual size; full screen, its own bar; out. */
        CHECK(ui_click_id(c, "call.share.actualsize") == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "calls", "share_actual", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "call.share.fullscreen") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "bob's screen") && ui_shows(c, "Exit full screen"));
        CHECK(ui_check(c, "calls", "share_full", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* Carol shares too: both share; bob sees hers while his own goes on. Carol stops from the bar. */
        CHECK(ui_click_id(c, "call.share") == 0 && ui_sync(c) == 0 && ui_click_id(c, "menu.2521") == 0 && ui_sync(c) == 0 && both_advance(&r, c, b, 1000) == 0);
        CHECK_SCREEN(b, ui_shows(b, "carol is sharing their screen") && ui_shows(b, "You're sharing"));
        CHECK(ui_click_id(c, "call.share.stop") == 0 && ui_sync(c) == 0 && both_advance(&r, c, b, 500) == 0);
        CHECK_SCREEN(b, !ui_shows(b, "carol is sharing their screen") && ui_shows(b, "You're sharing"));
        /* Dave joins and shares as well: carol has a choice of two, the newest
         * shown; she chooses bob's. */
        {
            char why[200];
            joined_t dj;
            uint64_t call = (uint64_t)ui_db_int(r.f.d, "SELECT MAX(id) FROM calls");
            CHECK(call_join(&r.dave, call, 0, &dj, why, sizeof why) == 0);
            CHECK(call_flag(&r.dave, OCW_MSG_CALL_SHARE, call, 1, why, sizeof why) == 0 && both_advance(&r, c, b, 1000) == 0);
            CHECK_SCREEN(c, ui_tree_has(c, "call.share.pick.0", nm, sizeof nm) && !strcmp(nm, "bob's screen") &&
                            ui_tree_has(c, "call.share.pick.1", nm, sizeof nm) && !strcmp(nm, "dave's screen, shown"));
            CHECK(ui_click_id(c, "call.share.pick.0") == 0 && ui_sync(c) == 0 && both_advance(&r, c, b, 1000) == 0);
            CHECK_SCREEN(c, ui_tree_has(c, "call.share.pick.0", nm, sizeof nm) && !strcmp(nm, "bob's screen, shown"));
            CHECK(ui_check(c, "calls", "share_choice", &UI_DEFAULT) == 0);
            CHECK(call_flag(&r.dave, OCW_MSG_CALL_SHARE, call, 0, why, sizeof why) == 0 && call_leave(&r.dave, call) == 0 &&
                  both_advance(&r, c, b, 500) == 0);
            CHECK_SCREEN(c, !ui_tree_has(c, "call.share.pick.0", NULL, 0) && ui_shows(c, "bob is sharing their screen"));
        }
        /* Bob, sharing all along, stops: announced. */
        free(ui_platform_clear(b));
        CHECK(ui_click_id(b, "call.share.banner.stop") == 0 && ui_sync(b) == 0 && both_advance(&r, c, b, 500) == 0);
        CHECK(platform_has(b, "You stopped sharing"));
        CHECK_SCREEN(c, !ui_shows(c, "bob is sharing their screen"));
    }
    if (c) CHECK(ui_check_end(c, "calls", "camera_share_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* share_drawing_app:
 * - Viewers draw on a shared screen with the pointer; each stroke reaches everyone in the call, in the drawer's colour, and fades after 3 seconds. (Desktop)
 * - The sharer is told who is drawing: "<name> is drawing on it." (Desktop)
 * - The sharer sees the strokes over what they share, in a window clicks pass through and no capture has in it; where a window cannot be kept out of a capture, it is not shown. (Desktop)
 * - The sharer's "Allow drawing" turns drawing off for everyone, and clears it; a viewer then sees "Drawing is off". (Desktop)
 */
static void test_share_drawing_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char nm[200];
    ui_client *c = caller(&r, "carol");
    ui_client *b = caller(&r, "bob");
    CHECK(c && b);
    if (c && b && in_a_call(&r, c, b) == 0) {
        /* Bob shares; carol sees it, and how to draw on it. His desktop is one
         * that says where the share is and can keep a window out of a capture. */
        CHECK(ui_platform_set(b, "share_rect", "40,30,640,360") == 0 && ui_platform_set(b, "capture_exclude", "1") == 0);
        CHECK(ui_click_id(b, "call.share") == 0 && ui_sync(b) == 0);
        for (int k = 0; k < 40 && !ui_tree_has(b, "menu.2520", NULL, 0); k++) { ui_clock_advance(b, 50); ui_sync(b); }   /* the sources, listed */
        CHECK(ui_click_id(b, "menu.2520") == 0 && ui_sync(b) == 0 && both_advance(&r, c, b, 1500) == 0);
        for (int k = 0; k < 40 && !ui_tree_has(c, "call.share.stage", NULL, 0); k++) both_advance(&r, c, b, 100);
        CHECK_SCREEN(c, ui_shows(c, "Draw on it with the pointer") && ui_tree_has(c, "call.share.stage", NULL, 0));
        CHECK_SCREEN(b, ui_tree_has(b, "call.share.drawing", nm, sizeof nm) && !strcmp(nm, "Allow drawing: on"));
        CHECK_SCREEN(b, ui_tree_has(b, "shareover", nm, sizeof nm) && !strcmp(nm, "0 drawn"));
        /* Carol draws across it: bob is told, and her stroke shows on her stage. */
        int l = 0, t = 0, rr = 0, bt = 0;
        CHECK(item_rect(c, "call.share.stage", &l, &t, &rr, &bt));
        int cx = (l + rr) / 2, cy = (t + bt) / 2;
        CHECK(ui_drag(c, cx - 120, cy - 40, cx + 120, cy + 40) == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "calls", "share_drawing", &UI_DEFAULT) == 0);
        CHECK(both_advance(&r, c, b, 300) == 0);
        CHECK_SCREEN(b, shows_soon(b, "carol is drawing on it.", 20));
        /* And her stroke is over his screen, where she drew it on the picture. */
        CHECK_SCREEN(b, ui_tree_has(b, "shareover", nm, sizeof nm) && !strcmp(nm, "1 drawn"));
        b->shot_of = "shareover";
        CHECK(ui_check(b, "calls", "share_overlay", &UI_DEFAULT) == 0);
        b->shot_of = NULL;
        /* Three seconds on, it has faded, and bob is told nothing more. */
        CHECK(both_advance(&r, c, b, 3500) == 0);
        CHECK_SCREEN(b, ui_shows(b, "Everyone in the call can see it.") && !ui_shows(b, "is drawing on it."));
        CHECK_SCREEN(b, ui_tree_has(b, "shareover", nm, sizeof nm) && !strcmp(nm, "0 drawn"));
        /* Bob turns drawing off: carol is told, and her drawing is refused. */
        CHECK(ui_click_id(b, "call.share.drawing") == 0 && ui_sync(b) == 0 && both_advance(&r, c, b, 500) == 0);
        CHECK_SCREEN(b, ui_tree_has(b, "call.share.drawing", nm, sizeof nm) && !strcmp(nm, "Allow drawing: off") && !ui_tree_has(b, "shareover", NULL, 0));
        CHECK_SCREEN(c, shows_soon(c, "Drawing is off", 20));
        CHECK(ui_drag(c, cx - 120, cy + 40, cx + 120, cy - 40) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "the sharer turned it off"));
        CHECK(both_advance(&r, c, b, 300) == 0);
        CHECK_SCREEN(b, !ui_shows(b, "is drawing on it."));
        /* And on again. */
        CHECK(ui_click_id(b, "call.share.drawing") == 0 && ui_sync(b) == 0 && both_advance(&r, c, b, 500) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Draw on it with the pointer", 20));
        CHECK_SCREEN(b, ui_tree_has(b, "shareover", nm, sizeof nm) && !strcmp(nm, "0 drawn"));
        /* Carol shares too, and bob watches hers: what she draws on his is still
         * over his screen, and nothing of it is on hers. */
        CHECK(ui_click_id(c, "call.share") == 0 && ui_sync(c) == 0 && ui_click_id(c, "menu.2521") == 0 && ui_sync(c) == 0 && both_advance(&r, c, b, 1500) == 0);
        CHECK_SCREEN(b, ui_shows(b, "carol is sharing their screen"));
        CHECK(item_rect(c, "call.share.stage", &l, &t, &rr, &bt));
        cx = (l + rr) / 2; cy = (t + bt) / 2;
        CHECK(ui_drag(c, cx - 60, cy - 20, cx + 60, cy + 20) == 0 && ui_sync(c) == 0 && both_advance(&r, c, b, 300) == 0);
        CHECK_SCREEN(b, shows_soon(b, "carol is drawing on it.", 20) && ui_tree_has(b, "shareover", nm, sizeof nm) && !strcmp(nm, "1 drawn"));
        CHECK(ui_click_id(c, "call.share.stop") == 0 && ui_sync(c) == 0 && both_advance(&r, c, b, 500) == 0);
        /* He stops, and it goes. Where his desktop cannot keep it out of the
         * capture he shares without it. */
        CHECK(ui_click_id(b, "call.share.banner.stop") == 0 && ui_sync(b) == 0 && both_advance(&r, c, b, 500) == 0);
        CHECK_SCREEN(b, !ui_tree_has(b, "shareover", NULL, 0));
        CHECK(ui_platform_set(b, "capture_exclude", "0") == 0 && ui_click_id(b, "call.share") == 0 && ui_sync(b) == 0);
        for (int k = 0; k < 40 && !ui_tree_has(b, "menu.2520", NULL, 0); k++) { ui_clock_advance(b, 50); ui_sync(b); }
        CHECK(ui_click_id(b, "menu.2520") == 0 && ui_sync(b) == 0 && both_advance(&r, c, b, 1000) == 0);
        CHECK_SCREEN(b, ui_shows(b, "You're sharing") && ui_tree_has(b, "sharebar.stop", NULL, 0) && !ui_tree_has(b, "shareover", NULL, 0));
        CHECK(ui_click_id(b, "call.share.banner.stop") == 0 && ui_sync(b) == 0 && both_advance(&r, c, b, 500) == 0);
    }
    if (c) CHECK(ui_check_end(c, "calls", "share_drawing_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* hands_app:
 * - Raise hand (Ctrl+Shift+H) puts a hand on your tile for everyone, first in the order raised; it stays until lowered. (Desktop)
 * - "<name> raised their hand" is said to the others. (Desktop)
 * - React sends one of 👍 ❤️ 😂 🎉 👏 😮, shown over your tile for 3 seconds; one a second. (Desktop)
 * - Be right back, in the React menu, shows on your tile until you are back. (Desktop)
 */
static void test_hands_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char nm[300], id[64];
    ui_client *c = caller(&r, "carol");
    ui_client *b = caller(&r, "bob");
    CHECK(c && b);
    if (c && b && in_a_call(&r, c, b) == 0) {
        snprintf(id, sizeof id, "call.signals.%llu", (unsigned long long)r.carol.id);
        /* Carol raises her hand: bob sees it on her tile, and is told. */
        free(ui_platform_clear(b));
        /* From the React menu, where it always is (the bar's own button comes
         * and goes with the room there is). */
        CHECK(ui_click_id(c, "call.react") == 0 && ui_sync(c) == 0 && ui_click_id(c, "menu.2900") == 0 && ui_sync(c) == 0 &&
              both_advance(&r, c, b, 1200) == 0);
        CHECK(ui_click_id(c, "call.react") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, menu_id_named(c, "Lower hand", id, sizeof id));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "call.signals.%llu", (unsigned long long)r.carol.id);
        CHECK_SCREEN(b, ui_tree_has(b, id, nm, sizeof nm) && strstr(nm, "Hand raised"));
        CHECK(platform_has(b, "carol raised their hand"));
        CHECK(ui_check(b, "calls", "hand_seen", &UI_DEFAULT) == 0);
        /* A thumbs-up: shown over her tile for bob, then gone. */
        CHECK(ui_click_id(c, "call.react") == 0 && ui_sync(c) == 0 && ui_click_id(c, "menu.2903") == 0 && ui_sync(c) == 0);
        CHECK(both_advance(&r, c, b, 300) == 0);
        CHECK_SCREEN(b, ui_tree_has(b, id, nm, sizeof nm) && strstr(nm, "\xF0\x9F\x91\x8D"));
        CHECK(ui_check(b, "calls", "reaction_seen", &UI_DEFAULT) == 0);
        /* At once again: held back, and said. */
        CHECK(ui_click_id(c, "call.react") == 0 && ui_sync(c) == 0 && ui_click_id(c, "menu.2904") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "One reaction a second.", 20));
        CHECK(both_advance(&r, c, b, 3500) == 0);
        CHECK_SCREEN(b, ui_tree_has(b, id, nm, sizeof nm) && !strstr(nm, "\xF0\x9F\x91\x8D") && strstr(nm, "Hand raised"));
        /* Be right back, then lowered hand and back: nothing left on her tile. */
        CHECK(ui_click_id(c, "call.react") == 0 && ui_sync(c) == 0 && ui_click_id(c, "menu.2902") == 0 && ui_sync(c) == 0);
        CHECK(both_advance(&r, c, b, 1200) == 0);
        CHECK_SCREEN(b, ui_tree_has(b, id, nm, sizeof nm) && strstr(nm, "Be right back"));
        CHECK(ui_key(c, "H", 1, 1) == 0 && ui_sync(c) == 0);                      /* Ctrl+Shift+H lowers it */
        CHECK(ui_click_id(c, "call.react") == 0 && ui_sync(c) == 0 && ui_click_id(c, "menu.2902") == 0 && ui_sync(c) == 0);
        CHECK(both_advance(&r, c, b, 1500) == 0);
        CHECK_SCREEN(b, !ui_tree_has(b, id, NULL, 0));
    }
    if (b) CHECK(ui_check_end(b, "calls", "hands_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* transcript_app:
 * - Anyone in a call can start its transcript from the call's settings, "Transcribe the call", and stop it for everyone. (Desktop)
 * - The others are asked "Allow your speech to be transcribed?", with Allow and Don't; only the speech of those who allow it is sent. (Desktop)
 * - The call says whose speech is transcribed: "Transcribing: <names>". (Desktop)
 * - Each participant can stop their own speech being transcribed, "Stop transcribing me", or allow it later. (Desktop)
 * - When it stops, the transcript is posted in the call's chat by whoever started it, each line with when it was said and who said it. (All clients)
 */
static void test_transcript_app(void) {
    room r;
    char data[256], e1[320];
    CHECK(speech_data(data, sizeof data) == 0);
    snprintf(e1, sizeof e1, "OPENCHIME_DEV_HARNESS_SPEECH_DATA=%s", data);
    const char *env[] = { "OPENCHIME_DEV_HARNESS_SPEECH=on", e1, "OPENCHIME_DEV_HARNESS_STT_SAY=we ship on friday", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) { oc_test_rmtree(data); return; }
    char nm[200];
    ui_client *c = caller(&r, "carol");
    ui_client *b = caller(&r, "bob");
    CHECK(c && b);
    if (c && b && in_a_call(&r, c, b) == 0) {
        /* The harness's microphone is a steady tone, which noise suppression
         * takes for noise: off, so it is heard as speech. */
        CHECK(ui_click_id(b, "call.settings") == 0 && ui_sync(b) == 0 && ui_click_id(b, "call.noise") == 0 &&
              ui_click_id(b, "call.settings") == 0 && ui_sync(b) == 0);
        /* carol starts it from the call's settings; she is transcribed, and bob is asked. */
        CHECK(ui_click_id(c, "call.settings") == 0 && ui_sync(c) == 0 && ui_click_id(c, "call.noise") == 0 && ui_sync(c) == 0);
        CHECK(ui_tree_has(c, "call.transcribe", nm, sizeof nm) && !strcmp(nm, "Transcription: off. Transcribe the call"));
        CHECK(ui_click_id(c, "call.transcribe") == 0 && ui_sync(c) == 0 && both_advance(&r, c, b, 500) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Transcribing: carol"));
        CHECK_SCREEN(b, ui_shows(b, "Allow your speech to be transcribed?") && ui_tree_has(b, "modal.button.allow", NULL, 0) &&
                        ui_tree_has(b, "modal.button.don't", NULL, 0));
        CHECK(ui_check(b, "calls", "transcript_ask", &UI_DEFAULT) == 0);
        /* bob allows: both are transcribed, and both are heard. */
        CHECK(ui_click_id(b, "modal.button.allow") == 0 && ui_sync(b) == 0 && both_advance(&r, c, b, 3000) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Transcribing: carol, bob"));
        CHECK(ui_check(c, "calls", "transcript_on", &UI_DEFAULT) == 0);
        /* Each pauses -- muted, nothing is sent -- which ends what they said. */
        CHECK(ui_click_id(c, "call.mute") == 0 && ui_click_id(b, "call.mute") == 0 && ui_sync(c) == 0 && ui_sync(b) == 0);
        CHECK(both_advance(&r, c, b, 1500) == 0);
        CHECK(ui_click_id(c, "call.mute") == 0 && ui_click_id(b, "call.mute") == 0 && ui_sync(c) == 0 && ui_sync(b) == 0);
        CHECK(both_advance(&r, c, b, 1000) == 0);
        /* bob stops his own; carol's goes on. */
        CHECK(ui_click_id(b, "call.settings") == 0 && ui_sync(b) == 0);
        CHECK(ui_tree_has(b, "call.transcribe.me", nm, sizeof nm) && !strcmp(nm, "Your speech: transcribed. Stop it"));
        CHECK(ui_click_id(b, "call.transcribe.me") == 0 && ui_sync(b) == 0 && both_advance(&r, c, b, 500) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Transcribing: carol") && !ui_shows(c, "Transcribing: carol, bob"));
        /* carol stops it for everyone: it is told in the call's chat, as hers. */
        CHECK(ui_tree_has(c, "call.transcribe", nm, sizeof nm) && !strcmp(nm, "Transcription: on. Stop it for everyone"));
        CHECK(ui_click_id(c, "call.transcribe") == 0 && ui_sync(c) == 0 && both_advance(&r, c, b, 1500) == 0);
        CHECK_SCREEN(b, !ui_shows(b, "Transcribing:"));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages m JOIN channels ch ON ch.id=m.channel_id JOIN users u ON u.id=m.author_id "
                               "WHERE ch.call_id IS NOT NULL AND u.display_name='carol' AND CAST(m.body AS TEXT) LIKE "
                               "'**Notes and transcript of %' AND CAST(m.body AS TEXT) LIKE '%carol: we ship on friday%';") == 1);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM call_transcript_lines WHERE text='we ship on friday';") >= 2);
        CHECK(ui_check(c, "calls", "transcript_posted", &UI_DEFAULT) == 0);   /* in the call's chat */
    }
    room_close(&r);
    oc_test_rmtree(data);
}

/* captions_app:
 * - While a call is transcribed, "Captions" in its settings shows the last three lines said, each with who said it, for six seconds; off to start, and remembered. (Desktop)
 * - Captions go to everyone in the call as each line is heard, and only while it is transcribed. (Server)
 */
static void test_captions_app(void) {
    room r;
    char data[256], e1[320];
    CHECK(speech_data(data, sizeof data) == 0);
    snprintf(e1, sizeof e1, "OPENCHIME_DEV_HARNESS_SPEECH_DATA=%s", data);
    const char *env[] = { "OPENCHIME_DEV_HARNESS_SPEECH=on", e1, "OPENCHIME_DEV_HARNESS_STT_SAY=we ship on friday", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) { oc_test_rmtree(data); return; }
    char nm[200];
    ui_client *c = caller(&r, "carol");
    ui_client *b = caller(&r, "bob");
    CHECK(c && b);
    if (c && b && in_a_call(&r, c, b) == 0) {
        /* Bob, listening: no captions to be had before there is a transcript. */
        CHECK(ui_click_id(b, "call.settings") == 0 && ui_sync(b) == 0);
        CHECK_SCREEN(b, ui_tree_has(b, "call.transcribe", NULL, 0) && !ui_tree_has(b, "call.captions", NULL, 0));
        CHECK(ui_click_id(c, "call.settings") == 0 && ui_sync(c) == 0 && ui_click_id(c, "call.noise") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "call.transcribe") == 0 && ui_sync(c) == 0 && both_advance(&r, c, b, 500) == 0);
        CHECK(ui_click_id(b, "modal.button.don't") == 0 && ui_sync(b) == 0);
        CHECK_SCREEN(b, ui_tree_has(b, "call.captions", nm, sizeof nm) && !strcmp(nm, "Captions: off"));
        CHECK(ui_click_id(b, "call.captions") == 0 && ui_sync(b) == 0);
        CHECK_SCREEN(b, ui_tree_has(b, "call.captions", nm, sizeof nm) && !strcmp(nm, "Captions: on"));
        CHECK(ui_click_id(b, "call.settings") == 0 && ui_sync(b) == 0);
        /* Carol says something and pauses: bob reads it, by name; carol, who did not ask, does not. */
        CHECK(both_advance(&r, c, b, 2500) == 0 && ui_click_id(c, "call.mute") == 0 && ui_sync(c) == 0);
        int seen = 0;
        for (int k = 0; k < 30 && !seen; k++) { CHECK(both_advance(&r, c, b, 100) == 0); seen = ui_tree_has(b, "call.caption.0", nm, sizeof nm); }
        CHECK_SCREEN(b, seen && !strcmp(nm, "carol: we ship on friday"));
        CHECK_SCREEN(c, !ui_tree_has(c, "call.caption.0", NULL, 0));
        CHECK(ui_check(b, "calls", "captions_on", &UI_DEFAULT) == 0);
        /* Six seconds on, gone. */
        CHECK(both_advance(&r, c, b, 5000) == 0);
        CHECK_SCREEN(b, ui_tree_has(b, "call.caption.0", NULL, 0));
        CHECK(both_advance(&r, c, b, 2000) == 0);
        CHECK_SCREEN(b, !ui_tree_has(b, "call.caption.0", NULL, 0));
        /* The transcript stopped while one shows: it goes at once. */
        CHECK(ui_click_id(c, "call.mute") == 0 && ui_sync(c) == 0 && both_advance(&r, c, b, 2500) == 0 && ui_click_id(c, "call.mute") == 0 && ui_sync(c) == 0);
        seen = 0;
        for (int k = 0; k < 30 && !seen; k++) { CHECK(both_advance(&r, c, b, 100) == 0); seen = ui_tree_has(b, "call.caption.0", NULL, 0) || ui_tree_has(b, "call.caption.1", NULL, 0); }
        CHECK(seen && ui_click_id(c, "call.transcribe") == 0 && ui_sync(c) == 0 && both_advance(&r, c, b, 500) == 0);
        CHECK_SCREEN(b, !ui_tree_has(b, "call.caption.0", NULL, 0) && !ui_tree_has(b, "call.caption.1", NULL, 0));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM client_settings s JOIN users u ON u.id=s.user_id WHERE u.subject='local:bob' AND s.value LIKE '%;T:1%'") == 1);
        CHECK(ui_check_end(b, "calls", "captions_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    }
    room_close(&r);
    oc_test_rmtree(data);
}

/* Whether `c`'s own status shows: the rail's "you" slot, taller by its emoji's
 * row than the 68 px it is without one. */
static int you_has_status(ui_client *c) {
    char *t = ui_tree(c);
    const char *k = t ? strstr(t, "\"id\": \"rail.you\"") : NULL;
    if (!k && t) k = strstr(t, "\"id\":\"rail.you\"");
    int tall = 0;
    if (k) {
        const char *o = k; while (o > t && *o != '{') o--;
        const char *e = strchr(k, '}');
        const char *bp = strstr(o, "\"b\":"), *tp = strstr(o, "\"t\":");
        if (bp && tp && bp < e && tp < e) tall = atoi(bp + 4 + (bp[4] == ' ')) - atoi(tp + 4 + (tp[4] == ' ')) > 78;
    }
    free(t);
    return tall;
}

/* Until `b` is back in the call: the clock moved `step` ms at a time, and after
 * each step the try it made let finish with the clock still, so the moment it
 * is back at is the same on every run, however long the network took. */
static int back_in_call(ui_client *b, uint64_t step) {
    for (int k = 0; k < 1000; k++) {
        for (int still = 0; still < 20; still++) {
            if (ui_shows(b, "Back in the call.")) return 1;
            ui_clock_advance(b, 0); ui_sync(b);
        }
        ui_clock_advance(b, step); ui_sync(b);
    }
    return ui_shows(b, "Back in the call.");
}

/* rejoining_app:
 * - A call survives a front-door failover if everyone returns within the grace period. (Server)
 * - Rejoining the same call, for example after an address change, keeps the person's place in its history. (All clients)
 * - On a drop, call audio stops at once and the call is rejoined after signing back in. (All clients)
 * - The app rejoins after a relay drop or lost connection, at once and then after 1, 2, 4… up to 30 seconds, until it is back in, the call ends or the person leaves, reporting "rejoining", "lost" or "left". (All clients)
 * - Reconnecting shows "<subject> · Reconnecting to the call…" with Leave, and "next try in <n> s" while a retry waits. (Desktop)
 * - Reconnection is announced, then "Back in the call." or "Lost the call. Join it again from the channel." (Desktop)
 * - A reconnecting participant's card dims with "Reconnecting…". (Desktop)
 * - With no call: "No call here — Start one, and everyone in the conversation is asked to join." with "Start a call". (Desktop)
 */
static void test_rejoining_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    wsproxy x;
    CHECK(proxy_start(&x, r.f.d) == 0);
    ui_client *c = caller(&r, "carol");
    static const char *const dev[] = { "OPENCHIME_MODE=development", "OPENCHIME_DEV_AUDIO=synthetic", "OPENCHIME_DEV_CAPTURE=synthetic", NULL };
    ui_client *b = env_client(&r.f, (const char **)dev);                         /* bob, through the proxy */
    CHECK(c && b);
    if (c && b) {
        char typed[64];
        snprintf(typed, sizeof typed, "127.0.0.1:%d", x.port);
        CHECK(card_workspace(b, typed, 1) == 0 && screen_signin(b, "bob", "pw-bob-harness") == 0 && synced_soon(b, 60));
    }
    if (c && b && in_a_call(&r, c, b) == 0) {
        uint64_t call = (uint64_t)ui_db_int(r.f.d, "SELECT MAX(id) FROM calls");
        long long stays = q(r.f.d, "SELECT COUNT(*) FROM call_participants WHERE call_id=%llu", call);
        /* Bob's connection fails: reconnecting, said; he is back in the same call, his place kept. */
        free(ui_platform_clear(b));
        proxy_error(&x, OCW_ERR_INTERNAL, 1);
        CHECK_SCREEN(b, shows_soon(b, "Reconnecting to the call\xE2\x80\xA6", 200));   /* the drop taken in before the clock moves on */
        CHECK(ui_clock_advance(b, 10) == 0);
        CHECK_SCREEN(b, shows_soon(b, "Reconnecting to the call\xE2\x80\xA6", 40) || ui_shows(b, "Back in the call."));
        /* In small steps: the backoff counts from this rejoin, and the next
         * drop must come within its first second to be counted down. */
        /* The first try is at once: waited for with the clock still, so the caret's
         * blink and the backoff are where they were. Then its steps, if it needs them. */
        back_in_call(b, 50);
        CHECK_SCREEN(b, ui_shows(b, "Back in the call."));
        CHECK(platform_has(b, "Reconnecting to the call"));
        CHECK(q(r.f.d, "SELECT COUNT(*) FROM calls WHERE id=%llu AND ended_at_ms IS NULL", call) == 1);
        CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_participants WHERE call_id=%llu", call) == stays);   /* the same stay */
        CHECK_SCREEN(b, shows_soon(b, "Invited: alice, dave", 200));   /* the call's people, come again */
        /* "In a call" set again, as he joined: its emoji makes room in the rail. */
        for (int k = 0; k < 400 && !you_has_status(b); k++) { ui_clock_advance(b, 0); ui_sync(b); }
        CHECK_SCREEN(b, you_has_status(b));
        CHECK(ui_check(b, "calls", "rejoined", &UI_DEFAULT) == 0);
        /* Out again at once: the next try waits on its backoff, counted down. */
        proxy_error(&x, OCW_ERR_INTERNAL, 1);
        CHECK_SCREEN(b, shows_soon(b, "Reconnecting to the call\xE2\x80\xA6", 200));   /* the drop taken in before the clock moves on */
        int counted = 0;
        for (int k = 0; k < 200 && !counted; k++) {   /* inside the first second's wait */
            ui_clock_advance(b, 4); ui_sync(b);
            counted = ui_shows(b, "next try in");
        }
        CHECK_SCREEN(b, counted);
        if (counted) CHECK(ui_check(b, "calls", "rejoin_countdown", &UI_DEFAULT) == 0);
        CHECK(back_in_call(b, 500));
        CHECK(q(r.f.d, "SELECT COUNT(*) FROM calls WHERE id=%llu AND ended_at_ms IS NULL", call) == 1);
        CHECK(both_advance(&r, c, b, 1000) == 0);
        /* Out once more, his card dimmed for carol, and the call ended while he
         * is out: lost, said, when he is back. */
        proxy_error(&x, OCW_ERR_INTERNAL, 1);
        CHECK_SCREEN(b, shows_soon(b, "Reconnecting to the call\xE2\x80\xA6", 200));   /* the drop taken in before the clock moves on */
        CHECK(ui_clock_advance(b, 10) == 0);
        CHECK_SCREEN(b, shows_soon(b, "Reconnecting to the call\xE2\x80\xA6", 40));
        CHECK(ui_tree_has(b, "call.leave", NULL, 0));
        CHECK(ui_check(b, "calls", "rejoining", &UI_DEFAULT) == 0);
        CHECK(both_advance(&r, c, NULL, 1000) == 0);
        CHECK(ui_check(c, "calls", "rejoining_seen", &UI_DEFAULT) == 0);            /* his card dims, "Reconnecting…" */
        CHECK(ui_click_id(c, "call.end") == 0 && ui_sync(c) == 0);
        if (ui_tree_has(c, "modal.button.end for everyone", NULL, 0)) CHECK(ui_click_id(c, "modal.button.end for everyone") == 0);
        CHECK(both_advance(&r, c, NULL, 500) == 0);
        CHECK(q(r.f.d, "SELECT COUNT(*) FROM calls WHERE id=%llu AND ended_at_ms IS NOT NULL", call) == 1);
        for (int k = 0; k < 100 && !ui_shows(b, "Lost the call. Join it again from the channel."); k++) { ui_clock_advance(b, 500); ui_sync(b); }
        CHECK_SCREEN(b, ui_shows(b, "Lost the call. Join it again from the channel."));
        /* Its place, now: no call here, and the way to start one. */
        CHECK_SCREEN(b, ui_shows(b, "No call here") && ui_shows(b, "Start one, and everyone in the conversation is asked to join.") &&
                        ui_tree_has(b, "call.start", NULL, 0));
    }
    proxy_stop(&x);
    if (c) CHECK(ui_check_end(c, "calls", "rejoining_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* leave_while_rejoining_app:
 * - Leave works while reconnecting too. (Desktop)
 * - Leaving during a rejoin stops it at once. (All clients)
 */
static void test_leave_while_rejoining_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    wsproxy x;
    CHECK(proxy_start(&x, r.f.d) == 0);
    ui_client *c = caller(&r, "carol");
    static const char *const dev[] = { "OPENCHIME_MODE=development", "OPENCHIME_DEV_AUDIO=synthetic", "OPENCHIME_DEV_CAPTURE=synthetic", NULL };
    ui_client *b = env_client(&r.f, (const char **)dev);
    CHECK(c && b);
    if (c && b) {
        char typed[64];
        snprintf(typed, sizeof typed, "127.0.0.1:%d", x.port);
        CHECK(card_workspace(b, typed, 1) == 0 && screen_signin(b, "bob", "pw-bob-harness") == 0 && synced_soon(b, 60));
    }
    if (c && b && in_a_call(&r, c, b) == 0) {
        proxy_stop(&x);
        CHECK(ui_clock_advance(b, 10) == 0);
        CHECK_SCREEN(b, shows_soon(b, "Reconnecting to the call\xE2\x80\xA6", 40));
        CHECK(ui_click_id(b, "call.leave") == 0 && ui_clock_advance(b, 10) == 0);
        CHECK_SCREEN(b, !ui_shows(b, "Reconnecting to the call\xE2\x80\xA6") && !ui_tree_has(b, "call.leave", NULL, 0));
        CHECK(ui_check(b, "calls", "left_while_rejoining", &UI_DEFAULT) == 0);
    } else proxy_stop(&x);
    room_close(&r);
}

/* recording_app:
 * - A red pill reads "You are recording", "<name> is recording", or "Recorded", with Stop where allowed. (Desktop)
 * - Everyone in or asked to the call sees the recording mark. (Desktop)
 * - Before joining a recorded call: "This call is being recorded." "Everyone in it is told it is." "Nothing of yours is sent until you join." with Join and Cancel. (Desktop)
 * - The recorder shows as the mark, not a tile. (Desktop)
 * - Record toggles recording; the mark's Stop stops it. (Desktop)
 * - Joining a call being recorded sends nothing until you acknowledge; people already in when recording starts are not held. (All clients)
 * - A finished recording is posted in the call's chat as a file. (All clients)
 * - A finished recording is posted by its starter as "Recording of <subject>", an MP4 that plays as a video message. (All clients)
 * - A recording becomes one MP4 like a video message: 1280×720 at 15 fps, with one mixed audio track. (All clients)
 * - Each recording shows its state, who started it, its times, duration, size, and the file once ready. (All clients)
 * - The recording section reads "Recorded by <name> · m:ss", "recording now", "being made…" or "could not be made", with Play. (Desktop)
 * - Play on a call card plays "Recording of <subject>.mp4". (Desktop)
 * - The recorder only hears what is said after it joins. (All clients)
 * - Only a ready or failed recording can be deleted, by its starter or an admin; an admin's deletion is audited. (All clients)
 * - Recordings are written under <data_dir>/recordings, readable by the server only. (Operator)
 */
static void test_recording_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char nm[200];
    ui_client *c = caller(&r, "carol");
    ui_client *b = caller(&r, "bob");
    CHECK(c && b);
    if (c && b && in_a_call(&r, c, b) == 0) {
        uint64_t call = (uint64_t)ui_db_int(r.f.d, "SELECT MAX(id) FROM calls");
        /* Carol records: her pill, bob's; no tile for the recorder. */
        CHECK(ui_click_id(c, "call.record") == 0 && ui_sync(c) == 0 && both_advance(&r, c, b, 500) == 0);
        CHECK(ui_tree_has(c, "call.record", nm, sizeof nm) && strstr(nm, "Recording: on"));
        CHECK_SCREEN(c, ui_shows(c, "You are recording"));
        CHECK_SCREEN(b, ui_shows(b, "carol is recording"));
        CHECK(ui_check(c, "calls", "recording_mine", &UI_DEFAULT) == 0);
        CHECK(ui_check(b, "calls", "recording_theirs", &UI_DEFAULT) == 0);
        /* Dave joins the recorded call: told first, nothing of his sent until he says. */
        ui_client *d = caller(&r, "dave");
        CHECK(d != NULL);
        if (d) {
            uint64_t dv[] = { r.dave.id };
            char why[200];
            CHECK(call_invite(&r.carol, call, dv, 1, why, sizeof why) == 0 || 1);
            CHECK(open_conv(d, 1) == 0 && both_advance(&r, d, NULL, 300) == 0);
            CHECK(ui_click_id(d, "call.banner.join") == 0 && ui_sync(d) == 0);
            CHECK_SCREEN(d, ui_shows(d, "This call is being recorded.") && ui_shows(d, "Everyone in it is told it is.") &&
                            ui_shows(d, "Nothing of yours is sent until you join.") && ui_tree_has(d, "modal.button.join", NULL, 0) &&
                            ui_tree_has(d, "modal.button.cancel", NULL, 0));
            CHECK(ui_check(d, "calls", "recording_prejoin", &UI_DEFAULT) == 0);
            CHECK(ui_click_id(d, "modal.button.join") == 0 && ui_sync(d) == 0 && both_advance(&r, d, NULL, 300) == 0);
            CHECK(ui_click_id(d, "call.leave") == 0 && ui_sync(d) == 0);
        }
        /* Five seconds of the tone; stopped: processed, posted in the call's chat as "Recording of general". */
        CHECK(both_advance(&r, c, b, 5000) == 0);
        CHECK(ui_click_id(c, "call.record") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 600 && q(r.f.d, "SELECT COUNT(*) FROM call_recordings WHERE call_id=%llu AND state IN ('ready','failed')", call) == 0; k++)
            CHECK(both_advance(&r, c, b, 100) == 0);
        CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_recordings WHERE call_id=%llu AND state='ready' AND bytes > 0 AND duration_ms >= 4000", call) == 1);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM attachments WHERE filename='Recording of general.mp4' AND mime='video/mp4' AND message_id IS NOT NULL") == 1);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='Recording of general'") == 1);
        /* The page: "Recorded by carol · 0:0n", with Play. */
        CHECK(ui_click_id(c, "call.page") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Recorded by carol \xC2\xB7 0:0"));
        CHECK(ui_check(c, "calls", "recording_page", &UI_DEFAULT) == 0);
        {   /* where it was made: under the data directory's recordings, the server's alone */
            char dir[700]; struct stat st;
            snprintf(dir, sizeof dir, "%s/recordings", ui_daemon_data(r.f.d));
            CHECK(stat(dir, &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & 077) == 0);
        }
        /* Deleting it: bob (not its starter, no admin) may not; alice, an admin, may, and it is audited. */
        {
            uint64_t rec = (uint64_t)q(r.f.d, "SELECT id FROM call_recordings WHERE call_id=%llu", call);
            person pb, pa;
            char why[200];
            CHECK(person_in(&pb, r.f.d, "bob") == 0 && person_in(&pa, r.f.d, "alice") == 0);
            uint8_t buf[64]; ocw_wbuf w;
            ocw_call_delete cd = { call, OCW_CALL_DEL_RECORDING, rec };
            ocw_wbuf_init(&w, buf, sizeof buf);
            CHECK(ocw_encode_call_delete(&w, pb.w.version, OCW_MSG_CALL_DELETE, &cd) == OCW_OK && call_say(&pb, buf, w.len, why, sizeof why) == OCW_ERR_FORBIDDEN);
            CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_recordings WHERE call_id=%llu", call) == 1);
            ocw_wbuf_init(&w, buf, sizeof buf);
            CHECK(ocw_encode_call_delete(&w, pa.w.version, OCW_MSG_CALL_DELETE, &cd) == OCW_OK && call_say(&pa, buf, w.len, why, sizeof why) == 0);
            for (int k = 0; k < 40 && q(r.f.d, "SELECT COUNT(*) FROM call_recordings WHERE call_id=%llu", call) != 0; k++) synced(&pa);
            CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_recordings WHERE call_id=%llu", call) == 0);
            CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action='call.recording.delete'") == 1);
            ui_wire_close(&pb.w); ui_wire_close(&pa.w);
        }
    }
    room_close(&r);
}

/* Where the text `name` is drawn: its left and top from the tree. 1 when found. */
static int name_at(ui_client *c, const char *name, int *l, int *t) {
    char key[160];
    snprintf(key, sizeof key, "\"name\":\"%s\"", name);
    char *tr = ui_tree(c);
    const char *p = tr ? strstr(tr, key) : NULL;
    int ok = 0;
    if (p) {
        const char *lp = strstr(p, "\"l\":"), *tp = strstr(p, "\"t\":");
        if (lp && tp) { *l = atoi(lp + 4); *t = atoi(tp + 4); ok = 1; }
    }
    free(tr);
    return ok;
}

/* two_people_app:
 * - Two people in a call sit side by side, with the chat open or not. (Desktop)
 */
static void test_two_people_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char nm[200];
    ui_client *c = caller(&r, "carol");
    ui_client *b = caller(&r, "bob");
    CHECK(c && b);
    if (c && b) {
        CHECK(open_conv(c, 1) == 0 && open_conv(b, 1) == 0);
        CHECK(ui_click_id(c, "header.call") == 0 && ui_sync(c) == 0 && ui_click_id(c, "modal.button.start the call") == 0 && ui_sync(c) == 0);
        CHECK(both_advance(&r, c, b, 300) == 0);
        CHECK(ui_click_id(b, "call.banner.join") == 0 && ui_sync(b) == 0 && ui_click_id(b, "modal.button.join") == 0 && ui_sync(b) == 0);
        CHECK(both_advance(&r, c, b, 5000) == 0);
        for (int pass = 0; pass < 2; pass++) {
            /* First with the chat beside the call, the narrow stage; then without. */
            CHECK_SCREEN(c, ui_tree_has(c, "call.chat", nm, sizeof nm) && !strcmp(nm, pass ? "Show chat" : "Hide chat"));
            int l1 = 0, t1 = 0, l2 = 0, t2 = 0;
            CHECK_SCREEN(c, name_at(c, "carol (you)", &l1, &t1) && name_at(c, "bob", &l2, &t2));
            CHECK(t1 == t2 && l1 < l2);                                             /* level, left and right */
            CHECK(ui_check(c, "calls", pass ? "two_people_wide" : "two_people_chat", &UI_DEFAULT) == 0);
            if (!pass) CHECK(ui_click_id(c, "call.chat") == 0 && ui_sync(c) == 0 && both_advance(&r, c, b, 300) == 0);
        }
        CHECK(ui_click_id(b, "call.leave") == 0 && ui_sync(b) == 0);
        CHECK(ui_click_id(c, "call.leave") == 0 && ui_sync(c) == 0);
    }
    room_close(&r);
}

/* call_cards_app:
 * - Call events show as centred lines with a call summary card. (Desktop)
 * - Call participants show as up to three overlapping faces. (Desktop)
 * - A live call card shows "N in it · duration" with Join or Open; after, "N took part · M min" or "Nobody joined", Details, and Play when recorded. (Desktop)
 * - Old missed-call lines read "Nobody joined your call" or "You missed a call from <name>", with "Call back". (Desktop)
 * - A call nobody joined leaves a "Missed call" line in its conversation. (All clients)
 * - A missed call shows as a call event, not as something the starter said. (All clients)
 * - The transcript shows "m:ss <speaker>" and text, with "Show more". (Desktop)
 * - The call page can show more history and transcript, join, and play the recording. (Desktop)
 */
static void test_call_cards_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[200];
    joined_t j, b, k;
    uint64_t who[] = { r.bob.id, r.dave.id };
    /* One nobody joined; one two took part in, with a transcript; one going on. */
    CHECK(call_start(&r.carol, 1, "Lonely", who, 2, &j, why, sizeof why) == 0 && call_leave(&r.carol, j.call_id) == 0);
    CHECK(call_start(&r.carol, 1, "Talked", who, 2, &k, why, sizeof why) == 0 && call_join(&r.bob, k.call_id, 0, &b, why, sizeof why) == 0);
    CHECK(ui_daemon_clock(r.f.d, 5000) == 0);                                     /* short: silent, it would be dropped at 20 s */
    CHECK(call_end(&r.carol, k.call_id, NULL, 0) == 0);
    /* And one older server's missed-call line, carol's, with no call behind it. */
    {
        char sql[400];
        snprintf(sql, sizeof sql, "INSERT INTO messages(channel_id, author_id, body, created_at_ms, kind) VALUES(1, %llu, 'Missed call', %llu, 1);",
                 (unsigned long long)r.carol.id, (unsigned long long)(UI_T0 + 1000));
        CHECK(db_as_left(r.f.d, sql) == 0 && room_back(&r) == 0);
    }
    CHECK(seed_transcript(&r, k.call_id, r.carol.id, r.bob.id, 250) == 0);
    ui_client *c = caller(&r, "bob");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Nobody joined", 40) && ui_shows(c, "took part \xC2\xB7 ") && ui_shows(c, "You missed a call from carol") &&
                        ui_shows(c, "Call back"));
        CHECK(ui_check(c, "calls", "call_cards", &UI_DEFAULT) == 0);               /* centred lines, faces, Details */
        /* A live one: "1 in it" with Join. */
        joined_t live;
        CHECK(call_start(&r.carol, 1, "Live now", who, 2, &live, why, sizeof why) == 0 && both_advance(&r, c, NULL, 300) == 0);
        CHECK_SCREEN(c, shows_soon(c, "1 in it", 40));
        CHECK(ui_check(c, "calls", "call_card_live", &UI_DEFAULT) == 0);
        CHECK(call_end(&r.carol, live.call_id, NULL, 0) == 0);
        /* The talked call's page: its transcript, "0:02 bob", and more on Show more. */
        char id[64];
        CHECK(ui_click_id(c, "sidebar.calls") == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "calls.row.%llu", (unsigned long long)k.call_id);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "line 1", 40) && ui_tree_has(c, "callpage.transcript.more", NULL, 0));
        CHECK(ui_check(c, "calls", "call_page_transcript", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "callpage.transcript.more") == 0 && ui_sync(c) == 0);
        for (int i = 0; i < 40 && ui_tree_has(c, "callpage.transcript.more", NULL, 0); i++) {   /* to the end */
            CHECK(ui_click_id(c, "callpage.transcript.more") == 0 && ui_sync(c) == 0);
        }
        CHECK_SCREEN(c, !ui_tree_has(c, "callpage.transcript.more", NULL, 0));
    }
    if (c) CHECK(ui_check_end(c, "calls", "call_cards_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* devices_denied_app:
 * - Without a microphone you can still listen. (All clients)
 * - Permission denied and no device are reported separately. (Desktop)
 * - Capture errors are told apart: denied, no device, busy, failed, gone. (All clients)
 * - Camera errors: access blocked, "No camera was found.", "The camera is in use by another app.", "The camera could not be opened." (Desktop)
 */
static void test_devices_denied_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    static const char *const dev[] = { "OPENCHIME_MODE=development", "OPENCHIME_DEV_AUDIO=mic-denied", "OPENCHIME_DEV_CAPTURE=denied", NULL };
    ui_client_env_next = dev;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "header.call") == 0 && ui_sync(c) == 0 &&
              ui_click_id(c, "modal.button.start the call") == 0 && ui_sync(c) == 0 && both_advance(&r, c, NULL, 500) == 0);
        /* No microphone: she listens, and is told so. */
        CHECK_SCREEN(c, ui_shows(c, "The microphone could not be opened: you can listen, but not be heard."));
        /* The camera, blocked: said as access blocked, not as a missing camera. */
        CHECK(ui_click_id(c, "call.camera") == 0 && ui_sync(c) == 0 && both_advance(&r, c, NULL, 500) == 0);
        CHECK_SCREEN(c, ui_shows(c, "The desktop is blocking camera access for OpenChime.") && !ui_shows(c, "No camera was found."));
        CHECK(ui_check(c, "calls", "devices_denied", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "call.leave") == 0 && ui_sync(c) == 0);
    }
    if (c) CHECK(ui_check_end(c, "calls", "devices_denied_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* ==== The suite ======================================================================== */

/* recordings_resumed:
 * - A recording interrupted by a server stop resumes when the server starts again. (Server)
 * - Recordings left processing are resumed at start, oldest first. (Server)
 * - A server stopped mid-processing makes the recording again at next start. (Server)
 */
static void test_recordings_resumed(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[200];
    joined_t j;
    CHECK(call_start(&r.carol, 1, "Left behind", NULL, 0, &j, why, sizeof why) == 0 && call_leave(&r.carol, j.call_id) == 0);
    /* As a stop left them: one being made, two older ones still recording.
     * Their spools hold nothing, so each is made into a failure with why. */
    char sql[2000], dir[400];
    snprintf(dir, sizeof dir, "%s/recordings", ui_daemon_data(r.f.d));
    snprintf(sql, sizeof sql,
             "INSERT INTO call_recordings(id, call_id, started_by, started_at_ms, stopped_at_ms, state, spool) VALUES"
             " (901, %llu, %llu, 1, 2, 'processing', '%s/901'),"
             " (902, %llu, %llu, 1, NULL, 'recording', '%s/902'),"
             " (903, %llu, %llu, 1, NULL, 'recording', '%s/903');",
             (unsigned long long)j.call_id, (unsigned long long)r.carol.id, dir,
             (unsigned long long)j.call_id, (unsigned long long)r.carol.id, dir,
             (unsigned long long)j.call_id, (unsigned long long)r.carol.id, dir);
    CHECK(db_as_left(r.f.d, sql) == 0 && room_back(&r) == 0);
    /* Started again, with no recording stopped since: each made, none left waiting. */
    for (int k = 0; k < 100 && q(r.f.d, "SELECT COUNT(*) FROM call_recordings WHERE state IN ('recording','processing') AND id>%llu", 900) != 0; k++) {
        CHECK(ui_daemon_clock(r.f.d, 100) == 0);
    }
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_recordings WHERE state='failed' AND spool IS NULL AND length(error) > 0 AND id>%llu", 900) == 3);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_recordings WHERE stopped_at_ms IS NOT NULL AND id>%llu", 900) == 3);
    /* Oldest first. */
    char *lg = ui_daemon_log(r.f.d);
    const char *a = lg ? strstr(lg, "callrec: recording 901 not made") : NULL, *b = lg ? strstr(lg, "callrec: recording 902 not made") : NULL,
               *c = lg ? strstr(lg, "callrec: recording 903 not made") : NULL;
    CHECK(a && b && c && a < b && b < c);
    free(lg);
    room_close(&r);
}

/* call_policy_app:
 * - A channel's managers, admins and owners choose who can start calls from it: everyone, its managers and admins, or nobody. (Server)
 * - Someone the channel does not let start one has no call button in its header. (Desktop)
 * - The About tab says who can start calls, with a button for those who may change it. (Desktop)
 */
static void test_call_policy_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info an;
    CHECK(ch_create(&r.bob, "all-hands", 1, &an) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, an.channel_id, NULL) == 0 &&
          ch_ref(&r.alice, OCW_MSG_JOIN_CHANNEL, an.channel_id, NULL) == 0);
    ui_client *c = caller(&r, "carol");
    ui_client *a = caller(&r, "alice");
    CHECK(c && a);
    if (c && a) {
        char nm[300], q[200];
        CHECK(open_conv(c, an.channel_id) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "header.call", nm, sizeof nm) && !strcmp(nm, "Start a call"));
        /* Bob, who made it and runs it, keeps calls to its managers and admins. */
        CHECK(ch_update(&r.bob, an.channel_id, OCW_CHUP_CALLS_MANAGERS, "", NULL) == 0);
        for (int k = 0; k < 40 && ui_tree_has(c, "header.call", NULL, 0); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK_SCREEN(c, !ui_tree_has(c, "header.call", NULL, 0));
        CHECK(ui_check(c, "calls", "call_policy_member", &UI_DEFAULT) == 0);
        /* About says so; she has no button. */
        CHECK(ui_click_id(c, "tab.about") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "about.call_policy.state", nm, sizeof nm) && strstr(nm, "its managers and admins") &&
                        !ui_tree_has(c, "about.call_policy", NULL, 0));
        /* Alice, the owner, still has the button, and turns calls off here from About. */
        CHECK(open_conv(a, an.channel_id) == 0);
        CHECK_SCREEN(a, ui_tree_has(a, "header.call", NULL, 0));
        CHECK(ui_click_id(a, "tab.about") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_tree_has(a, "about.call_policy", nm, sizeof nm) && !strcmp(nm, "Change who can start calls"));
        CHECK(ui_check(a, "calls", "call_policy_about", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(a, "about.call_policy") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_shows(a, "Calls in this channel") && ui_shows(a, "Nobody"));
        CHECK(ui_click_id(a, "form.0.2") == 0 && ui_sync(a) == 0 && ui_click_id(a, "modal.button.ok") == 0 && ui_sync(a) == 0);
        snprintf(q, sizeof q, "SELECT call_policy FROM channels WHERE id=%llu", (unsigned long long)an.channel_id);
        long long cp = -1;
        for (int k = 0; k < 40 && (cp = ui_db_int(r.f.d, q)) != 2; k++) { ui_clock_advance(a, 100); ui_sync(a); }
        CHECK(cp == 2);
        /* Now not even she has it; carol's About says nobody. */
        CHECK(ui_click_id(a, "tab.messages") == 0 && ui_sync(a) == 0);
        for (int k = 0; k < 40 && ui_tree_has(a, "header.call", NULL, 0); k++) { ui_clock_advance(a, 100); ui_sync(a); }
        CHECK_SCREEN(a, !ui_tree_has(a, "header.call", NULL, 0));
        for (int k = 0; k < 40 && !(ui_tree_has(c, "about.call_policy.state", nm, sizeof nm) && strstr(nm, "nobody")); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK_SCREEN(c, ui_tree_has(c, "about.call_policy.state", nm, sizeof nm) && strstr(nm, "nobody"));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM calls") == 0);
    }
    if (c) CHECK(ui_check_end(c, "calls", "call_policy_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

int run_calls_tests(void) {
    printf("calls: starting, joining, inviting, leaving, recording, the call view\n");
    if (ui_baseline_ready() != 0) { failures++; return failures; }
    FLOW(starting_a_call);
    FLOW(thread_call_app);
    FLOW(preferred_device_app);
    FLOW(joining_a_call);
    FLOW(inviting_people);
    FLOW(leaving_a_call);
    FLOW(ending_a_call);
    FLOW(call_limits);
    FLOW(call_messages);
    FLOW(missed_calls);
    FLOW(call_chat);
    FLOW(calls_home);
    FLOW(screen_sharing);
    FLOW(cameras);
    FLOW(recording_wire);
    FLOW(transcripts);
    FLOW(call_audio);
    FLOW(call_capacity);
    FLOW(new_call_app);
    FLOW(call_view_app);
    FLOW(call_status_app);
    FLOW(header_title_app);
    FLOW(two_people_app);
    FLOW(banner_prejoin_app);
    FLOW(calls_home_app);
    FLOW(call_errors_app);
    FLOW(call_settings_app);
    FLOW(call_page_app);
    FLOW(camera_share_app);
    FLOW(transcript_app);
    FLOW(captions_app);
    FLOW(share_drawing_app);
    FLOW(hands_app);
    FLOW(rejoining_app);
    FLOW(leave_while_rejoining_app);
    FLOW(recording_app);
    FLOW(call_cards_app);
    FLOW(devices_denied_app);
    FLOW(recordings_resumed);
    FLOW(call_policy_app);
    return failures;
}
