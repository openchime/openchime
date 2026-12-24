/* The terminal client taking part in calls (libs/octui/src/ocui/call.h):
 * starting one from a conversation with the people it offers, answering and
 * declining an invitation, joining and leaving; muting, and the talk key held
 * by its repeats; the line that says who is in it and how they are, as they
 * change; a share said, a recording held until it is seen; and each refusal.
 * The engine and the core are tables that note what they were asked. */
#include "check.h"
#include "ocui/call.h"
#include "ocui/dictate.h"
#include "ocw/protocol.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* --- the engine ------------------------------------------------------------------ */
static struct { int open, closed, muted, ptt, gated, acks, fail; occ_call_stats st; } g_eng;
static void *e_open(void) { if (g_eng.fail) return NULL; g_eng.open++; return &g_eng; }
static void  e_close(void *e) { (void)e; g_eng.closed++; }
static void  e_mute(void *e, int m) { (void)e; g_eng.muted = m; g_eng.st.muted = m; }
static int   e_muted(void *e) { (void)e; return g_eng.muted; }
static void  e_ptt(void *e, int h) { (void)e; g_eng.ptt = h; }
static void  e_stats(void *e, occ_call_stats *o) { (void)e; *o = g_eng.st; }
static int   e_gated(void *e) { (void)e; return g_eng.gated; }
static void  e_ack(void *e) { (void)e; g_eng.acks++; g_eng.gated = 0; }
static const occ_call_media MEDIA = { 0 };
static const occ_call_media *e_media(void) { return &MEDIA; }
static const ocui_engine_ops ENG = { e_open, e_close, e_mute, e_muted, e_ptt, e_stats, e_gated, e_ack, e_media };

/* --- the core --------------------------------------------------------------------- */
static oca_model g_m;
static char g_log[400];                    /* what was asked of it, in order */
static void logf_(const char *s) { strncat(g_log, s, sizeof g_log - strlen(g_log) - 1); }
static const oca_model *c_model(void *x) { (void)x; return &g_m; }
static void c_media(void *x, const occ_call_media *md, void *e) { (void)x; logf_(md == &MEDIA && e == &g_eng ? "media " : !md && !e ? "no-media " : "?? "); }
static void c_start(void *x, uint64_t from, const char *subject, const uint64_t *who, int n) {
    (void)x;
    char b[160]; int o = snprintf(b, sizeof b, "start(%llu,%s", (unsigned long long)from, subject);
    for (int i = 0; i < n; i++) o += snprintf(b + o, sizeof b - (size_t)o, ",%llu", (unsigned long long)who[i]);
    snprintf(b + o, sizeof b - (size_t)o, ") ");
    logf_(b);
}
static void one(const char *what, uint64_t id) { char b[40]; snprintf(b, sizeof b, "%s(%llu) ", what, (unsigned long long)id); logf_(b); }
static void c_join(void *x, uint64_t id)    { (void)x; one("join", id); }
static void c_leave(void *x, uint64_t id)   { (void)x; one("leave", id); }
static void c_decline(void *x, uint64_t id) { (void)x; one("decline", id); }
static const ocui_call_src SRC = { NULL, c_model, c_media, c_start, c_join, c_leave, c_decline };

static int asked(const char *s) { int same = !strcmp(g_log, s); if (!same) printf("    asked: %s\n", g_log); g_log[0] = '\0'; return same; }

enum { ALICE = 1, BOB, CAROL, DAVE };
static void world(ocui_call *c) {
    static const char *const N[4] = { "alice", "bob", "carol", "dave" };
    oca_model_init(&g_m);
    g_m.user_id = ALICE;
    snprintf(g_m.capabilities, sizeof g_m.capabilities, "%s", OCW_CAP_CALLS);
    for (int i = 0; i < 4; i++) {
        oca_ev e; memset(&e, 0, sizeof e);
        e.type = OCA_EV_USER; e.user_id = (uint64_t)i + 1; e.body = strdup(N[i]);
        oca_model_apply(&g_m, &e);
        free(e.body);
    }
    memset(&g_eng, 0, sizeof g_eng);
    g_log[0] = '\0';
    ocui_call_init(c, &ENG, &SRC);
}
static void world_end(ocui_call *c) { ocui_call_drop(c); g_m.n_calls = 0; oca_model_free(&g_m); }

static int line_is(const ocui_call *c, const char *want) {
    char l[700];
    int has = ocui_call_line(c, 1000000 + 192000, l, sizeof l);
    if (strcmp(l, want) != 0) printf("    line: %s\n", l);
    return has == (want[0] != 0) && !strcmp(l, want);
}

/* In call 9 with bob and carol, 3:12 ago. */
static void in_call(void) {
    g_m.in_call = 1; g_m.call_pending = 0;
    memset(&g_m.call, 0, sizeof g_m.call);
    g_m.call.call_id = 9; g_m.call.started_at = 1000000;
    snprintf(g_m.call.subject, sizeof g_m.call.subject, "Lunch plans");
    g_m.call.n_parts = 3; g_m.call.parts[0] = ALICE; g_m.call.parts[1] = BOB; g_m.call.parts[2] = CAROL;
    g_eng.st.active = 1; g_eng.st.n_peers = 2; g_eng.st.peers[0].user_id = BOB; g_eng.st.peers[1].user_id = CAROL;
}

static void chan(uint64_t id, uint8_t kind, uint64_t peer, const char *name) {
    oca_ev e; memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = id; e.op = kind; e.status = 1; e.is_public = 1; e.parent_id = peer; e.body = strdup(name);
    oca_model_apply(&g_m, &e);
    free(e.body); free(e.topic);
}
static void said(uint64_t ch, uint64_t id, uint64_t who) {
    oca_ev e; memset(&e, 0, sizeof e);
    e.type = OCA_EV_MESSAGE; e.channel_id = ch; e.message_id = id; e.author_id = who; e.server_time = id; e.body = strdup("x");
    oca_model_apply(&g_m, &e);
    free(e.body);
}

static void test_start(void) {
    ocui_call c;
    world(&c);
    chan(20, OCW_CHANNEL_KIND, 0, "launch");
    said(20, 1, CAROL); said(20, 2, ALICE); said(20, 3, BOB); said(20, 4, CAROL);
    /* Whom it offers: who spoke last first, each once, not oneself; then the members. */
    uint64_t who[31];
    oca_chan_member mem[3];
    memset(mem, 0, sizeof mem);
    mem[0].user_id = ALICE; mem[1].user_id = DAVE; mem[2].user_id = BOB;
    CHECK(ocui_call_candidates(&g_m, 20, who, 31) == 2 && who[0] == CAROL && who[1] == BOB);
    g_m.chanmem = mem; g_m.n_chanmem = 3; g_m.chanmem_channel = 20;
    CHECK(ocui_call_candidates(&g_m, 20, who, 31) == 3 && who[2] == DAVE && ocui_call_candidates(&g_m, 20, who, 2) == 2);
    g_m.chanmem = NULL; g_m.n_chanmem = 0; g_m.chanmem_channel = 0;
    char about[OCW_CALL_SUBJECT_MAX + 1];
    ocui_call_subject(&g_m, 20, about, sizeof about);
    CHECK(!strcmp(about, "launch"));
    /* The engine plugged in before it is asked; not twice. */
    ocui_call_start(&c, 20, "Lunch plans", who, 2);
    CHECK(asked("media start(20,Lunch plans,3,2) ") && g_eng.open == 1);
    g_m.call_pending = 1;
    CHECK(line_is(&c, "Calling\xE2\x80\xA6") && ocui_call_in(&c));
    ocui_call_start(&c, 20, "Again", who, 1);
    CHECK(asked("") && !strcmp(ocui_call_note(&c), "You are in a call already. Leave it first."));
    in_call();
    CHECK(ocui_call_tick(&c, 1) == 1 && ocui_call_tick(&c, 2) == 0);
    ocui_call_leave(&c);
    CHECK(asked("leave(9) "));
    g_m.in_call = 0;
    CHECK(ocui_call_tick(&c, 3) == 1 && line_is(&c, "") && !ocui_call_in(&c));
    /* Let go: the core's hold on the engine goes first, then the engine. */
    ocui_call_drop(&c);
    CHECK(asked("no-media ") && g_eng.closed == 1);
    world_end(&c);
}

static void test_answer(void) {
    ocui_call c;
    char l[300];
    world(&c);
    CHECK(!ocui_call_invitation(&c) && !ocui_call_invite_line(&c, l, sizeof l));
    oca_call_view *g_calls = g_m.calls;
    g_calls[0].call_id = 8; g_calls[0].starter = DAVE;                       /* going on, but alice is not asked */
    g_calls[1].call_id = 9; g_calls[1].starter = BOB; g_calls[1].n_invited = 1; g_calls[1].invited[0] = ALICE;
    snprintf(g_calls[1].subject, sizeof g_calls[1].subject, "Lunch plans");
    g_m.n_calls = 2;
    CHECK(ocui_call_invitation(&c) == 9 && ocui_call_invite_line(&c, l, sizeof l) &&
          !strcmp(l, "bob is calling: Lunch plans. Ctrl+Y answer, Ctrl+N decline."));
    ocui_call_decline(&c, 9);
    CHECK(asked("decline(9) ") && !g_eng.open);
    ocui_call_join(&c, 9);
    CHECK(asked("media join(9) ") && g_eng.open == 1);
    in_call();
    CHECK(!ocui_call_invitation(&c));                                        /* in it: no longer asked */
    /* Another, joined from this one: out of the first. */
    ocui_call_join(&c, 8);
    CHECK(asked("media leave(9) join(8) ") && g_eng.open == 1);
    ocui_call_join(&c, 9);                                                   /* the one it is in: nothing */
    CHECK(asked(""));
    world_end(&c);
}

static void test_talking(void) {
    ocui_call c;
    world(&c);
    ocui_call_mute_toggle(&c); ocui_call_talk(&c, 5);                        /* in no call: nothing */
    CHECK(!g_eng.muted && !g_eng.ptt);
    ocui_call_join(&c, 9);
    in_call();
    ocui_call_tick(&c, 10);
    /* Who is in it, as they are. */
    CHECK(line_is(&c, "In a call: Lunch plans, 3:12. alice (you), bob, carol."));
    g_eng.st.peers[0].speaking = 1; g_eng.st.peers[1].muted = 1;
    ocui_call_mute_toggle(&c);
    CHECK(g_eng.muted && line_is(&c, "In a call: Lunch plans, 3:12. alice (you, muted), bob (speaking), carol (muted)."));
    /* Held while it repeats, muted; let go when it stops. */
    ocui_call_talk(&c, 1000);
    CHECK(g_eng.ptt && line_is(&c, "In a call: Lunch plans, 3:12. alice (you, talking), bob (speaking), carol (muted)."));
    CHECK(!ocui_call_tick(&c, 1000 + OCUI_TALK_FIRST_MS) && g_eng.ptt);
    ocui_call_talk(&c, 2050); ocui_call_talk(&c, 2100);
    CHECK(!ocui_call_tick(&c, 2100 + OCUI_TALK_REPEAT_MS) && g_eng.ptt);
    CHECK(ocui_call_tick(&c, 2101 + OCUI_TALK_REPEAT_MS) == 1 && !g_eng.ptt && g_eng.muted);
    ocui_call_talk(&c, 5000);                                                /* a tap: the first wait, then gone */
    CHECK(ocui_call_tick(&c, 5001 + OCUI_TALK_FIRST_MS) == 1 && !g_eng.ptt);
    ocui_call_mute_toggle(&c);
    g_eng.st.speaking = 1; g_eng.st.peers[0].speaking = 0; g_m.call.away[2] = 1;
    g_m.call.n_sharers = 2; g_m.call.sharers[0] = CAROL; g_m.call.sharers[1] = ALICE;
    CHECK(!g_eng.muted && line_is(&c, "In a call: Lunch plans, 3:12. alice (you, speaking), bob, carol (reconnecting). carol is sharing their screen."));
    /* A recording is not a person; a device that fails is said. */
    g_m.call.recording = 1; g_m.call.recorder[2] = 1; g_m.call.n_sharers = 0; g_eng.st.mic_error = 1;
    CHECK(line_is(&c, "In a call: Lunch plans, 3:12. Recording. The microphone could not be opened: you can listen, but not be heard. "
                      "alice (you, speaking), bob."));
    /* Held back until it is seen. */
    g_eng.gated = 1;
    CHECK(ocui_call_gated(&c) && line_is(&c, "This call is being recorded. Nothing of yours is sent until you press Ctrl+Y; Ctrl+E leaves."));
    ocui_call_ack(&c);
    CHECK(g_eng.acks == 1 && !ocui_call_gated(&c));
    /* Transcribed: the newest line, for who wants captions; else that it is. */
    g_m.call.tr_on = 1; g_m.call.recording = 0; g_eng.st.mic_error = 0; g_m.n_captions = 2;
    g_m.captions[0].speaker = BOB; snprintf(g_m.captions[0].text, sizeof g_m.captions[0].text, "first");
    g_m.captions[1].speaker = CAROL; snprintf(g_m.captions[1].text, sizeof g_m.captions[1].text, "we ship on friday");
    CHECK(line_is(&c, "In a call: Lunch plans, 3:12. alice (you, speaking), bob. Transcribed."));
    c.captions = 1;
    CHECK(line_is(&c, "In a call: Lunch plans, 3:12. alice (you, speaking), bob. carol: we ship on friday"));
    g_m.n_captions = 0;
    CHECK(line_is(&c, "In a call: Lunch plans, 3:12. alice (you, speaking), bob. Transcribed."));
    g_m.call.tr_on = 0;
    /* Dropped and coming back; then over: the next starts unmuted, the key let go. */
    ocui_call_mute_toggle(&c);
    ocui_call_talk(&c, 9000);
    g_m.in_call = 0; g_m.call_rejoining = 9;
    CHECK(ocui_call_in(&c) && line_is(&c, "Reconnecting to the call\xE2\x80\xA6"));
    g_m.call_rejoining = 0;
    CHECK(ocui_call_tick(&c, 9001) == 1 && !g_eng.ptt && !g_eng.muted);
    world_end(&c);
}

static void test_refused(void) {
    static const struct { uint16_t code; const char *say; } R[] = {
        { OCW_ERR_CALL_FULL, "That call is full." }, { OCW_ERR_CALL_UNAVAILABLE, "Calls are not available right now." },
        { OCW_ERR_CALLS_RESTRICTED, "Only some people can start calls from this channel." }, { OCW_ERR_NOT_IN_CALL, "That call is over." },
        { OCW_ERR_INTERNAL, "The call was refused." } };
    ocui_call c;
    world(&c);
    for (size_t i = 0; i < sizeof R / sizeof R[0]; i++) {
        ocui_call_join(&c, 9);
        CHECK(!ocui_call_note(&c)[0]);                                        /* asking again clears it */
        g_m.call_error = R[i].code; g_m.call_error_seq++;
        CHECK(ocui_call_tick(&c, i) == 1 && !strcmp(ocui_call_note(&c), R[i].say));
    }
    world_end(&c);
    world(&c);
    g_eng.fail = 1;
    ocui_call_join(&c, 9);
    CHECK(asked("") && !strcmp(ocui_call_note(&c), "The call could not be started."));
    g_m.capabilities[0] = '\0';
    ocui_call_start(&c, 20, "x", NULL, 0);
    CHECK(asked("") && !strcmp(ocui_call_note(&c), "Calls aren't available on this workspace."));
    world_end(&c);
}

int run_tui_call_tests(void) {
    printf("test_tui_call: the terminal client in a call -- started with the people it offers, answered, declined, joined "
           "and left; muted, and talking while the key repeats; the line of who is in it; a share, a recording, each refusal\n");
    test_start();
    test_answer();
    test_talking();
    test_refused();
    return failures;
}
