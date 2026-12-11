/* Summaries (docs/details/FEATURES.md): the harness daemon pointed at the
 * driver's summary endpoint (stubsummary.h: OPENCHIME_SUMMARY=cloud:<url>,<model>,
 * every answer the flow's to choose), and the harness clients, one flow per
 * feature, each asserting the behaviours its comment lists on what the daemon
 * sent, stored or logged, what it asked the model, the client's tree or the
 * frame's pixels (docs/details/TESTING.md §2.2c). */
#include "check.h"
#include "driver.h"
#include "flowkit.h"
#include "roomkit.h"
#include "stubsummary.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ocw/protocol.h"

/* A final answer in the grammar's form, citing line 1 (SUMMARIES.md §2). */
#define FINAL_ANSWER "Overview: [1] The launch was planned for Friday.\n## Launch plan\n[1] The launch was planned for Friday and agreed.\n- [1] Friday was agreed for the launch."

/* A room whose daemon summarizes through `s` (NULL: summaries off). */
static int sum_open(room *r, stub_summary *s, const char *const *extra) {
    static char e1[300];
    static const char *env[12];
    int k = 0;
    if (s) {
        char base[200];
        snprintf(base, sizeof base, "%s", stub_summary_url(s));
        char *cut = strstr(base, "/chat/completions");
        if (cut) *cut = '\0';
        snprintf(e1, sizeof e1, "OPENCHIME_SUMMARY=cloud:%s,stub-model", base);
        env[k++] = e1;
        env[k++] = "OPENCHIME_SUMMARY_API_KEY=stub-key";
    }
    for (int i = 0; extra && extra[i] && k < 11; i++) env[k++] = extra[i];
    env[k] = NULL;
    return room_open(r, env);
}

/* What one SUMMARIZE came back as. */
typedef struct {
    uint8_t status;
    uint64_t summary_id, start_ms, end_ms;
    char version[64], body[8192];
    int queued;                 /* SUMMARY_QUEUED frames seen */
    uint16_t last_pos;
} sum_t;

static uint32_t g_req = 500;

static int sum_send(person *p, uint16_t type, uint32_t req, uint64_t ch, uint8_t scope, uint64_t a, uint64_t b) {
    uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_result er;
    if (type == OCW_MSG_SUMMARIZE) { ocw_summarize m = { req, ch, scope, a, b, 0, 0 }; er = ocw_encode_summarize(&w, p->w.version, &m); }
    else { ocw_summary_req m = { req }; er = ocw_encode_summary_req(&w, p->w.version, type, &m); }
    return er == OCW_OK ? ui_wire_send(&p->w, buf, w.len) : -1;
}

/* SUMMARY for `req` on `p`: 0 with it in `out`, or -1. */
static int sum_wait(person *p, uint32_t req, sum_t *out) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    memset(out, 0, sizeof *out);
    for (int i = 0; i < 100000; i++) {
        ocw_header hd; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &hd, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_SUMMARY_QUEUED) {
            ocw_summary_queued q;
            if (ocw_decode_summary_queued(&r, &q) == OCW_OK && q.req_id == req) { out->queued++; out->last_pos = q.position; }
        } else if (t == OCW_MSG_SUMMARY) {
            ocw_summary s;
            if (ocw_decode_summary(&r, &s) != OCW_OK || s.req_id != req) continue;
            out->status = s.status; out->summary_id = s.summary_id; out->start_ms = s.start_ms; out->end_ms = s.end_ms;
            snprintf(out->version, sizeof out->version, "%.*s", (int)s.version.len, (const char *)s.version.ptr);
            snprintf(out->body, sizeof out->body, "%.*s", (int)s.body.len, (const char *)s.body.ptr);
            return 0;
        }
    }
    return -1;
}

/* SUMMARIZE `ch` over `scope` by `p`, and its answer. */
static int summarize(person *p, uint64_t ch, uint8_t scope, uint64_t a, uint64_t b, sum_t *out) {
    uint32_t req = ++g_req;
    if (sum_send(p, OCW_MSG_SUMMARIZE, req, ch, scope, a, b) != 0) return -1;
    return sum_wait(p, req, out);
}

static int offered(ui_daemon *d) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    ui_wire w; ocw_header h; ocw_rbuf p; ocw_capabilities caps;
    if (ui_wire_signin(&w, d, "dave", "pw-dave-harness", NULL, NULL, 0) != 0) return -1;
    int on = 0;
    if (ui_wire_until(&w, OCW_MSG_CAPABILITIES, fr, sizeof fr, &h, &p) == OCW_MSG_CAPABILITIES && ocw_decode_capabilities(&p, &caps) == OCW_OK)
        for (int i = 0; i < caps.count; i++)
            if (caps.names[i].len == strlen(OCW_CAP_SUMMARIZE) && !memcmp(caps.names[i].ptr, OCW_CAP_SUMMARIZE, caps.names[i].len)) on = 1;
    ui_wire_close(&w);
    return on;
}

static int logged_d(ui_daemon *d, const char *what) {
    char *lg = ui_daemon_log(d);
    int ok = lg && strstr(lg, what) != NULL;
    free(lg);
    return ok;
}

/* availability:
 * - Summaries are offered only when the summary worker is on. (All clients)
 * - Where summaries are off, a request says "Summaries are not turned on." (All clients)
 * - Summaries are offered only where the server offers them. (All clients)
 * - OPENCHIME_SUMMARY is off, local (a model inside the server) or cloud:<url>,<model>. (Operator)
 * - OPENCHIME_SUMMARY_API_KEY holds a hosted API key for cloud summaries. (Operator)
 * - A person can summarize a conversation over a chosen span. (All clients)
 * - Channels and DMs can be summarized for someone catching up. (All clients)
 * - Summaries can use any OpenAI-style chat API, given a URL, model name and optional key. (Operator)
 * - Each model call is logged with its stage, tokens and times. (Operator)
 * - Each request logs its calls, tokens, time, dropped sentences, rewrites, retries and outcome. (Operator)
 * - Summaries record the tokens read and CPU time spent. (Operator)
 */
static void test_availability(void) {
    room r;
    sum_t s;
    CHECK(sum_open(&r, NULL, NULL) == 0);
    if (!r.f.d) return;
    CHECK(offered(r.f.d) == 0);
    CHECK(summarize(&r.bob, 1, OCW_SUM_TODAY, 0, 0, &s) == 0 && s.status == OCW_SUM_UNAVAILABLE && !strcmp(s.body, "Summaries are not turned on."));
    room_close(&r);

    stub_summary *st = stub_summary_start();
    CHECK(st != NULL);
    if (!st) return;
    stub_summary_standing(st, FINAL_ANSWER);
    CHECK(sum_open(&r, st, NULL) == 0);
    if (r.f.d) {
        CHECK(offered(r.f.d) == 1);
        CHECK(chan_post(&r.carol, 1, "Shall we launch on Friday?") == 0 && chan_post(&r.bob, 1, "Friday works for me.") == 0);
        CHECK(summarize(&r.dave, 1, OCW_SUM_TODAY, 0, 0, &s) == 0);
        CHECK(s.status == OCW_SUM_OK && strstr(s.body, "The launch was planned for Friday") && s.summary_id);
        /* Logged call by call and request by request; the tokens it read kept with it. */
        CHECK(logged_d(r.f.d, "summary: call final in #general: ") && logged_d(r.f.d, " tokens in, ") &&
              logged_d(r.f.d, "summary: request 1 spent ") && logged_d(r.f.d, "summary: request 1 answered after "));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM summary_nodes WHERE tokens_in > 0") >= 1);
        {
            char *last = stub_summary_last(st);
            CHECK(last && strstr(last, "\"model\":\"stub-model\"") && stub_summary_count(st) >= 1);   /* asked of the hosted model named */
            free(last);
            char *lg = stub_http_log(st->http);                 /* with its key, and the messages */
            CHECK(lg && strstr(lg, "Bearer stub-key") && strstr(lg, "Friday works for me."));
            free(lg);
        }
        /* A DM too. */
        ocw_channel_info dm;
        CHECK(dm_with(&r.carol, r.bob.id, &dm) == 0);
        CHECK(chan_post(&r.carol, dm.channel_id, "The launch is Friday.") == 0);
        CHECK(summarize(&r.bob, dm.channel_id, OCW_SUM_TODAY, 0, 0, &s) == 0 && s.status == OCW_SUM_OK);
        room_close(&r);
    }
    stub_summary_stop(st);
}

/* A room summarizing through a fresh stub that answers FINAL_ANSWER; the stub in *st. */
static int sum_room(room *r, stub_summary **st, const char *const *extra) {
    *st = stub_summary_start();
    if (!*st) return -1;
    stub_summary_standing(*st, FINAL_ANSWER);
    return sum_open(r, *st, extra);
}

static void sum_close(room *r, stub_summary *st) {
    room_close(r);
    stub_summary_stop(st);
}

static long long q1(ui_daemon *d, const char *fmt, unsigned long long a) {
    char sql[300];
    snprintf(sql, sizeof sql, fmt, a);
    return ui_db_int(d, sql);
}

/* spans:
 * - Spans: unread, today, since yesterday, last 7 days, or a date range, in your time zone. (All clients)
 * - A range must end after it starts. (All clients)
 * - A span with no messages gives an empty summary, not an error. (All clients)
 * - Summaries cover people's and integrations' posts, never deleted messages or call events. (Server)
 * - Encrypted conversations cannot be summarized. (All clients)
 * - The same messages with different bounds or time zone make distinct summaries. (Server)
 * - A refused summary says "You cannot read that conversation." or "The summary could not be made." (All clients)
 */
static void test_spans(void) {
    room r;
    stub_summary *st;
    sum_t s;
    CHECK(sum_room(&r, &st, NULL) == 0);
    if (!r.f.d) { stub_summary_stop(st); return; }
    const uint64_t day = 86400000ull, now = r.f.now ? r.f.now : 1767268800000ull;
    uint64_t today = now - now % day;
    CHECK(chan_post(&r.carol, 1, "Shall we launch on Friday?") == 0 && chan_post(&r.bob, 1, "Friday works for me.") == 0);
    uint64_t gone = 0;
    CHECK(chan_post(&r.bob, 1, "A secret plan nobody should read.") == 0);
    gone = newest_in(r.f.d, 1);
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_delete dl = { 1, gone };
        CHECK(ocw_encode_delete(&w, r.bob.w.version, &dl) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
    }
    CHECK(chan_post(&r.carol, 1, "Call ended after a while") == 0);
    {
        char sql[160];
        snprintf(sql, sizeof sql, "UPDATE messages SET kind=%u WHERE id=%llu", OCW_MSG_KIND_CALL, (unsigned long long)newest_in(r.f.d, 1));
        CHECK(db_as_left(r.f.d, sql) == 0 && room_back(&r) == 0);
    }
    /* Each span, its bounds the reader's days. */
    CHECK(summarize(&r.dave, 1, OCW_SUM_TODAY, 0, 0, &s) == 0 && s.status == OCW_SUM_OK && s.start_ms == today);
    {
        char *lg = stub_http_log(st->http);                 /* not the deleted one, nor the call */
        CHECK(lg && strstr(lg, "Friday works for me.") && !strstr(lg, "secret plan") && !strstr(lg, "Call ended"));
        free(lg);
    }
    CHECK(summarize(&r.dave, 1, OCW_SUM_DAILY, 0, 0, &s) == 0 && s.status == OCW_SUM_OK && s.start_ms == today - day);
    CHECK(summarize(&r.dave, 1, OCW_SUM_WEEK, 0, 0, &s) == 0 && s.status == OCW_SUM_OK && s.start_ms == today - 6 * day && s.end_ms == today + day);
    CHECK(summarize(&r.dave, 1, OCW_SUM_UNREAD, 0, 0, &s) == 0 && s.status == OCW_SUM_OK);
    CHECK(summarize(&r.dave, 1, OCW_SUM_RANGE, today, now + 1, &s) == 0 && s.status == OCW_SUM_OK && s.start_ms == today);
    /* A range the wrong way round, or empty: refused. */
    CHECK(summarize(&r.dave, 1, OCW_SUM_RANGE, today, today, &s) == 0 && s.status == OCW_SUM_FAILED);
    CHECK(summarize(&r.dave, 1, OCW_SUM_RANGE, today, today - day, &s) == 0 && s.status == OCW_SUM_FAILED);
    /* A conversation she cannot read: refused, said. */
    {
        ocw_channel_info priv;
        CHECK(ch_create(&r.carol, "quiet", 0, &priv) == 0 && chan_post(&r.carol, priv.channel_id, "just us") == 0);
        CHECK(summarize(&r.dave, priv.channel_id, OCW_SUM_TODAY, 0, 0, &s) == 0 && s.status == OCW_SUM_FORBIDDEN && !strcmp(s.body, "You cannot read that conversation."));
    }
    /* Nothing in it: an empty summary, no call made. */
    int calls = stub_summary_count(st);
    CHECK(summarize(&r.dave, 1, OCW_SUM_RANGE, today - 3 * day, today - 2 * day, &s) == 0 && s.status == OCW_SUM_OK);
    CHECK(stub_summary_count(st) == calls && strstr(s.body, "\"count\":0"));
    /* Another time zone: its own day, its own summary. */
    long long periods = ui_db_int(r.f.d, "SELECT COUNT(*) FROM summary_nodes");
    CHECK(db_as_left(r.f.d, "UPDATE users SET tz_offset_min=-300 WHERE subject='local:alice'") == 0 && room_back(&r) == 0);
    CHECK(summarize(&r.alice, 1, OCW_SUM_TODAY, 0, 0, &s) == 0 && s.status == OCW_SUM_OK && s.start_ms == today + 300 * 60000ull);   /* her midnight, 05:00 UTC */
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM summary_nodes") > periods);
    sum_close(&r, st);
}

/* reuse:
 * - A stored summary is reused while the summarizer's version is unchanged. (Server)
 * - Everything already summarized is reused, so overlapping requests share work. (Server)
 * - Any change to a message removes the summaries built on it. (Server)
 * - A summary is stored only if every message it was built from is unchanged. (Server)
 */
static void test_reuse(void) {
    room r;
    stub_summary *st;
    sum_t s, s2;
    CHECK(sum_room(&r, &st, NULL) == 0);
    if (!r.f.d) { stub_summary_stop(st); return; }
    CHECK(chan_post(&r.carol, 1, "Shall we launch on Friday?") == 0 && chan_post(&r.bob, 1, "Friday works for me.") == 0);
    uint64_t m = newest_in(r.f.d, 1);
    CHECK(summarize(&r.dave, 1, OCW_SUM_TODAY, 0, 0, &s) == 0 && s.status == OCW_SUM_OK);
    int calls = stub_summary_count(st);
    /* Again, and by someone else: the same summary, no call. */
    CHECK(summarize(&r.dave, 1, OCW_SUM_TODAY, 0, 0, &s2) == 0 && s2.summary_id == s.summary_id);
    CHECK(summarize(&r.alice, 1, OCW_SUM_TODAY, 0, 0, &s2) == 0 && s2.summary_id == s.summary_id && stub_summary_count(st) == calls);
    /* A message edited: what was built on it goes, and the next is made again. */
    {
        uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_edit ed = { 1, m, ocw_slice_str("Friday works for me, after lunch.") };
        CHECK(ocw_encode_edit(&w, r.bob.w.version, &ed) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
    }
    synced(&r.alice);
    CHECK(q1(r.f.d, "SELECT COUNT(*) FROM summary_nodes WHERE id=%llu", s.summary_id) == 0);
    CHECK(summarize(&r.dave, 1, OCW_SUM_TODAY, 0, 0, &s2) == 0 && s2.status == OCW_SUM_OK && s2.summary_id != s.summary_id);
    CHECK(stub_summary_count(st) > calls);
    {
        char *last = stub_http_log(st->http);
        CHECK(last && strstr(last, "after lunch."));
        free(last);
    }
    sum_close(&r, st);
}

/* The place SUMMARY_QUEUED gives request `req` on `p` (0: being made), or -1. */
static int queued_at(person *p, uint32_t req) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    for (int i = 0; i < 1000; i++) {
        ocw_header hd; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &hd, &r);
        if (t < 0) return -1;
        ocw_summary_queued q;
        if (t == OCW_MSG_SUMMARY_QUEUED && ocw_decode_summary_queued(&r, &q) == OCW_OK && q.req_id == req) return q.position;
    }
    return -1;
}

/* the_queue:
 * - Requests wait in a queue that survives restarts, oldest first, up to 64. (Server)
 * - Summary requests are queued in order; a full queue is refused. (All clients)
 * - Waiting requests see their place in the queue, or "starting" while the summarizer comes up. (All clients)
 * - Asking again for the same span, from any device, joins the waiting request. (All clients)
 * - Cancelling answers "Summary canceled." and stops one in progress. (All clients)
 * - A person can stop watching a summary, and be told when it is ready, or cancel it. (All clients)
 * - A finished summary goes to the screen that asked, or else a notice goes to all the person's devices. (All clients)
 * - A ready notice reaches every device, and sign-in, until seen. (All clients)
 * - Unseen summary notices arrive at sign-in, oldest first. (All clients)
 * - A person can open a summary-ready notice or dismiss it. (All clients)
 * - Opening a notice shows the summary or why it failed; one no longer kept says "This summary is no longer kept." (All clients)
 * - A failed summary can be retried over the same span. (All clients)
 * - Summaries made while a person was away are waiting for them when they sign in. (All clients)
 * - A full queue says "Too many summaries are being made; try again shortly." (All clients)
 */
static void test_the_queue(void) {
    room r;
    stub_summary *st;
    sum_t s;
    CHECK(sum_room(&r, &st, NULL) == 0);
    if (!r.f.d) { stub_summary_stop(st); return; }
    CHECK(chan_post(&r.carol, 1, "Shall we launch on Friday?") == 0 && chan_post(&r.bob, 1, "Friday works for me.") == 0);
    /* Told its place while it waits. */
    CHECK(summarize(&r.dave, 1, OCW_SUM_WEEK, 0, 0, &s) == 0 && s.status == OCW_SUM_OK && s.queued >= 1 && s.last_pos == 0);
    /* Stopped watching: made all the same, and told as a notice on every device. */
    person d2;
    CHECK(person_in(&d2, r.f.d, "dave") == 0);
    uint32_t req = ++g_req;
    stub_summary_hold(st, 1);                                   /* still being made when he stops watching */
    CHECK(sum_send(&r.dave, OCW_MSG_SUMMARIZE, req, 1, OCW_SUM_DAILY, 0, 0) == 0);
    stub_summary_until_waiting(st);
    CHECK(sum_send(&r.dave, OCW_MSG_SUMMARY_DETACH, req, 0, 0, 0, 0) == 0);
    stub_summary_hold(st, 0);
    ocw_summary_ready nt; memset(&nt, 0, sizeof nt);
    {
        static uint8_t fr[OCW_MAX_FRAME_SIZE];
        ocw_header hd; ocw_rbuf rr;
        CHECK(ui_wire_until(&d2.w, OCW_MSG_SUMMARY_READY, fr, sizeof fr, &hd, &rr) == OCW_MSG_SUMMARY_READY && ocw_decode_summary_ready(&rr, &nt) == OCW_OK);
        CHECK(nt.status == OCW_SUM_OK && nt.channel_id == 1 && nt.scope == OCW_SUM_DAILY && nt.notice_id);
    }
    /* Unseen: again at sign-in. Opened: the summary; then seen, not again. */
    {
        static uint8_t fr[OCW_MAX_FRAME_SIZE];
        ui_wire w; ocw_header hd; ocw_rbuf rr; ocw_summary_ready n2;
        CHECK(ui_wire_signin(&w, r.f.d, "dave", "pw-dave-harness", NULL, NULL, 0) == 0);
        CHECK(ui_wire_until(&w, OCW_MSG_SUMMARY_READY, fr, sizeof fr, &hd, &rr) == OCW_MSG_SUMMARY_READY && ocw_decode_summary_ready(&rr, &n2) == OCW_OK && n2.notice_id == nt.notice_id);
        ui_wire_close(&w);
    }
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        uint32_t oq = ++g_req;
        ocw_summary_open o = { oq, nt.notice_id };
        CHECK(ocw_encode_summary_open(&w, r.dave.w.version, &o) == OCW_OK && ui_wire_send(&r.dave.w, buf, w.len) == 0);
        CHECK(sum_wait(&r.dave, oq, &s) == 0 && s.status == OCW_SUM_OK && strstr(s.body, "The launch was planned"));
        static uint8_t fr[OCW_MAX_FRAME_SIZE];
        ui_wire w2; ocw_header hd; ocw_rbuf rr;
        CHECK(ui_wire_signin(&w2, r.f.d, "dave", "pw-dave-harness", NULL, NULL, 0) == 0);
        CHECK(ui_wire_sync(&w2, OCW_MSG_SUMMARY_READY, fr, sizeof fr, &hd, &rr) <= 0);
        ui_wire_close(&w2);
    }
    /* The model held mid-call: what is asked meanwhile waits its turn, told its place. */
    CHECK(chan_post(&r.carol, 1, "One more thing for the week.") == 0);
    stub_summary_hold(st, 1);
    uint32_t first = ++g_req;
    CHECK(sum_send(&r.alice, OCW_MSG_SUMMARIZE, first, 1, OCW_SUM_RANGE, 1767268800000ull - 2 * 86400000ull, 1767268800000ull + 5) == 0);
    stub_summary_until_waiting(st);
    uint32_t a = ++g_req, b = ++g_req, c = ++g_req;
    CHECK(sum_send(&r.dave, OCW_MSG_SUMMARIZE, a, 1, OCW_SUM_TODAY, 0, 0) == 0 && queued_at(&r.dave, a) == 1);
    CHECK(sum_send(&r.bob, OCW_MSG_SUMMARIZE, c, 1, OCW_SUM_TODAY, 0, 0) == 0 && queued_at(&r.bob, c) == 2);
    /* The same span from his other device: it joins his request, and that device watches it now. */
    CHECK(sum_send(&d2, OCW_MSG_SUMMARIZE, b, 1, OCW_SUM_TODAY, 0, 0) == 0 && queued_at(&d2, b) == 1);
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM summary_requests") == 3);
    /* Cancelled while it waits: "Summary canceled.", and the one behind moves up. */
    CHECK(sum_send(&r.bob, OCW_MSG_SUMMARY_CANCEL, c, 0, 0, 0, 0) == 0);
    CHECK(sum_wait(&r.bob, c, &s) == 0 && s.status == OCW_SUM_CANCELLED && !strcmp(s.body, "Summary canceled."));
    /* Full: sixty-four wait at most; the next is told to try again. */
    {
        int refused = 0, sent = 0;
        uint32_t mine[70];
        const uint64_t day = 86400000ull, now = 1767268800000ull, today = now - now % day;
        for (int k = 0; k < 70 && !refused; k++) {
            uint32_t q = ++g_req;
            CHECK(sum_send(&r.carol, OCW_MSG_SUMMARIZE, q, 1, OCW_SUM_RANGE, today, now + 2 + (uint64_t)k) == 0);
            mine[sent++] = q;
            static uint8_t fr[OCW_MAX_FRAME_SIZE];
            for (int i = 0; i < 100; i++) {
                ocw_header hd; ocw_rbuf rr;
                int t = ui_wire_until(&r.carol.w, 0, fr, sizeof fr, &hd, &rr);
                if (t < 0) break;
                if (t == OCW_MSG_SUMMARY_QUEUED) { ocw_summary_queued qq; if (ocw_decode_summary_queued(&rr, &qq) == OCW_OK && qq.req_id == q) break; }
                if (t == OCW_MSG_SUMMARY) {
                    ocw_summary sm;
                    if (ocw_decode_summary(&rr, &sm) == OCW_OK && sm.req_id == q) {
                        refused = sm.status == OCW_SUM_UNAVAILABLE && sm.body.len && !memcmp(sm.body.ptr, "Too many summaries are being made; try again shortly.", sm.body.len);
                        break;
                    }
                }
            }
        }
        CHECK(refused && ui_db_int(r.f.d, "SELECT COUNT(*) FROM summary_requests") == 64);
        /* Hers cancelled: the queue empties to what was there. */
        for (int k = 0; k + 1 < sent; k++) CHECK(sum_send(&r.carol, OCW_MSG_SUMMARY_CANCEL, mine[k], 0, 0, 0, 0) == 0);   /* the last was refused, not queued */
    }
    stub_summary_hold(st, 0);
    sum_t sa;
    CHECK(sum_wait(&r.alice, first, &sa) == 0 && sa.status == OCW_SUM_OK);
    CHECK(sum_wait(&d2, b, &sa) == 0 && sa.status == OCW_SUM_OK);
    {   /* his first device no longer watches it: nothing comes to it */
        static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header hd; ocw_rbuf rr;
        int got = 0;
        for (int i = 0; i < 200; i++) {
            int t = ui_wire_sync(&r.dave.w, OCW_MSG_SUMMARY, fr, sizeof fr, &hd, &rr);
            if (t <= 0) break;
            ocw_summary sm;
            if (ocw_decode_summary(&rr, &sm) == OCW_OK && sm.req_id == a) got = 1;
        }
        CHECK(!got);
    }
    /* Failed: said; asked again, made. */
    {
        for (int k = 0; k < 400 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM summary_requests") > 0; k++) synced(&r.alice);
        synced(&r.carol);                                   /* the queue's moves told to her, read */
        CHECK(chan_post(&r.carol, 1, "And a final note.") == 0);
        stub_summary_answer(st, 400, "the request was refused", NULL);   /* not one to wait and retry */
        CHECK(summarize(&r.dave, 1, OCW_SUM_TODAY, 0, 0, &s) == 0 && s.status == OCW_SUM_FAILED);
        CHECK(summarize(&r.dave, 1, OCW_SUM_TODAY, 0, 0, &s) == 0 && s.status == OCW_SUM_OK);
    }
    ui_wire_close(&d2.w);
    sum_close(&r, st);
}

/* starting:
 * - Summaries are offered only when the summary worker is on. (All clients)
 */
static void test_starting(void) {
    room r;
    stub_summary *st = stub_summary_start();
    CHECK(st != NULL);
    if (!st) return;
    /* The hosted model refuses the first question: summaries do not come up. */
    for (int k = 0; k < 8; k++) stub_summary_answer(st, 400, "no such model", NULL);   /* every probe it tries */
    CHECK(sum_open(&r, st, NULL) == 0);
    if (r.f.d) {
        CHECK(logged_d(r.f.d, "openchimed: summaries are off: the hosted model did not answer: "));
        CHECK(offered(r.f.d) == 0);
        sum_t s;
        CHECK(summarize(&r.dave, 1, OCW_SUM_TODAY, 0, 0, &s) == 0 && s.status == OCW_SUM_UNAVAILABLE);
        CHECK(!strcmp(s.body, "Summaries are not turned on."));   /* after: off, as if never on */
        room_close(&r);
    }
    stub_summary_stop(st);
}

/* The next SUMMARY_READY on `p`: 0 with it in `n`. */
static int next_notice(person *p, ocw_summary_ready *n) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    ocw_header hd; ocw_rbuf r;
    return ui_wire_until(&p->w, OCW_MSG_SUMMARY_READY, fr, sizeof fr, &hd, &r) == OCW_MSG_SUMMARY_READY &&
           ocw_decode_summary_ready(&r, n) == OCW_OK ? 0 : -1;
}

/* notices:
 * - Waiting summary requests survive a restart and arrive as notices when made. (Server)
 * - Closing the app does not stop a summary; it arrives as a notice. (All clients)
 * - A summary notice is removed a day after it was seen; unseen ones stay. (Server)
 * - Opening a notice shows the summary or why it failed; one no longer kept says "This summary is no longer kept." (All clients)
 * - A failed summary keeps the pieces it finished for the next try. (Server)
 */
static void test_notices(void) {
    room r;
    stub_summary *st;
    static const char *idle[] = { "OPENCHIME_DEV_HARNESS_LOAD=cpu=1,mem=8000,net=0", NULL };   /* a quiet machine: work nobody watches may run */
    CHECK(sum_room(&r, &st, idle) == 0);
    if (!r.f.d) { stub_summary_stop(st); return; }
    CHECK(chan_post(&r.carol, 1, "Shall we launch on Friday?") == 0 && chan_post(&r.bob, 1, "Friday works for me.") == 0);
    /* Left waiting by the daemon before: made after the restart, told at sign-in. */
    {
        char sql[400];
        const uint64_t day = 86400000ull, now = 1767268800000ull, today = now - now % day;
        snprintf(sql, sizeof sql, "INSERT INTO summary_requests (conn_id, req_id, user_id, channel_id, scope, start_ms, end_ms, tz_offset_min, created_at_ms) "
                 "VALUES (77, 9, %llu, 1, %d, %llu, %llu, 0, %llu)", (unsigned long long)r.dave.id, OCW_SUM_TODAY,
                 (unsigned long long)today, (unsigned long long)(now + 1), (unsigned long long)now);
        CHECK(db_as_left(r.f.d, sql) == 0 && room_back(&r) == 0);
    }
    CHECK(ui_daemon_clock(r.f.d, 3000) == 0);
    ocw_summary_ready n;
    CHECK(next_notice(&r.dave, &n) == 0 && n.status == OCW_SUM_OK && n.channel_id == 1 && n.scope == OCW_SUM_TODAY);
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM summary_requests") == 0);
    /* Dismissed: seen, kept a day, then gone; opened after, no longer kept. */
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_summary_dismiss dm = { n.notice_id };
        CHECK(ocw_encode_summary_dismiss(&w, r.dave.w.version, &dm) == OCW_OK && quiet(&r.dave, buf, w.len) == 0);
    }
    CHECK(q1(r.f.d, "SELECT COUNT(*) FROM summary_notices WHERE id=%llu AND seen_at_ms IS NOT NULL", n.notice_id) == 1);
    CHECK(ui_daemon_clock(r.f.d, 24ull * 3600 * 1000 + 600000) == 0);
    synced(&r.alice);
    CHECK(q1(r.f.d, "SELECT COUNT(*) FROM summary_notices WHERE id=%llu", n.notice_id) == 0);
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        uint32_t oq = ++g_req;
        ocw_summary_open o = { oq, n.notice_id };
        sum_t s;
        CHECK(ocw_encode_summary_open(&w, r.dave.w.version, &o) == OCW_OK && ui_wire_send(&r.dave.w, buf, w.len) == 0);
        CHECK(sum_wait(&r.dave, oq, &s) == 0 && !strcmp(s.body, "This summary is no longer kept."));
    }
    /* Unseen: kept past the day. */
    {
        uint32_t req = ++g_req;
        CHECK(chan_post(&r.carol, 1, "A new day's news.") == 0);
        stub_summary_hold(st, 1);                               /* still being made when he stops watching */
        CHECK(sum_send(&r.dave, OCW_MSG_SUMMARIZE, req, 1, OCW_SUM_TODAY, 0, 0) == 0);
        stub_summary_until_waiting(st);
        CHECK(sum_send(&r.dave, OCW_MSG_SUMMARY_DETACH, req, 0, 0, 0, 0) == 0);
        stub_summary_hold(st, 0);
        ocw_summary_ready n2;
        CHECK(next_notice(&r.dave, &n2) == 0);
        CHECK(ui_daemon_clock(r.f.d, 2 * 24ull * 3600 * 1000) == 0);
        synced(&r.alice);
        CHECK(q1(r.f.d, "SELECT COUNT(*) FROM summary_notices WHERE id=%llu", n2.notice_id) == 1);
    }
    /* Asked, then the asker's connection closed before it began: nobody watches it, it is made all the same and told as a notice. */
    {
        person p;
        CHECK(person_in(&p, r.f.d, "bob") == 0);
        stub_summary_hold(st, 1);
        uint32_t first = ++g_req, later = ++g_req;
        CHECK(sum_send(&r.alice, OCW_MSG_SUMMARIZE, first, 1, OCW_SUM_RANGE, 1767225600000ull, 1767268800000ull + 99) == 0);
        stub_summary_until_waiting(st);
        CHECK(sum_send(&p, OCW_MSG_SUMMARIZE, later, 1, OCW_SUM_WEEK, 0, 0) == 0 && queued_at(&p, later) == 1);
        ui_wire_close(&p.w);
        stub_summary_hold(st, 0);
        sum_t s;
        CHECK(sum_wait(&r.alice, first, &s) == 0);
        synced(&r.alice);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM summary_requests") == 0);
        for (int k = 0; k < 400 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM summary_notices WHERE scope=1") == 0; k++) { synced(&r.alice); ui_daemon_clock(r.f.d, 2000); }
        CHECK(q1(r.f.d, "SELECT COUNT(*) FROM summary_notices WHERE scope=1 AND user_id=%llu", r.bob.id) == 1);
    }
    sum_close(&r, st);
}

static int step_c(room *r, ui_client *c, uint64_t ms) {
    ui_client *cs[1] = { c };
    return ui_advance(r->f.d, cs, 1, ms, 100);
}

/* The Summarize menu's `item`, chosen. */
static int summarize_menu(ui_client *c, const char *item) {
    char id[64];
    if (ui_click_id(c, "header.summarize") != 0 || ui_sync(c) != 0) return -1;
    if (!menu_id_named(c, item, id, sizeof id)) return -1;
    return ui_click_id(c, id);
}

/* daily_recap_app:
 * - "Add to my daily recap" on a channel's menu puts it in the person's daily recap, which Preferences → Notifications → Per-conversation levels lists with its days and time; Edit sets them. (Desktop)
 * - At the person's time on a chosen day, the daemon posts one "Daily recap" into their notes-to-self conversation, each chosen channel with something new by name and its summary. (All clients)
 */
static void test_daily_recap_app(void) {
    room r;
    stub_summary *st;
    CHECK(sum_room(&r, &st, NULL) == 0);
    if (!r.f.d) { stub_summary_stop(st); return; }
    CHECK(chan_post(&r.carol, 1, "Shall we launch on Friday?") == 0 && chan_post(&r.bob, 1, "Friday works for me.") == 0);
    ui_client *c = app_as(&r, "dave");
    CHECK(c != NULL);
    if (c) {
        char nm[300];
        /* From the channel's menu. */
        CHECK(open_conv(c, 1) == 0 && conv_menu(c, 1) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "menu.92", nm, sizeof nm) && strstr(nm, "Add to my daily recap"));
        CHECK(ui_click_id(c, "menu.92") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM recap_channels") != 1; k++) step_c(&r, c, 100);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM recap_channels") == 1);
        /* In Preferences: listed with its days and time; set to every day at 00:00, so it is due now. */
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.70") == 0 && ui_click_id(c, "prefs.cat.notifications") == 0 &&
              ui_click_id(c, "prefs.levels.0") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && !(ui_tree_has(c, "notify.recap.text", nm, sizeof nm) && strstr(nm, "#general")); k++) step_c(&r, c, 100);
        CHECK_SCREEN(c, ui_tree_has(c, "notify.recap.text", nm, sizeof nm) && strstr(nm, "#general") && strstr(nm, "Weekdays at 08:00"));
        CHECK(ui_check(c, "summaries", "daily_recap_prefs", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "notify.recap") == 0 && ui_sync(c) == 0 && field_type(c, "00:00") == 0 &&
              ui_click_id(c, "form.1.1") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && !(ui_tree_has(c, "notify.recap.text", nm, sizeof nm) && strstr(nm, "Every day at 00:00")); k++) step_c(&r, c, 100);
        CHECK_SCREEN(c, ui_tree_has(c, "notify.recap.text", nm, sizeof nm) && strstr(nm, "Every day at 00:00"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* The daemon's tick: the recap is made and posted where only dave reads it. */
        long long v = 0;
        for (int k = 0; k < 120 && (v = ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT) LIKE '**Daily recap**%#general%'")) != 1; k++)
            step_c(&r, c, 1000);
        CHECK(v == 1);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages m JOIN channels ch ON ch.id=m.channel_id WHERE ch.kind='dm' AND "
                                "CAST(m.body AS TEXT) LIKE '**Daily recap**%' AND (SELECT COUNT(*) FROM channel_members cm "
                                "WHERE cm.channel_id=ch.id)=1") == 1);
        /* In dave's sidebar now, where it is opened. */
        uint64_t self = (uint64_t)ui_db_int(r.f.d, "SELECT channel_id FROM messages WHERE CAST(body AS TEXT) LIKE '**Daily recap**%'");
        char conv[48];
        snprintf(conv, sizeof conv, "conv.%llu", (unsigned long long)self);
        for (int k = 0; k < 40 && !ui_tree_has(c, conv, NULL, 0); k++) step_c(&r, c, 200);
        CHECK_SCREEN(c, ui_tree_has(c, conv, NULL, 0));
        CHECK(open_conv(c, self) == 0);
        for (int k = 0; k < 40 && !ui_shows(c, "Daily recap"); k++) step_c(&r, c, 200);
        CHECK_SCREEN(c, ui_shows(c, "Daily recap") && ui_shows(c, "#general"));
        CHECK(ui_check(c, "summaries", "daily_recap_posted", &UI_DEFAULT) == 0);
    }
    if (c) CHECK(ui_check(c, "summaries", "daily_recap_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
    stub_summary_stop(st);
}

/* thread_app:
 * - A thread pane offers Summarize thread where summaries are on; the summary opens in the summary pane, titled as the thread's. (Desktop)
 */
static void test_thread_app(void) {
    room r;
    stub_summary *st;
    CHECK(sum_room(&r, &st, NULL) == 0);
    if (!r.f.d) { stub_summary_stop(st); return; }
    CHECK(chan_post(&r.carol, 1, "Shall we launch on Friday?") == 0);
    uint64_t root = (uint64_t)ui_db_int(r.f.d, "SELECT MAX(id) FROM messages WHERE channel_id=1 AND parent_id IS NULL");
    CHECK(chan_reply(&r.bob, 1, root, 0, "Friday works for me.") == 0);
    ui_client *c = app_as(&r, "dave");
    CHECK(c != NULL);
    if (c) {
        char id[64];
        CHECK(open_conv(c, 1) == 0);
        snprintf(id, sizeof id, "message.%llu.thread", (unsigned long long)root);
        for (int k = 0; k < 40 && !ui_tree_has(c, id, NULL, 0); k++) { ui_sync(c); ui_clock_advance(c, 50); }
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "thread.summarize", NULL, 0));
        CHECK(ui_click_id(c, "thread.summarize") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 60 && !ui_shows(c, "Summary of a thread in #general"); k++) step_c(&r, c, 100);
        CHECK_SCREEN(c, ui_shows(c, "Summary of a thread in #general"));
        CHECK(ui_check(c, "summaries", "thread_summary", &UI_DEFAULT) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM summary_nodes WHERE kind=3 AND root_id IS NOT NULL") >= 1);
    }
    if (c) CHECK(ui_check(c, "summaries", "thread_app_end", &UI_DEFAULT) == 0);
    room_close(&r);
    stub_summary_stop(st);
}

/* summary_app:
 * - The header's Summarize button opens a menu of spans. (Desktop)
 * - The Summarize menu offers unread, today, daily, past week and a custom range. (Desktop)
 * - The menu offers "Unread", "Today", "Since yesterday", "Last 7 days" and "Custom date range". (All clients)
 * - Starting a summary opens the pane beside the conversation. (Desktop)
 * - While it is made, the pane shows what and where it stands, with "Notify me when ready" and "Cancel". (Desktop)
 * - Waiting shows "Waiting: N request(s) ahead of yours.", or that the summarizer is starting or working ("This can take a few minutes."). (All clients)
 * - The summary is "of #channel" or "of @person". (Desktop)
 * - The footer says "AI-generated summarization may be inaccurate." (Desktop)
 * - The header shows the dates, message count and up to three posters' faces. (Desktop)
 * - Posters show as mentions and citations [n] in accent. (Desktop)
 * - Topic details open and close per summary. (Desktop)
 * - A summary pane closes when you leave its conversation. (Desktop)
 */
static void test_summary_app(void) {
    room r;
    stub_summary *st;
    CHECK(sum_room(&r, &st, NULL) == 0);
    if (!r.f.d) { stub_summary_stop(st); return; }
    CHECK(chan_post(&r.carol, 1, "Shall we launch on Friday?") == 0 && chan_post(&r.bob, 1, "Friday works for me.") == 0);
    ui_client *c = app_as(&r, "dave");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "header.summarize") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Unread") && ui_shows(c, "Today") && ui_shows(c, "Since yesterday") &&
                        ui_shows(c, "Last 7 days") && ui_shows(c, "Custom date range"));
        CHECK(ui_check(c, "summaries", "summarize_menu", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* Held: the pane says what it makes and where it stands. */
        stub_summary_hold(st, 1);
        CHECK(summarize_menu(c, "Today") == 0);
        stub_summary_until_waiting(st);
        for (int k = 0; k < 6; k++) ui_clock_advance(c, 50);
        CHECK_SCREEN(c, ui_shows(c, "Summarizing today in #general") && ui_shows(c, "This can take a few minutes.") &&
                        ui_tree_has(c, "summary.notify", NULL, 0) && ui_tree_has(c, "summary.cancel", NULL, 0));
        CHECK(ui_check(c, "summaries", "summary_working", &UI_DEFAULT) == 0);
        stub_summary_hold(st, 0);
        for (int k = 0; k < 60 && !ui_shows(c, "The launch was planned for Friday."); k++) step_c(&r, c, 100);
        CHECK_SCREEN(c, ui_shows(c, "The launch was planned for Friday.") && ui_shows(c, "Summary of #general") &&
                        ui_shows(c, "AI-generated summarization may be inaccurate.") && ui_shows(c, "Launch plan") &&
                        ui_tree_has(c, "summary.cite.1", NULL, 0) && ui_tree_has(c, "summary.topic.0", NULL, 0));
        /* A topic's chevron closes its details and opens them again. */
        {
            char nm[120];
            CHECK(ui_tree_has(c, "summary.topic.0", nm, sizeof nm) && strstr(nm, "details shown"));
            CHECK(ui_click_id(c, "summary.topic.0") == 0 && ui_sync(c) == 0 && ui_tree_has(c, "summary.topic.0", nm, sizeof nm) && strstr(nm, "details hidden"));
            CHECK(ui_click_id(c, "summary.topic.0") == 0 && ui_sync(c) == 0);
        }
        CHECK(ui_check(c, "summaries", "summary_done", &UI_DEFAULT) == 0);   /* the header's dates, count and faces; the citation in accent */
        /* Leaving the conversation closes it. */
        {
            ocw_channel_info side;
            CHECK(ch_create(&r.dave, "side", 1, &side) == 0 && ui_sync(c) == 0 && open_conv(c, side.channel_id) == 0);
            CHECK_SCREEN(c, !ui_shows(c, "Summary of #general"));
        }
        CHECK(ui_check(c, "summaries", "summary_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    }
    sum_close(&r, st);
}

/* file_app:
 * - A text file or snippet's menu offers "Summarize <name>" where summaries are on; its summary opens in the pane, titled with the file's name. (Desktop)
 * - A text file of up to 1 MB can be summarized, from its text, the same way a conversation is; asked again, the stored summary answers. (All clients)
 */
static void test_file_app(void) {
    room r;
    stub_summary *st;
    CHECK(sum_room(&r, &st, NULL) == 0);
    if (!r.f.d) { stub_summary_stop(st); return; }
    const char *text = "Launch plan: we ship on Friday after the last review. Friday was agreed.";
    uint64_t aid = 0;
    CHECK(upload_as(&r.bob, 1, "quote.txt", "text/plain", text, strlen(text), &aid) == 0);
    {
        uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_send sd; memset(&sd, 0, sizeof sd);
        sd.channel_id = 1; sd.idem[0] = 0x64; sd.body = ocw_slice_str("the plan, as a file"); sd.n_attach = 1; sd.attach_ids[0] = aid;
        CHECK(ocw_encode_send(&w, r.bob.w.version, &sd) == OCW_OK && ui_wire_send(&r.bob.w, buf, w.len) == 0);
        synced(&r.bob);
    }
    uint64_t mid = newest_in(r.f.d, 1);
    ui_client *c = app_as(&r, "dave");
    CHECK(c != NULL);
    if (c) {
        char nm[200];
        CHECK(open_conv(c, 1) == 0 && lands_soon(c, mid, 40) && msg_menu(c, mid) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "menu.70", nm, sizeof nm) && !strcmp(nm, "Summarize quote.txt"));
        CHECK(ui_click_id(c, "menu.70") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 60 && !ui_shows(c, "The launch was planned for Friday."); k++) step_c(&r, c, 100);
        CHECK_SCREEN(c, ui_shows(c, "The launch was planned for Friday.") && ui_shows(c, "Summary of quote.txt"));
        CHECK(ui_check(c, "summaries", "file_summary", &UI_DEFAULT) == 0);
        /* Asked again, by someone else over the wire: the stored one, the
         * model not asked again. */
        int calls = stub_summary_count(st);
        CHECK(calls >= 1);
        static sum_t a;
        uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        uint32_t req = ++g_req;
        ocw_summarize q = { req, 1, OCW_SUM_FILE, 0, 0, 0, aid };
        CHECK(ocw_encode_summarize(&w, r.carol.w.version, &q) == OCW_OK && ui_wire_send(&r.carol.w, buf, w.len) == 0);
        CHECK(sum_wait(&r.carol, req, &a) == 0 && a.status == OCW_SUM_OK && strstr(a.body, "The launch was planned for Friday."));
        CHECK(stub_summary_count(st) == calls);
    }
    if (c) CHECK(ui_check(c, "summaries", "file_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    sum_close(&r, st);
}

/* range_app:
 * - The custom range calendar shows last month and this one, Start focused; future days cannot be picked. (Desktop)
 * - The range calendar shows two months; first click is the start, second the end; future days cannot be picked. (All clients)
 * - Picking or typing fills Start and End; errors read "A date is written YYYY-MM-DD.", "That day has not happened yet.", "The end date is before the start date." (Desktop)
 * - The hint reads "Pick the first day, then the last, or type them as YYYY-MM-DD." (Desktop)
 * - Summarize stays grey until both days are picked. (Desktop)
 * - The range reads "Tue, Sep 15 – Tue, Sep 29, 2026 · 15 days". (Desktop)
 * - Enter summarizes, Esc closes, Tab switches field. (Desktop)
 * - A custom range can be typed as two dates; impossible or reversed dates are refused. (All clients)
 * - Ranges show as "Sep 28 - Oct 5". (All clients)
 * - Empty: "No messages in this span." or "Nothing to summarize in this span: its threads go on past it." (Desktop)
 */
static void test_range_app(void) {
    room r;
    stub_summary *st;
    CHECK(sum_room(&r, &st, NULL) == 0);
    if (!r.f.d) { stub_summary_stop(st); return; }
    CHECK(chan_post(&r.carol, 1, "Shall we launch on Friday?") == 0 && chan_post(&r.bob, 1, "Friday works for me.") == 0);
    ui_client *c = app_as(&r, "dave");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0 && summarize_menu(c, "Custom date range") == 0 && ui_sync(c) == 0);
        /* Last month and this, up to today; nothing to summarize yet; the hint. */
        CHECK_SCREEN(c, ui_shows(c, "December 2025") && ui_shows(c, "January 2026") &&
                        ui_tree_has(c, "sumrange.day.20251201", NULL, 0) && ui_tree_has(c, "sumrange.day.20260101", NULL, 0) &&
                        !ui_tree_has(c, "sumrange.day.20260102", NULL, 0) && !ui_tree_has(c, "modal.button.summarize", NULL, 0) &&
                        ui_shows(c, "Pick the first day, then the last, or type them as YYYY-MM-DD."));
        CHECK(ui_check(c, "summaries", "range_card", &UI_DEFAULT) == 0);
        /* Typed: wrong, then a day still to come; each said. */
        CHECK(ui_text(c, "2026-13-40") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "A date is written YYYY-MM-DD."));
        for (int k = 0; k < 12; k++) ui_key(c, "Backspace", 0, 0);
        CHECK(ui_text(c, "2026-01-09") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "That day has not happened yet."));
        for (int k = 0; k < 12; k++) ui_key(c, "Backspace", 0, 0);
        /* Start, Tab, an end before it. */
        CHECK(ui_text(c, "2026-01-01") == 0 && ui_key(c, "Tab", 0, 0) == 0 && ui_text(c, "2025-12-30") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "The end date is before the start date.") && !ui_tree_has(c, "modal.button.summarize", NULL, 0));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "sumrange.prev", NULL, 0));                     /* Esc closed it */
        /* Picked: the first click the start, the second the end; the span said; Enter summarizes it. */
        CHECK(summarize_menu(c, "Custom date range") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "sumrange.day.20251229") == 0 && ui_sync(c) == 0 && !ui_tree_has(c, "modal.button.summarize", NULL, 0));
        CHECK(ui_click_id(c, "sumrange.day.20260101") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "modal.button.summarize", NULL, 0) && ui_shows(c, "4 days"));
        CHECK(ui_check(c, "summaries", "range_picked", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 60 && !ui_shows(c, "The launch was planned for Friday."); k++) step_c(&r, c, 100);
        CHECK_SCREEN(c, ui_shows(c, "The launch was planned for Friday.") && ui_shows(c, "Dec 29 - Jan 1"));
        /* A span with nothing in it: said. */
        CHECK(summarize_menu(c, "Custom date range") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "sumrange.day.20251201") == 0 && ui_sync(c) == 0 && ui_click_id(c, "sumrange.day.20251202") == 0 && ui_sync(c) == 0);
        CHECK(ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && !ui_shows(c, "No messages in this span."); k++) step_c(&r, c, 100);
        CHECK_SCREEN(c, ui_shows(c, "No messages in this span."));
        CHECK(ui_check(c, "summaries", "range_app_end", &UI_DEFAULT) == 0);
    }
    sum_close(&r, st);
}

/* The id of a toast's action `name` (named "<name>: <the toast>"), into `id`: 1 when one shows. */
static int toast_action(ui_client *c, const char *name, char *id, size_t cap) {
    char *t = ui_tree(c);
    int found = 0;
    for (const char *p = t; p && !found && (p = strstr(p, "\"id\":\"toast.")); p++) {
        const char *e = strchr(p + 6, '"');
        const char *nm = strstr(p, "\"name\":\"");
        if (!e || !nm || strncmp(e - 7, ".action", 7)) continue;
        if (!strncmp(nm + 8, name, strlen(name)) && nm[8 + strlen(name)] == ':') { snprintf(id, cap, "%.*s", (int)(e - (p + 6)), p + 6); found = 1; }   /* "View: <its title>" */
    }
    free(t);
    return found;
}

/* notify_app:
 * - Notify me says "We'll let you know when your summary is ready."; Cancel says "Summary canceled." (Desktop)
 * - A ready summary toasts with "View"; a failed one with "Try again". (Desktop)
 * - A finished summary's toast has View; a failed one has Try again. (Desktop)
 * - Notices read "Your summary of #x (Today) is ready" or "Couldn't summarize #x (Today)". (All clients)
 * - Opening a notice shows the summary in its conversation. (Desktop)
 * - Summary notices read "Ready to read." or "Couldn't summarize. Open it to try again." (Desktop)
 * - Asking for a new summary leaves the previous one running unwatched. (All clients)
 */
static void test_notify_app(void) {
    room r;
    stub_summary *st;
    CHECK(sum_room(&r, &st, NULL) == 0);
    if (!r.f.d) { stub_summary_stop(st); return; }
    CHECK(chan_post(&r.carol, 1, "Shall we launch on Friday?") == 0 && chan_post(&r.bob, 1, "Friday works for me.") == 0);
    ui_client *c = app_as(&r, "dave");
    CHECK(c != NULL);
    if (c) {
        char id[64];
        CHECK(open_conv(c, 1) == 0);
        /* Notify me: said; made all the same; told as a toast with View, and in Activity. */
        stub_summary_hold(st, 1);
        CHECK(summarize_menu(c, "Today") == 0);
        stub_summary_until_waiting(st);
        for (int k = 0; k < 4; k++) ui_clock_advance(c, 50);
        CHECK(ui_click_id(c, "summary.notify") == 0);
        for (int k = 0; k < 4; k++) ui_clock_advance(c, 50);
        CHECK_SCREEN(c, ui_shows(c, "We'll let you know when your summary is ready."));
        stub_summary_hold(st, 0);
        for (int k = 0; k < 60 && !toast_action(c, "View", id, sizeof id); k++) step_c(&r, c, 100);
        CHECK_SCREEN(c, ui_shows(c, "Your summary of #general (Today) is ready") && toast_action(c, "View", id, sizeof id));
        CHECK(ui_check(c, "summaries", "summary_ready_toast", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "rail.activity") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Ready to read."));
        CHECK(ui_check(c, "summaries", "summary_in_activity", &UI_DEFAULT) == 0);
        CHECK(toast_action(c, "View", id, sizeof id) && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && !ui_shows(c, "The launch was planned for Friday."); k++) step_c(&r, c, 100);
        CHECK_SCREEN(c, ui_shows(c, "The launch was planned for Friday.") && ui_shows(c, "# general"));
        /* Cancel: said. */
        CHECK(chan_post(&r.carol, 1, "Something else to talk about.") == 0 && ui_sync(c) == 0);
        stub_summary_hold(st, 1);
        CHECK(summarize_menu(c, "Since yesterday") == 0);
        stub_summary_until_waiting(st);
        for (int k = 0; k < 4; k++) ui_clock_advance(c, 50);
        CHECK(ui_click_id(c, "summary.cancel") == 0);
        for (int k = 0; k < 4; k++) ui_clock_advance(c, 50);
        CHECK_SCREEN(c, ui_shows(c, "Summary canceled."));
        stub_summary_hold(st, 0);
        CHECK(ui_sync(c) == 0);
        /* One asked while another is made: the first goes on unwatched, a notice when done. */
        CHECK(chan_post(&r.carol, 1, "Yet another thing.") == 0 && ui_sync(c) == 0);
        stub_summary_hold(st, 1);
        CHECK(summarize_menu(c, "Last 7 days") == 0);
        stub_summary_until_waiting(st);
        for (int k = 0; k < 4; k++) ui_clock_advance(c, 50);
        CHECK(ui_click_id(c, "header.summarize") == 0);
        for (int k = 0; k < 4; k++) ui_clock_advance(c, 50);
        CHECK(menu_id_named(c, "Today", id, sizeof id) && ui_click_id(c, id) == 0);
        for (int k = 0; k < 400 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM summary_requests WHERE state='running' AND conn_id=0") == 0; k++)
            ui_clock_advance(c, 50);                                    /* its detach with the daemon before the model answers */
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM summary_requests WHERE state='running' AND conn_id=0") == 1);
        stub_summary_hold(st, 0);
        for (int k = 0; k < 60 && !ui_shows(c, "Your summary of #general (Last 7 days) is ready"); k++) step_c(&r, c, 100);
        CHECK_SCREEN(c, ui_shows(c, "Your summary of #general (Last 7 days) is ready"));
        /* Failed: Try again, and it is made. */
        CHECK(chan_post(&r.carol, 1, "And one more.") == 0 && ui_sync(c) == 0);
        stub_summary_answer(st, 400, "the request was refused", NULL);
        CHECK(summarize_menu(c, "Today") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && !ui_tree_has(c, "summary.retry", NULL, 0); k++) step_c(&r, c, 100);
        CHECK_SCREEN(c, ui_tree_has(c, "summary.retry", NULL, 0));
        CHECK(ui_check(c, "summaries", "summary_failed", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "summary.retry") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && !ui_shows(c, "The launch was planned for Friday."); k++) step_c(&r, c, 100);
        CHECK_SCREEN(c, ui_shows(c, "The launch was planned for Friday."));
        CHECK(ui_check(c, "summaries", "notify_app_end", &UI_DEFAULT) == 0);
    }
    sum_close(&r, st);
}

int run_summaries_tests(void) {
    printf("summaries: spans, the queue, notices, the summary pane\n");
    if (ui_goldens_ready() != 0) { failures++; return failures; }
    FLOW(availability);
    FLOW(spans);
    FLOW(reuse);
    FLOW(the_queue);
    FLOW(starting);
    FLOW(notices);
    FLOW(summary_app);
    FLOW(range_app);
    FLOW(notify_app);
    FLOW(daily_recap_app);
    FLOW(thread_app);
    FLOW(file_app);
    return failures;
}
