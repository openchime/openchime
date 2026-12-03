/* Calls through the client app-core (REQ-150, REQ-301-305, ARCH-113): the
 * daemon's netloop in-process with its relay behind a tap, two real clients
 * signed in as dana and erik, and their call engines carrying real media -- a
 * call over UDP with cameras, a share and a recording, the same over the
 * connection, and a rejoin after being put out of a call. The nightly suite:
 * the media runs in real time. */

#include "ocs/clock.h"
#include "oca/client.h"     /* the core facade under test */
#include "testsignin.h" /* a person's sign-in, on the daemon's page */
#include "oca/model.h"
#include "oca/emoticon.h"
#include "oct/richtext.h"     /* time tokens: oct_rt_time_token, oct_rt_clock */
#include "oca/store.h"       /* to assert the persisted token/pin */
#include "oca/resolve.h"     /* workspace resolution (REQ-010/011) */
#include "oca/wellknown.h"   /* the optional `.well-known` half of REQ-010 */
#include "oca/releasenotes.h" /* What's new: the release notes for a build */
#include "oca/complete.h"    /* who the New message pane may address (REQ-229) */

#include "ocd/netloop.h"
#include "ocd/release_notes.h"  /* the daemon's side of What's new */
#include "ocd/enroll.h"
#include "ocd/config.h"
#include "ocd/dbwriter.h"
#include "ocd/auth.h"       /* ocd_sha256: an approval code stored as the daemon stores it */
#include "ocd/sum_worker.h"   /* the daemon summarizes with a stub model here */
#include "ocw/protocol.h"
#include "ocn/tls.h"
#include "ocd/tts_render.h"
#include "ocd/stt_render.h"
#include "ocv/audio_dev.h"
#include "ocvo/dictate.h"
#include "ocm/mp4.h"
#include "ocd/export_render.h"  /* the export's stub codecs (ARCH-135) */
#include "ocd/export_worker.h"  /* where the daemon keeps a copy */
#include "ocd/blobstore.h"
#include "occ/engine.h"
#include "ocv/capture.h"
#include "ocd/callrec.h"       /* the Recorder's spool and its counts (CALLS.md §8) */
#include "ocd/callrec_render.h" /* the stand-in codecs it is made with */
#include "ocm/vp9dec.h"
#include "ocm/opusdec.h"
#include "ocd/preview.h"         /* image previews' sizes (ARCH-137) */
#include <sqlite3.h>
#include "ocd/audio.h"        /* the relay, run on a thread for the call test */
#include "ocx/hpke.h"
#include "ocx/sframe.h"
#include "ocp/osnotify.h"
#include "ocp/feedback.h"
#include "check.h"
#include "testenv.h"     /* a directory and ports of the suite's own */
#include "oca/signin.h"
#include <mbedtls/sha256.h>
#include "oca/net.h"          /* oca_net_probe */

#include <ctype.h>
#include <math.h>
#include <sqlite3.h>     /* to hand-build a pre-rename store for the upgrade test */
#include "ocs/port.h"      /* ocs_utc_offset_min: the value the core sends on connect */

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

struct core_loop_arg {
    int                   port;      /* 0: the kernel picks; core_loop_start reads it back */
    ocn_tls_server        *srv;
    ocd_dbwriter          *dbw;
    volatile sig_atomic_t stop;
    int                   exited;    /* the loop returned (atomic): a bind refused, or stopped */
    ocd_netloop_view       view;      /* the loop's own account: the port it bound */
};

/* The suite's own directory (oc_test_mkdtemp), made by run_client_core_tests:
 * every database, store and file the suite writes is under it, so nothing is
 * shared with another suite, another run or another checkout. */
static char g_dir[512];

/* `name` under the suite's directory, interned: the same name is the same
 * buffer for the whole run, so a path can be held as long as it is needed. */
static const char *tpath(const char *name) {
    static struct { char name[64], path[640]; } tab[96];
    static int n;
    for (int i = 0; i < n; i++) if (strcmp(tab[i].name, name) == 0) return tab[i].path;
    if (n == (int)(sizeof tab / sizeof tab[0]) || strlen(name) >= sizeof tab[0].name) return "";
    snprintf(tab[n].name, sizeof tab[n].name, "%s", name);
    oc_test_path(tab[n].path, sizeof tab[n].path, g_dir, name);
    return tab[n++].path;
}

/* A database's file and its WAL companions, gone. */
static void unlink_db(const char *db) {
    char x[700];
    unlink(db);
    snprintf(x, sizeof x, "%s-wal", db); unlink(x);
    snprintf(x, sizeof x, "%s-shm", db); unlink(x);
}

/* Words the tests feed in and read back: each written once, so what is
 * compared is what was given -- the model's handling of it, never its wording. */
#define T_PIN    "the runbook"
#define T_SAID   "Link copied."
#define T_KEPT   "keep this"
#define T_ERR    "auth failed"
#define T_ANSWER "here is the answer"
#define T_POLL   "Which colour?"
#define T_EDITED "the private words, edited"
#define T_FULLNAME  "Erik Lund"
#define T_DESCR     "What this channel is for."
#define T_DISPLAY   "Dana Q"
#define T_REPLY     "a threaded reply"
#define T_ALSO      "a threaded reply, also to the channel"

static void *core_loop_thread(void *p) {
    struct core_loop_arg *a = (struct core_loop_arg *)p;
    char cfgerr[128];
    ocd_config_load(cfgerr, sizeof cfgerr);   /* daemon config (blob dir, storage, …) */
    ocd_netloop_run_ex(a->port, a->srv, a->dbw, &a->stop, &a->view);
    __atomic_store_n(&a->exited, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* Start the in-process daemon's loop on its thread and wait until it accepts
 * connections: oca_client's connect does not retry, so a client started before
 * the listener is up would lose the race. A port of 0 is bound as 0, so the
 * kernel picks, and the loop's view says which (ocd_netloop_run_ex): nothing to
 * race with. A port already set (a restart that must keep its address) is used
 * as it is. 0 with a->port set, or -1 when the loop did not come up. */
static int core_loop_start(struct core_loop_arg *a, pthread_t *th) {
    memset(&a->view, 0, sizeof a->view);
    __atomic_store_n(&a->exited, 0, __ATOMIC_RELEASE);
    if (pthread_create(th, NULL, core_loop_thread, a) != 0) return -1;
    if (!WAIT_UNTIL(__atomic_load_n(&a->view.proto_port, __ATOMIC_ACQUIRE) > 0 ||
                    __atomic_load_n(&a->exited, __ATOMIC_ACQUIRE))) return -1;
    if (__atomic_load_n(&a->exited, __ATOMIC_ACQUIRE)) { pthread_join(*th, NULL); return -1; }
    a->port = __atomic_load_n(&a->view.proto_port, __ATOMIC_ACQUIRE);
    return 0;
}


/* Start a client signed in as `cred` ("user:password") the way a person is:
 * the password goes to the daemon's sign-in page (testsignin.h) and the
 * token it ends with is what the client presents (AUTH.md §8.10). NULL, with
 * the reason printed, when the page refuses: a wrong password signs nothing in.
 * `host` may be "::1"; the page is reached over IPv4 either way. */
static oca_client *start_as(const char *workspace_key, const char *host, int port, const char *cred,
                           const char *store_path, ocp_secret *secret, int remember,
                           const char *published_fingerprint) {
    const char *colon = strchr(cred, ':');
    if (!colon) return NULL;
    char user[128], tok[OC_TEST_TOKEN_CAP], ver[OC_TEST_VERIFIER_CAP], why[256];
    snprintf(user, sizeof user, "%.*s", (int)(colon - cred), cred);
    if (oc_test_signin("127.0.0.1", port, NULL, user, colon + 1, tok, sizeof tok, ver, sizeof ver, why, sizeof why) != 0) {
        printf("    %s: the sign-in page refused: %s\n", user, why);
        return NULL;
    }
    oca_signin_result res = { "local", ver, tok, NULL };
    return oca_client_start_signin_result(workspace_key, host, port, &res, store_path, secret, remember,
                                         published_fingerprint);
}

/* Tick `cl` until `cond` holds of its model `m`, up to `ms` on the monotonic
 * clock (WAIT_UNTIL_DO, tests/test/check.h); whether it held. WAIT_FOR is the
 * ordinary five seconds. */
#define WAIT_FOR_MS(cl, cond, ms)                                              \
    WAIT_UNTIL_DO(oca_client_tick((cl)),                                        \
                  ({ const oca_model *m = oca_client_model((cl)); (void)m; (cond); }))
#define WAIT_FOR(cl, cond) WAIT_FOR_MS(cl, cond, 5000)

/* The id of the first attachment on any message in channel `cid` (0 if none),
 * filling `fn_out`/`size_out` with its filename + byte size. */

static const oca_msg *channel_msg_by_body(const oca_model *m, uint64_t cid, const char *body) {
    const oca_channel *ch = oca_model_channel((oca_model *)m, cid);
    for (size_t j = 0; ch && j < ch->n_msgs; j++)
        if (ch->msgs[j].body && strcmp(ch->msgs[j].body, body) == 0) return &ch->msgs[j];
    return NULL;
}

/* The sidebar helper (6): grouping, filter, sort, collapse — shared by
 * every frontend so the TUI and the GUI cannot disagree about what belongs
 * where. Built against a hand-made model, no daemon needed. */

/* A reset to send its person: the workspace, the code for the app's sign-in,
 * and the page's own link only where one is given (AUTH.md §2). */

/* The fixture's own values, so what is parsed out is compared with what was
 * put in -- never a sentence typed twice. */
#define SV_OVERVIEW "Bob Stone took ticket 6701."
#define SV_TOPIC    "Ann asked Bob Stone about it."
#define SV_DETAIL   "Bob took it"
#define SV_ACTION   "Bob Stone to close 6701"
#define SV_BOB      "Bob Stone"
#define SV_SAID     "On it."
#define SV_FAILED   "You cannot read this conversation."
#define SV_CAFE     "Caf\xc3\xa9 \xf0\x9f\x98\x80"   /* the fixture's \\u escapes, decoded */

/* The daemon's summarizer for the live test: a stub model and a quiet
 * machine, so a summary is made at once. What it says is the test's own: the
 * overview that comes back is this. */
#define CSUM_OVERVIEW "The ship date was set."

/* A GROUP DM is titled by everyone in it, the reader included (REQ-056). This
 * went untested, and the title quietly disagreed with both the member pane and
 * the participant count beside it: a three-person group read "bob, carol". */

/* Every CHANNEL_INFO for a channel moves its info_seq, and one for another
 * channel does not: an invite or a removal is answered with nothing else, so it
 * is what an open roster watches to know it should ask again. */
/* The daemon's critical failures in the model (REQ-263): nothing until a summary
 * says this is an owner or admin; the counts; a list that replaces the last;
 * and a new session that starts from nothing again. */

/* The `.well-known` document (REQ-010) and what counts as malformed (REQ-011).
 * The PARSE is the whole of what can be tested without a web server, and it is
 * where the distinction lives: a document that is absent, or served by something
 * that is not a workspace, is "no metadata"; one that is present and wrong is a
 * failure with its own name. */

/* A mock ocp_secret (in-memory keyring) for the credential-cache routing test. */

/* The message/outbox replay callbacks and the .log finder that used to live
 * here went with the client's SQLite store (ARCH-88): the API they fed no
 * longer exists, so they were five definitions nothing could call. Kept as a
 * note rather than as code, because dead scaffolding reads like coverage. */

/* Capture the workspace book in call order (most-recently-used first). */
struct book_capture { int n; char ws[4][64]; char label[4][64]; char user[4][64]; };

/* With a secret set, the session token round-trips through the keyring vtable and
 * does NOT land in the SQLite column; clearing goes through the vtable too. */

struct moved_label { const char *workspace; char label[256]; };


/* ---- calls end to end (REQ-150, REQ-301-305, ARCH-113) -------------------------
 * The daemon's relay, and a TAP in front of it: a UDP
 * forwarder the daemon advertises as the relay's port, with an upstream socket per
 * client so the relay still tells the clients apart. What passes through it is
 * what anyone on the network -- or the relay itself -- would see. */

static struct { int udp; } g_relay;   /* the socket the daemon's relay runs on */

#define TAP_CLIENTS 16
#define TAP_KEEP    4000
typedef struct { uint64_t kid; uint8_t b0; size_t len; uint64_t t_ms; } tap_pkt;
static struct {
    int      front;                          /* where the clients send */
    uint16_t relay_port;
    struct { struct sockaddr_in6 from; int up; } cl[TAP_CLIENTS];   /* IPv4 arrives mapped */
    int      n_cl, n_v6;                     /* clients seen; of them, over IPv6 itself */
    pthread_mutex_t mu;
    tap_pkt  seen[TAP_KEEP];                 /* client -> relay payloads that carried audio */
    int      n_seen, bad_header;
    int      big;                            /* payloads over 1000 bytes: a shared screen's */
    int      cam;                            /* payloads on a camera's stream */
    volatile int relabel;                    /* audio packets put on the share's stream on the way */
    volatile int drop_pm;                    /* client -> relay packets lost, per mille */
    volatile int block;                      /* every packet lost, both ways: UDP is blocked */
    volatile int rebind;                     /* every client's path moves: new source ports */
    unsigned rng;
    volatile int stop;
} g_tap;
static pthread_t g_tap_th;

static uint64_t mono_ms(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void *tap_thread(void *p) {
    (void)p;
    struct sockaddr_in relay;
    memset(&relay, 0, sizeof relay);
    relay.sin_family = AF_INET;
    relay.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    relay.sin_port = htons(g_tap.relay_port);
    uint8_t buf[2048];
    while (!__atomic_load_n(&g_tap.stop, __ATOMIC_ACQUIRE)) {
        /* A NAT rebinding, or a front door's failover: each client's packets
         * reach the relay from a new address from now on. */
        if (__atomic_exchange_n(&g_tap.rebind, 0, __ATOMIC_ACQ_REL))
            for (int i = 0; i < g_tap.n_cl; i++) { close(g_tap.cl[i].up); g_tap.cl[i].up = socket(AF_INET, SOCK_DGRAM, 0); }
        /* Only the sockets polled are looked at afterwards: a client first seen
         * in this pass has no revents yet, and reading one anyway is a blocking
         * recv on an empty socket. Every recv is non-blocking all the same. */
        struct pollfd pf[1 + TAP_CLIENTS];
        memset(pf, 0, sizeof pf);
        int polled = g_tap.n_cl;
        pf[0].fd = g_tap.front; pf[0].events = POLLIN;
        for (int i = 0; i < polled; i++) { pf[1 + i].fd = g_tap.cl[i].up; pf[1 + i].events = POLLIN; }
        if (poll(pf, (nfds_t)(1 + polled), 50) <= 0) continue;
        if (pf[0].revents & POLLIN) {
            struct sockaddr_in6 from; socklen_t fl = sizeof from;
            ssize_t n = recvfrom(g_tap.front, buf, sizeof buf, MSG_DONTWAIT, (struct sockaddr *)&from, &fl);
            if (n > 0) {
                int k = 0;
                while (k < g_tap.n_cl && (g_tap.cl[k].from.sin6_port != from.sin6_port ||
                                          memcmp(&g_tap.cl[k].from.sin6_addr, &from.sin6_addr, 16) != 0)) k++;
                if (k == g_tap.n_cl && k < TAP_CLIENTS) {
                    g_tap.cl[k].from = from;
                    g_tap.cl[k].up = socket(AF_INET, SOCK_DGRAM, 0);
                    if (!IN6_IS_ADDR_V4MAPPED(&from.sin6_addr)) g_tap.n_v6++;
                    g_tap.n_cl++;
                }
                if (k < g_tap.n_cl) {
                    /* token(16) seq(2) stream(1) payload: record what the payload looks like. */
                    if (n > 19) {
                        uint64_t kid, ctr; size_t hl;
                        pthread_mutex_lock(&g_tap.mu);
                        if (ocx_sframe_header_decode(buf + 19, (size_t)n - 19, &kid, &ctr, &hl) != 0) g_tap.bad_header++;
                        else if (g_tap.n_seen < TAP_KEEP && (size_t)n > 19 + hl)
                            g_tap.seen[g_tap.n_seen++] = (tap_pkt){ kid, buf[19 + hl], (size_t)n - 19, mono_ms() };
                        if (n > 1000) g_tap.big++;
                        if (buf[18] == OCW_CALL_STREAM_CAMERA) g_tap.cam++;
                        if (__atomic_load_n(&g_tap.relabel, __ATOMIC_ACQUIRE) && buf[18] == OCW_CALL_STREAM_AUDIO)
                            buf[18] = OCW_CALL_STREAM_SHARE;
                        pthread_mutex_unlock(&g_tap.mu);
                    }
                    if (__atomic_load_n(&g_tap.block, __ATOMIC_ACQUIRE)) continue;
                    g_tap.rng = g_tap.rng * 1664525u + 1013904223u;
                    int drop = __atomic_load_n(&g_tap.drop_pm, __ATOMIC_ACQUIRE);
                    if (n > 19 && drop && (int)((g_tap.rng >> 8) % 1000) < drop) continue;
                    sendto(g_tap.cl[k].up, buf, (size_t)n, 0, (struct sockaddr *)&relay, sizeof relay);
                }
            }
        }
        for (int i = 0; i < polled; i++)
            if (pf[1 + i].revents & POLLIN) {
                ssize_t n = recv(g_tap.cl[i].up, buf, sizeof buf, MSG_DONTWAIT);
                if (n > 0 && !__atomic_load_n(&g_tap.block, __ATOMIC_ACQUIRE)) sendto(g_tap.front, buf, (size_t)n, 0, (struct sockaddr *)&g_tap.cl[i].from, sizeof g_tap.cl[i].from);
            }
    }
    return NULL;
}

/* A test's microphone and ears: a tone out, and how much of each tone came in. */
typedef struct {
    double freq, phase;
    pthread_mutex_t mu;
    double hear[3];              /* amplitude of each listened-for tone, last 0.5 s */
    double acc[3][25];
    int    at, frames;
} tone_io;
static const double LISTEN[3] = { 440.0, 660.0, 880.0 };

static void tone_source(void *ctx, int16_t *pcm, int n) {
    tone_io *t = ctx;
    for (int i = 0; i < n; i++) {
        pcm[i] = (int16_t)(6000.0 * sin(t->phase));
        t->phase += 2 * M_PI * t->freq / 16000.0;
        if (t->phase > 2 * M_PI) t->phase -= 2 * M_PI;
    }
}

/* Goertzel: the amplitude of one frequency in a frame, through a Hann window so
 * a loud tone 220 Hz away does not leak into the one being measured. */
static double goertzel(const int16_t *x, int n, double f) {
    double w = 2 * M_PI * f / 16000.0, c = 2 * cos(w), s1 = 0, s2 = 0;
    for (int i = 0; i < n; i++) {
        double h = 0.5 - 0.5 * cos(2 * M_PI * i / (n - 1));
        double s = x[i] * h + c * s1 - s2; s2 = s1; s1 = s;
    }
    double p = s1 * s1 + s2 * s2 - c * s1 * s2;
    return 4 * sqrt(p > 0 ? p : 0) / n;    /* x2 for the window's loss of gain */
}

static void tone_sink(void *ctx, const int16_t *pcm, int n) {
    tone_io *t = ctx;
    pthread_mutex_lock(&t->mu);
    for (int k = 0; k < 3; k++) {
        t->acc[k][t->at] = goertzel(pcm, n, LISTEN[k]);
        double sum = 0;
        for (int i = 0; i < 25; i++) sum += t->acc[k][i];
        t->hear[k] = sum / 25;
    }
    t->at = (t->at + 1) % 25;
    t->frames++;
    pthread_mutex_unlock(&t->mu);
}

static double heard(tone_io *t, int k) {
    pthread_mutex_lock(&t->mu);
    double v = t->hear[k];
    pthread_mutex_unlock(&t->mu);
    return v;
}

/* Wait up to `ms` (monotonic) for `cond`, ticking the three clients meanwhile. */
/* A test's own connection sends each write at once, as a client's does. */
static void nodelay(int fd) { int one = 1; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one); }

#define CALL_WAIT(ms, cond) \
    WAIT_UNTIL_DO(({ oca_client_tick(a); oca_client_tick(b); if (c) oca_client_tick(c); }), (cond))

static int calls_in(const oca_model *m, uint64_t call_id) { return oca_model_call(m, call_id) != NULL; }

/* The newest frame of a share on `e`, and whether the synthetic screen's frame
 * numbers in what arrived kept rising. */
typedef struct { ocm_frame f; uint32_t seq, fno; int frames, last, rising, bad, gone; } view_watch;

static void watch(occ_call_engine *e, view_watch *w) {
    int r = occ_call_engine_share_frame(e, &w->f, &w->seq, &w->fno);
    if (r < 0) { w->gone = 1; return; }
    if (r == 0) return;
    w->gone = 0;
    int n = ocv_capture_synthetic_frame_number(&w->f);
    if (n < 0) w->bad++;
    else { if (n < w->last) w->rising = 0; w->last = n; }
    w->frames++;
}

/* Wait for `want` frames of a share on `e`, however long the machine takes to
 * make them; a share that stops is a hang, which the runner names. */
static int share_frames(oca_client *a, oca_client *b, oca_client *c, occ_call_engine *e,
                        view_watch *w, int want) {
    return WAIT_UNTIL_DO((oca_client_tick(a), oca_client_tick(b), c ? oca_client_tick(c) : (void)0, watch(e, w)),
                         w->frames >= want);
}

/* Screen sharing in the call (REQ-161): dana shares the synthetic screen; erik
 * sees it, at its size, the frames in order; the relay sees only SFrame; a tenth
 * of the packets lost on the way costs NACKs and resends, not the picture; faye
 * joins late and is sent a picture; erik takes over, which stops
 * dana's; erik stops, and the picture goes. */
static void share_e2e(oca_client *a, oca_client *b, oca_client *c,
                           occ_call_engine *ea, occ_call_engine *eb, occ_call_engine *ec) {
    const oca_model *ma = oca_client_model(a), *mb = oca_client_model(b), *mc = oca_client_model(c);
    uint64_t ua = ma->user_id, ub = mb->user_id;
    occ_call_stats st;
    setenv("OPENCHIME_DEV_CAPTURE", "synthetic", 1);
    view_watch wb = { .last = -1, .rising = 1 }, wa = { .last = -1, .rising = 1 }, wc = { .last = -1, .rising = 1 };
    int big0 = g_tap.big;

    CHECK(occ_call_engine_share_start(ea, "screen:synthetic", 1280, 800) == 0);
    occ_call_engine_stats(ea, &st);
    CHECK(st.share_state == 1);                               /* waiting for the daemon */
    oca_client_call_share(a, ma->call.call_id, 1);
    CHECK(CALL_WAIT(3000, ma->call.sharer == ua && mb->call.sharer == ua));
    CHECK(CALL_WAIT(3000, ({ occ_call_engine_stats(ea, &st); st.share_state == 2; })));
    /* Ten frames, with no gap of six seconds. This once counted ten frames
     * within six seconds of the start, and failed once that way on a loaded
     * machine: a real-time source at 5 fps needs two seconds for ten frames
     * after an encoder that can be slow to start, so the window measured the
     * machine, not the share. Nothing was lost; a first keyframe that is lost
     * is asked for again (tests/nightly/share_media.c, test_first_keyframe_lost). */
    CHECK(share_frames(a, b, c, eb, &wb, 10));
    CHECK(wb.f.width == 1280 && wb.f.height == 800 && wb.rising && wb.bad == 0);
    occ_call_engine_stats(ea, &st);
    printf("  dana shares: erik has %d frames at %dx%d; dana sends %dx%d at %d fps, %d kbps, %u keyframes\n",
           wb.frames, wb.f.width, wb.f.height, st.share_width, st.share_height, st.share_fps, st.share_kbps,
           st.share_keyframes);
    pthread_mutex_lock(&g_tap.mu);
    int big = g_tap.big - big0, bad = g_tap.bad_header;
    pthread_mutex_unlock(&g_tap.mu);
    CHECK(bad == 0);
    CHECK(big > 10);                                          /* the screen went as SFrame, in fragments */

    /* A tenth of everything lost on the way to the relay: the picture keeps
     * coming. The loss stays on until three more frames have arrived through
     * it, erik has asked again for what was lost and dana has sent it --
     * however long that takes on this machine -- so what is measured is
     * recovery, not how many frames fit in a fixed time. */
    occ_call_engine_stats(eb, &st);
    uint32_t nacks0 = st.view_nacks;
    int got0 = wb.frames;
    uint64_t lossy = mono_ms();
    __atomic_store_n(&g_tap.drop_pm, 100, __ATOMIC_RELEASE);
    occ_call_stats sa;
    int through = CALL_WAIT(20000, ({ watch(eb, &wb); occ_call_engine_stats(eb, &st); occ_call_engine_stats(ea, &sa);
                                      wb.frames - got0 >= 3 && st.view_nacks > nacks0 && sa.share_resent > 0; }));
    __atomic_store_n(&g_tap.drop_pm, 0, __ATOMIC_RELEASE);
    occ_call_engine_stats(eb, &st);
    occ_call_engine_stats(ea, &sa);
    printf("  at 10%% loss: erik has %d more frames in %llu ms, %u NACKs, dana resent %u, %u PLIs, %u given up;"
           " dana's rate %d kbps at %dx%d\n", wb.frames - got0, (unsigned long long)(mono_ms() - lossy),
           st.view_nacks - nacks0, sa.share_resent, st.view_plis, st.view_skipped, sa.share_kbps,
           sa.share_width, sa.share_height);
    CHECK(through && wb.rising && wb.bad == 0);

    /* faye joins late: a keyframe comes for her. */
    uint64_t joined = mono_ms();
    oca_client_call_join(c, ma->call.call_id);
    CHECK(CALL_WAIT(3000, mc->in_call && mc->call.sharer == ua));
    CHECK(share_frames(a, b, c, ec, &wc, 1));
    printf("  faye joined late: her first frame after %d ms, %dx%d, frame number %d\n", (int)(mono_ms() - joined),
           wc.f.width, wc.f.height, wc.last);
    /* The loss above halved the rate, which may have stepped the size down to
     * fit 1280x720: the shape is what holds. */
    CHECK(wc.f.width * 800 == wc.f.height * 1280 && wc.bad == 0);

    /* erik takes over: dana's share stops, and dana sees erik's. */
    CHECK(occ_call_engine_share_start(eb, "window:synthetic", 1280, 800) == 0);
    oca_client_call_share(b, ma->call.call_id, 1);
    CHECK(CALL_WAIT(3000, ma->call.sharer == ub && mb->call.sharer == ub && mc->call.sharer == ub));
    CHECK(CALL_WAIT(3000, ({ occ_call_engine_stats(ea, &st); st.share_state == 0 && st.share_taken; })));
    CHECK(share_frames(a, b, c, ea, &wa, 5));
    CHECK(wa.f.width * 800 == wa.f.height * 1280 && wa.rising && wa.bad == 0);

    /* erik stops: nobody shares, and the picture goes. */
    occ_call_engine_share_stop(eb);
    oca_client_call_share(b, ma->call.call_id, 0);
    CHECK(CALL_WAIT(3000, ma->call.sharer == 0 && mb->call.sharer == 0 && mc->call.sharer == 0));
    CHECK(CALL_WAIT(3000, ({ watch(ea, &wa); wa.gone; })));
    occ_call_engine_stats(eb, &st);
    CHECK(st.share_state == 0 && st.sharer == 0);

    oca_client_call_leave(c, ma->call.call_id);
    CHECK(CALL_WAIT(3000, !mc->in_call && ma->call.n_parts == 2));
    ocv_frame_free(&wa.f); ocv_frame_free(&wb.f); ocv_frame_free(&wc.f);
    unsetenv("OPENCHIME_DEV_CAPTURE");
}

/* Whether the model marks `user`'s camera on in the call. */
static int cam_flag(const oca_model *m, uint64_t user) {
    for (int i = 0; i < m->call.n_parts; i++) if (m->call.parts[i] == user) return m->call.camera[i];
    return 0;
}

/* The newest picture of `user`'s camera on `e`, and whether the synthetic
 * camera's frame numbers kept rising. */
static void cam_watch(occ_call_engine *e, uint64_t user, view_watch *w) {
    int r = occ_call_engine_camera_frame(e, user, &w->f, &w->seq);
    if (r < 0) { w->gone = 1; return; }
    if (r == 0) return;
    w->gone = 0;
    int n = ocv_capture_synthetic_frame_number(&w->f);
    if (n < 0) w->bad++;
    else { if (n < w->last) w->rising = 0; w->last = n; }
    w->frames++;
}

/* Wait for `want` pictures of `user`'s camera, as share_frames waits. */
static int cam_frames(oca_client *a, oca_client *b, occ_call_engine *e, uint64_t user,
                      view_watch *w, int want) {
    return WAIT_UNTIL_DO((oca_client_tick(a), oca_client_tick(b), cam_watch(e, user, w)), w->frames >= want);
}

static const occ_call_peer_stats *peer_stats(const occ_call_stats *st, uint64_t user) {
    for (int i = 0; i < st->n_peers; i++) if (st->peers[i].user_id == user) return &st->peers[i];
    return NULL;
}

/* Cameras in the call (REQ-160), through the real daemon and relay with the tap
 * between: dana's camera is her preview at once and goes out once the roster
 * marks it; erik sees it at 640x480, the frames in order, and dana sees his; the
 * tap sees only SFrame on the camera's stream; dana shares her screen with her
 * camera on and erik has both; erik taking nobody's camera stops getting it but
 * still hears her; dana turning hers off takes her picture away. */
static void camera_e2e(oca_client *a, oca_client *b, occ_call_engine *ea, occ_call_engine *eb) {
    oca_client *c = NULL;   /* CALL_WAIT ticks the clients there are */
    const oca_model *ma = oca_client_model(a), *mb = oca_client_model(b);
    uint64_t ua = ma->user_id, ub = mb->user_id;
    occ_call_stats st;
    setenv("OPENCHIME_DEV_CAPTURE", "synthetic", 1);
    view_watch self = { .last = -1, .rising = 1 }, wb = { .last = -1, .rising = 1 },
               wa = { .last = -1, .rising = 1 }, ws = { .last = -1, .rising = 1 };
    pthread_mutex_lock(&g_tap.mu);
    int cam0 = g_tap.cam, bad0 = g_tap.bad_header;
    pthread_mutex_unlock(&g_tap.mu);

    /* dana's camera: her preview at once, waiting for the roster. */
    CHECK(occ_call_engine_camera_start(ea, "synthetic", 640, 480, 30) == 0);
    CHECK(cam_frames(a, b, ea, ua, &self, 3) && self.f.width == 640 && self.f.height == 480);
    occ_call_engine_stats(ea, &st);
    CHECK(st.camera_state == 1 && st.camera_frames == 0);
    oca_client_call_camera(a, ma->call.call_id, 1);
    CHECK(CALL_WAIT(3000, cam_flag(ma, ua) && cam_flag(mb, ua)));
    CHECK(CALL_WAIT(3000, ({ occ_call_engine_stats(ea, &st); st.camera_state == 2; })));

    /* erik sees her, at her size, in order -- and she sees him. */
    CHECK(cam_frames(a, b, eb, ua, &wb, 15));
    CHECK(wb.f.width == 640 && wb.f.height == 480 && wb.rising && wb.bad == 0);
    CHECK(occ_call_engine_camera_start(eb, "synthetic", 640, 480, 30) == 0);
    oca_client_call_camera(b, ma->call.call_id, 1);
    CHECK(CALL_WAIT(3000, cam_flag(ma, ub)));
    CHECK(cam_frames(a, b, ea, ub, &wa, 10));
    CHECK(wa.rising && wa.bad == 0);
    occ_call_engine_stats(ea, &st);
    occ_call_stats sb; occ_call_engine_stats(eb, &sb);
    const occ_call_peer_stats *pd = peer_stats(&sb, ua);
    printf("  cameras: erik has %d of dana's at %dx%d, dana sends %dx%d at %d fps, %d kbps, step %d; "
           "erik held %u and dropped %u for her voice\n", wb.frames, wb.f.width, wb.f.height, st.camera_width,
           st.camera_height, st.camera_fps, st.camera_kbps, st.camera_step, pd ? pd->cam_held : 0, pd ? pd->cam_dropped : 0);
    CHECK(st.camera_kbps <= 600 && pd && pd->camera_on && pd->camera_subscribed);
    /* Lip sync keeps the picture with the voice; it does not throw it away. */
    CHECK(pd && pd->cam_dropped * 10 <= pd->cam_frames);
    pthread_mutex_lock(&g_tap.mu);
    int cams = g_tap.cam - cam0, bad = g_tap.bad_header - bad0;
    pthread_mutex_unlock(&g_tap.mu);
    CHECK(cams > 20 && bad == 0);                             /* on the camera's stream, as SFrame */

    /* dana shares her screen with her camera on: erik has both. */
    CHECK(occ_call_engine_share_start(ea, "screen:synthetic", 1280, 800) == 0);
    oca_client_call_share(a, ma->call.call_id, 1);
    CHECK(CALL_WAIT(3000, mb->call.sharer == ua));
    CHECK(share_frames(a, b, c, eb, &ws, 5) && ws.f.width == 1280 && ws.rising && ws.bad == 0);
    int had = wb.frames;
    CHECK(cam_frames(a, b, eb, ua, &wb, had + 10) && wb.rising && wb.bad == 0);
    occ_call_engine_share_stop(ea);
    oca_client_call_share(a, ma->call.call_id, 0);
    CHECK(CALL_WAIT(3000, mb->call.sharer == 0));

    /* erik takes nobody's camera: hers stops coming, her voice does not. */
    occ_call_engine_camera_subscribe(eb, 0, NULL, 0);
    oca_client_call_video_sub(b, ma->call.call_id, 0, NULL, 0);
    CHECK(CALL_WAIT(3000, ({ occ_call_engine_stats(eb, &sb); pd = peer_stats(&sb, ua); pd && !pd->camera_subscribed; })));
    uint64_t settle = mono_ms() + 1000;
    CALL_WAIT(1500, mono_ms() >= settle);                     /* what was on its way has landed */
    occ_call_engine_stats(eb, &sb); pd = peer_stats(&sb, ua);
    uint32_t frames0 = pd ? pd->cam_frames : 0, packets0 = pd ? pd->packets : 0;
    occ_call_engine_stats(ea, &st);
    uint32_t reports0 = st.camera_reports;
    pthread_mutex_lock(&g_tap.mu);
    int tap0 = g_tap.cam;
    pthread_mutex_unlock(&g_tap.mu);
    settle = mono_ms() + 1500;
    CALL_WAIT(2000, mono_ms() >= settle);
    occ_call_engine_stats(eb, &sb); pd = peer_stats(&sb, ua);
    pthread_mutex_lock(&g_tap.mu);
    int tap1 = g_tap.cam;
    pthread_mutex_unlock(&g_tap.mu);
    CHECK(pd && pd->cam_frames == frames0 && pd->packets > packets0 + 20);
    CHECK(tap1 > tap0);                                       /* dana still sends: it is the relay that holds it back */
    /* ...and erik, taking nothing of hers, no longer reports on it: he cannot
     * hold her rate down. */
    occ_call_engine_stats(ea, &st);
    CHECK(st.camera_reports == reports0);

    /* A packet put on another stream on the way does not open: the stream is
     * authenticated. Here dana's voice relabelled as a share's. */
    uint32_t undec0 = pd ? pd->undecryptable : 0;
    __atomic_store_n(&g_tap.relabel, 1, __ATOMIC_RELEASE);
    CHECK(CALL_WAIT(3000, ({ occ_call_engine_stats(eb, &sb); pd = peer_stats(&sb, ua); pd && pd->undecryptable > undec0 + 10; })));
    __atomic_store_n(&g_tap.relabel, 0, __ATOMIC_RELEASE);
    /* ...and back to every camera: hers comes again. */
    occ_call_engine_camera_subscribe(eb, 1, NULL, 0);
    oca_client_call_video_sub(b, ma->call.call_id, 1, NULL, 0);
    had = wb.frames;
    CHECK(cam_frames(a, b, eb, ua, &wb, had + 5));

    /* dana turns hers off: the roster says so, and erik's picture of her goes. */
    occ_call_engine_camera_stop(ea);
    oca_client_call_camera(a, ma->call.call_id, 0);
    CHECK(CALL_WAIT(3000, !cam_flag(mb, ua)));
    CHECK(CALL_WAIT(3000, ({ cam_watch(eb, ua, &wb); wb.gone; })));
    CHECK(CALL_WAIT(3000, ({ cam_watch(ea, ua, &self); self.gone; })));   /* and her preview */
    occ_call_engine_stats(ea, &st);
    CHECK(st.camera_state == 0);
    occ_call_engine_camera_stop(eb);
    oca_client_call_camera(b, ma->call.call_id, 0);
    CHECK(CALL_WAIT(3000, !cam_flag(ma, ub)));
    ocv_frame_free(&self.f); ocv_frame_free(&wa.f); ocv_frame_free(&wb.f); ocv_frame_free(&ws.f);
    unsetenv("OPENCHIME_DEV_CAPTURE");
}

/* Whether this host has an IPv6 loopback to bind. */
static int host_has_ipv6(void) {
    int probe = (int)socket(AF_INET6, SOCK_STREAM, 0);
    struct sockaddr_in6 a6; memset(&a6, 0, sizeof a6);
    a6.sin6_family = AF_INET6; a6.sin6_addr = in6addr_loopback;
    int ok = probe >= 0 && bind(probe, (struct sockaddr *)&a6, sizeof a6) == 0;
    if (probe >= 0) close(probe);
    return ok;
}

/* A spool file, whole, into a heap buffer; NULL if there is none. */
static uint8_t *spool_read(const char *dir, const char *name, size_t *len) {
    char path[1200];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = n > 0 ? malloc((size_t)n) : NULL;
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
    fclose(f);
    *len = b ? (size_t)n : 0;
    return b;
}
static uint32_t sp32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static size_t spool_bytes(const char *dir, const char *name) {
    char path[1200]; struct stat sb;
    snprintf(path, sizeof path, "%s/%s", dir, name);
    return stat(path, &sb) == 0 ? (size_t)sb.st_size : 0;
}

/* A spool's audio for one person (callrec.h): the frames in the order they were
 * had, each numbered after the one before, decoded to one tone; 1 when they
 * are, the count at *frames. */
static int spool_audio_is(const char *dir, uint64_t user, double freq, double other, int *frames) {
    char name[48]; size_t len = 0;
    snprintf(name, sizeof name, "audio.%llu", (unsigned long long)user);
    uint8_t *b = spool_read(dir, name, &len);
    if (!b) return 0;
    ocm_opusdec *d = ocm_opusdec_open_rate(16000);
    int ok = d != NULL, n = 0, ordered = 1;
    uint32_t last = 0;
    double want = 0, not = 0;
    int16_t pcm[320];
    for (size_t at = 0; ok && at + 14 <= len; ) {
        uint32_t frame = sp32(b + at + 8);
        size_t fl = ((size_t)b[at + 12] << 8) | b[at + 13];
        if (at + 14 + fl > len) { ok = 0; break; }
        if (n && frame <= last) ordered = 0;
        last = frame;
        int got = ocm_opusdec_decode_frame(d, b + at + 14, fl, 0, pcm, 320);
        if (got == 320) { want += goertzel(pcm, 320, freq); not += goertzel(pcm, 320, other); }
        n++;
        at += 14 + fl;
    }
    if (d) ocm_opusdec_close(d);
    free(b);
    *frames = n;
    return ok && ordered && n > 50 && want > 4 * not;
}

/* How many records a spool's video file holds so far (see spool_video_is). */
static int spool_records(const char *dir, const char *name, size_t hdr, size_t len_at) {
    size_t len = 0;
    uint8_t *b = spool_read(dir, name, &len);
    int n = 0;
    for (size_t at = 0; b && at + hdr <= len; n++) {
        size_t fl = sp32(b + at + len_at);
        if (at + hdr + fl > len) break;
        at += hdr + fl;
    }
    free(b);
    return n;
}

/* A spool's video (a camera's or the shared screen's): decoded from its first
 * keyframe, each frame the synthetic picture with its number, the numbers
 * rising; 1 when they are, the count at *frames. `hdr` is the record's header
 * length, `len_at` where its length is, `key_at` its keyframe byte. */
static int spool_video_is(const char *dir, const char *name, size_t hdr, size_t key_at, size_t len_at, int *frames) {
    size_t len = 0;
    uint8_t *b = spool_read(dir, name, &len);
    if (!b) return 0;
    ocm_vp9dec *d = ocm_vp9dec_open_threads(1);
    int ok = d != NULL, n = 0, read = 0, started = 0, last = -1, first = -1, rising = 1;
    for (size_t at = 0; ok && at + hdr <= len; ) {
        size_t fl = sp32(b + at + len_at);
        if (at + hdr + fl > len) { ok = 0; break; }
        if (!started && b[at + key_at]) started = 1;
        ocm_frame f;
        if (started && ocm_vp9dec_decode(d, b + at + hdr, fl, 0, &f) == 0) {
            int num = ocv_capture_synthetic_frame_number(&f);
            /* Never backwards: a still screen sends its picture again (CALLS.md §6.5.5). */
            if (num >= 0) { if (read && num < last) rising = 0; if (!read) first = num; read++; last = num; }
        }
        n++;
        at += hdr + fl;
    }
    if (d) ocm_vp9dec_close(d);
    free(b);
    *frames = read;
    rising = rising && last > first;   /* and onwards */
    if (!(ok && started && rising && read >= 5 && read * 10 >= n * 9))
        printf("  spool %s: %d records, %d readable, whole %d, from a keyframe %d, rising %d\n",
               name, n, read, ok, started, rising);
    return ok && started && rising && read >= 5 && read * 10 >= n * 9;
}

/* Call media on the held media clock (media.h): a driver moves it to the
 * next time a media thread waits for, a moment of real time apart, so a call's
 * audio and video run as fast as its threads keep up rather than in real time.
 * The network between them is real, and stays ahead of the clock: a packet on
 * loopback lands well inside the moment the driver leaves between steps. */
static volatile int g_media_drive_stop;
static pthread_t g_media_drive_th;
static int g_media_driven;
static void *media_drive(void *arg) {
    (void)arg;
    while (!__atomic_load_n(&g_media_drive_stop, __ATOMIC_ACQUIRE)) {
        oc_test_nap();
        int64_t next = ocv_media_clock_next_us(), now = ocv_media_clock_us();
        if (next > now) ocv_media_clock_advance_us(next - now);
    }
    return NULL;
}
static void media_drive_start(void) {
    ocv_media_clock_hold();
    __atomic_store_n(&g_media_drive_stop, 0, __ATOMIC_RELEASE);
    g_media_driven = pthread_create(&g_media_drive_th, NULL, media_drive, NULL) == 0;
}
static void media_drive_stop(void) {
    __atomic_store_n(&g_media_drive_stop, 1, __ATOMIC_RELEASE);
    if (g_media_driven) pthread_join(g_media_drive_th, NULL);
    g_media_driven = 0;
    ocv_media_clock_advance_us(0);   /* the system's clock again */
}

/* Recording the call (CALLS.md §8), through the real daemon and relay with the
 * tap: erik starts it; the Recorder comes in at a new epoch and every device
 * seals its key to it. Over a lossy tap it opens every packet of the epochs it
 * was given and none from before it came, asks again for what it is missing,
 * and spools what was sent: dana's voice and erik's, erik's camera and dana's
 * shared screen, each in order, each what its sender encoded. dana stops it. */
static void record_e2e(oca_client *a, oca_client *b, occ_call_engine *ea, occ_call_engine *eb,
                            tone_io *ta, tone_io *tb) {
    (void)tb;
    oca_client *c = NULL;   /* CALL_WAIT ticks the clients there are */
    const oca_model *ma = oca_client_model(a), *mb = oca_client_model(b);
    uint64_t ua = ma->user_id, ub = mb->user_id;
    const uint64_t id = ma->call.call_id;
    occ_call_stats st;
    setenv("OPENCHIME_DEV_CAPTURE", "synthetic", 1);
    ocd_netloop_set_callrec(&ocd_callrec_stub_codecs);
    ocd_netloop_hold_callrec(1);   /* the spool is read before it is made */

    /* erik's camera and dana's screen, going before the recording starts. */
    CHECK(occ_call_engine_camera_start(eb, "synthetic", 640, 480, 30) == 0);
    oca_client_call_camera(b, id, 1);
    CHECK(CALL_WAIT(3000, cam_flag(ma, ub) && cam_flag(mb, ub)));
    CHECK(occ_call_engine_share_start(ea, "screen:synthetic", 1280, 800) == 0);
    oca_client_call_share(a, id, 1);
    CHECK(CALL_WAIT(3000, ma->call.sharer == ua && mb->call.sharer == ua));
    CHECK(CALL_WAIT(3000, ({ occ_call_engine_stats(ea, &st); st.share_state == 2; })));

    uint32_t epoch0 = ma->call.epoch;
    oca_client_call_record(b, id, 1);
    CHECK(CALL_WAIT(3000, ma->call.recording && mb->call.recording && ma->call.epoch > epoch0));
    { int rec = 0; for (uint16_t i = 0; i < ma->call.n_parts; i++) if (ma->call.recorder[i]) rec = 1; CHECK(rec); }
    /* Its spool, found from its row. */
    char dir[1100] = "";
    {
        sqlite3 *db = NULL; sqlite3_stmt *q = NULL;
        CHECK(sqlite3_open_v2(tpath("calls.db"), &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
        sqlite3_busy_timeout(db, 5000);
        if (sqlite3_prepare_v2(db, "SELECT spool FROM call_recordings ORDER BY id DESC LIMIT 1;", -1, &q, NULL) == SQLITE_OK &&
            sqlite3_step(q) == SQLITE_ROW)
            snprintf(dir, sizeof dir, "%s", (const char *)sqlite3_column_text(q, 0));
        sqlite3_finalize(q);
        sqlite3_close(db);
    }
    CHECK(dir[0] != '\0');
    /* Recorded through 10% loss on the way in, until each stream has some
     * seconds in the spool. */
    __atomic_store_n(&g_tap.drop_pm, 100, __ATOMIC_RELEASE);
    char an[48], bn[48], cn[48];
    snprintf(an, sizeof an, "audio.%llu", (unsigned long long)ua);
    snprintf(bn, sizeof bn, "audio.%llu", (unsigned long long)ub);
    snprintf(cn, sizeof cn, "camera.%llu", (unsigned long long)ub);
    CHECK(CALL_WAIT(20000, spool_bytes(dir, an) > 2048 && spool_bytes(dir, bn) > 2048 &&
                           spool_records(dir, cn, 21, 17) >= 12 && spool_records(dir, "share", 25, 21) >= 12));
    __atomic_store_n(&g_tap.drop_pm, 0, __ATOMIC_RELEASE);
    oca_client_call_record(a, id, 0);
    CHECK(CALL_WAIT(3000, !ma->call.recording && !mb->call.recording));

    /* What the Recorder did: every packet of its epochs opened, none from
     * before it came, and what was lost asked for again. */
    ocd_callrec_stats rs;
    ocd_callrec_last_stats(&rs);
    CHECK(rs.call_id == id && rs.first_epoch > epoch0);
    CHECK(rs.opened > 150 && rs.unopened == 0);
    CHECK(rs.nacks + rs.plis > 0);
    printf("  the Recorder: %u packets, %u opened, %u from before it came, %u not; %u NACKs, %u PLIs;"
           " %u audio, %u camera and %u share frames\n", rs.packets, rs.opened, rs.before, rs.unopened,
           rs.nacks, rs.plis, rs.audio_frames, rs.camera_frames, rs.share_frames);

    /* The spool: each stream what its sender sent. */
    int na = 0, nb = 0, nc = 0, ns = 0;
    CHECK(spool_audio_is(dir, ua, 440, 660, &na));
    CHECK(spool_audio_is(dir, ub, 660, 440, &nb));
    CHECK(spool_video_is(dir, cn, 21, 12, 17, &nc));
    CHECK(spool_video_is(dir, "share", 25, 16, 21, &ns));
    printf("  the spool: dana's voice %d frames, erik's %d; erik's camera %d frames, dana's screen %d, all readable\n",
           na, nb, nc, ns);

    /* Made: the recording is a video in the call's chat, carried by a
     * message from erik, who started it; the spool is gone. */
    ocd_netloop_hold_callrec(0);
    {
        sqlite3 *db = NULL;
        CHECK(sqlite3_open_v2(tpath("calls.db"), &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
        sqlite3_busy_timeout(db, 5000);
        char q[600];
        snprintf(q, sizeof q,
                 "SELECT COUNT(*) FROM call_recordings r JOIN attachments a ON a.id = r.attachment_id"
                 " JOIN attachment_media m ON m.attachment_id = a.id JOIN messages g ON g.id = a.message_id"
                 " JOIN channels ch ON ch.id = g.channel_id"
                 " WHERE r.call_id = %llu AND r.state = 'ready' AND r.spool IS NULL AND r.bytes = a.size"
                 " AND r.duration_ms > 1000 AND a.mime = 'video/mp4' AND m.width = 1280 AND m.height = 720"
                 " AND length(a.sha256) = 32"
                 " AND ch.call_id = r.call_id AND g.author_id = %llu;",
                 (unsigned long long)id, (unsigned long long)ub);
        CHECK(WAIT_UNTIL(({
            sqlite3_stmt *q2 = NULL; int made = 0;
            if (sqlite3_prepare_v2(db, q, -1, &q2, NULL) == SQLITE_OK && sqlite3_step(q2) == SQLITE_ROW)
                made = sqlite3_column_int(q2, 0) == 1;
            sqlite3_finalize(q2);
            made; })));
        sqlite3_close(db);
        struct stat sb;
        CHECK(stat(dir, &sb) != 0);
    }
    /* ...and dana, in the call, is sent it: the message, with its video. */
    {
        char body[OCW_CALL_SUBJECT_MAX + 32];
        snprintf(body, sizeof body, "Recording of %s", ma->call.subject);
        const uint64_t chat = ma->call.chat_channel;
        CHECK(chat != 0);
        CHECK(CALL_WAIT(5000, ({ const oca_msg *g = channel_msg_by_body(ma, chat, body); g && g->n_attach == 1; })));
    }

    /* The recording gate (CALLS.md §8). Recorded again; erik, already in, is
     * not held back (his frontend shows the notice). He leaves and comes back:
     * now he came into a recorded call, and sends nothing until he says he
     * has seen so -- dana does not hear him -- and then he is heard. */
    const uint32_t e_rec2 = ma->call.epoch;
    oca_client_call_record(b, id, 1);
    CHECK(CALL_WAIT(3000, ma->call.recording && mb->call.recording));
    occ_call_engine_stats(eb, &st);
    CHECK(!st.rec_gate);
    occ_call_engine_stats(ea, &st);
    CHECK(!st.rec_gate);
    oca_client_call_leave(b, id);
    CHECK(CALL_WAIT(3000, !mb->in_call && ma->call.n_parts == 2));   /* dana and the Recorder */
    oca_client_call_join(b, id);
    CHECK(CALL_WAIT(3000, mb->in_call && ma->call.n_parts == 3));
    CHECK(CALL_WAIT(3000, occ_call_engine_recording_gated(eb)));
    CHECK(CALL_WAIT(4000, heard(ta, 1) < 300));
    CHECK(CALL_WAIT(2000, ({ occ_call_engine_stats(eb, &st); st.rec_gate && !st.speaking; })));
    char dir2[1100] = "";
    {
        sqlite3 *db = NULL; sqlite3_stmt *q = NULL;
        CHECK(sqlite3_open_v2(tpath("calls.db"), &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
        sqlite3_busy_timeout(db, 5000);
        if (sqlite3_prepare_v2(db, "SELECT spool FROM call_recordings WHERE state='recording' ORDER BY id DESC LIMIT 1;",
                               -1, &q, NULL) == SQLITE_OK && sqlite3_step(q) == SQLITE_ROW)
            snprintf(dir2, sizeof dir2, "%s", (const char *)sqlite3_column_text(q, 0));
        sqlite3_finalize(q);
        sqlite3_close(db);
    }
    CHECK(dir2[0] != '\0');
    CHECK(spool_bytes(dir2, bn) == 0);                  /* nothing of erik's yet */
    occ_call_engine_ack_recording(eb);
    CHECK(CALL_WAIT(8000, heard(ta, 1) > 1000));
    CHECK(CALL_WAIT(8000, spool_bytes(dir2, bn) > 4096)); /* ...and now his voice */
    oca_client_call_record(a, id, 0);
    CHECK(CALL_WAIT(3000, !ma->call.recording && !mb->call.recording));
    {
        /* What erik sent once he had said so was recorded, and all of it opened. */
        ocd_callrec_stats r2;
        CHECK(CALL_WAIT(3000, (ocd_callrec_last_stats(&r2), r2.first_epoch > e_rec2 && r2.audio_frames > 0)));
        printf("  the second recording, erik back in it: %u packets, %u opened, %u before, %u not; %u audio frames\n",
               r2.packets, r2.opened, r2.before, r2.unopened, r2.audio_frames);
        CHECK(r2.call_id == id && r2.unopened == 0 && r2.audio_frames > 0);
    }

    oca_client_call_share(a, id, 0);
    occ_call_engine_share_stop(ea);
    oca_client_call_camera(b, id, 0);
    occ_call_engine_camera_stop(eb);
    CHECK(CALL_WAIT(3000, !cam_flag(ma, ub) && ma->call.sharer == 0));
    ocd_netloop_set_callrec(NULL);
    unsetenv("OPENCHIME_DEV_CAPTURE");
}

static void calls_e2e_run(oca_client *a, oca_client *b, int port) {
    tone_io ta = { 440, 0, PTHREAD_MUTEX_INITIALIZER, {0}, {{0}}, 0, 0 };
    tone_io tb = { 660, 0, PTHREAD_MUTEX_INITIALIZER, {0}, {{0}}, 0, 0 };
    tone_io tc = { 880, 0, PTHREAD_MUTEX_INITIALIZER, {0}, {{0}}, 0, 0 };
    occ_call_engine_opts oa = { NULL, NULL, 0, tone_source, tone_sink, &ta };
    occ_call_engine_opts ob = { NULL, NULL, 0, tone_source, tone_sink, &tb };
    occ_call_engine_opts occ = { NULL, NULL, 0, tone_source, tone_sink, &tc };
    occ_call_engine *ea = occ_call_engine_new(&oa), *eb = occ_call_engine_new(&ob), *ec = occ_call_engine_new(&occ);
    oca_client_set_call_media(a, occ_call_engine_media(), ea);
    oca_client_set_call_media(b, occ_call_engine_media(), eb);
    /* faye signs in by [::1] where the host has IPv6 (AUDIO.md §4): her engine
     * then sends to the relay at ::1, IPv6 being all that address has, and the
     * dual-stack tap sees her arrive over it. The others are on 127.0.0.1. */
    int v6 = host_has_ipv6();
    if (!v6) SKIP("no IPv6 loopback on this host: faye calls over IPv4, the relay's IPv6 path unexercised");
    int v6_before = __atomic_load_n(&g_tap.n_v6, __ATOMIC_ACQUIRE);
    oca_client *c = start_as(NULL, v6 ? "::1" : "127.0.0.1", port, "faye:pw-faye", NULL, NULL, 1, NULL);
    CHECK(c != NULL);
    if (!c) { occ_call_engine_free(ea); occ_call_engine_free(eb); occ_call_engine_free(ec); return; }
    oca_client_set_call_media(c, occ_call_engine_media(), ec);
    CHECK(WAIT_FOR(c, m->authed && oca_model_channel((oca_model *)m, 1) != NULL));
    const oca_model *ma = oca_client_model(a), *mb = oca_client_model(b), *mc = oca_client_model(c);
    uint64_t ua = ma->user_id, ub = mb->user_id, uc = mc->user_id;
    occ_call_stats st;

    /* dana starts a call from channel 1, inviting erik: she is in it; erik sees
     * it in Calls home as an invitation, and it is one worth a toast. */
    uint64_t inv[1] = { ub };
    oca_client_call_start(a, 1, "standup", inv, 1);
    CHECK(CALL_WAIT(3000, ma->in_call && ma->call.from_channel == 1 && ma->call.starter == ua &&
                          strcmp(ma->call.subject, "standup") == 0));
    const uint64_t id = ma->call.call_id;
    CHECK(CALL_WAIT(3000, calls_in(mb, id) && oca_model_call_invited(oca_model_call(mb, id), ub)));
    CHECK(oca_model_call_from(mb, 1) == oca_model_call(mb, id));
    oca_call_notice nt[4];
    CHECK(oca_client_call_notify_take(b, 0, 0, nt, 4) == 1 && nt[0].channel_id == 1 && nt[0].call_id == id &&
          nt[0].starter == ua);
    CHECK(oca_client_call_notify_take(b, 0, 0, nt, 4) == 0);        /* considered once */
    /* faye, in channel 1 but not asked, sees the call's message there and not
     * the call. */
    CHECK(CALL_WAIT(3000, ({
        const oca_channel *ch = oca_model_channel((oca_model *)mc, 1);
        int seen = 0;
        for (size_t i = 0; ch && i < ch->n_msgs; i++)
            if (ch->msgs[i].kind == OCW_MSG_KIND_CALL && ch->msgs[i].author_id == ua && ch->msgs[i].body &&
                strstr(ch->msgs[i].body, "started a call: standup")) seen = 1;   /* contract: the body names the subject (CALLS.md §1) */
        seen; })));
    CHECK(!calls_in(mc, id));

    /* erik joins: each hears the other's tone and not their own. */
    oca_client_call_join(b, id);
    uint64_t joined_ms = mono_ms();
    CHECK(CALL_WAIT(3000, mb->in_call && mb->call.n_parts == 2 && ma->call.n_parts == 2));
    CHECK(CALL_WAIT(6000, heard(&ta, 1) > 1500 && heard(&tb, 0) > 1500));
    /* Once settled, each at the level it was sent (6000), less what Opus and
     * the limiter take -- not a fraction of it, which would be frames lost. */
    CHECK(CALL_WAIT(4000, heard(&ta, 1) > 4800 && heard(&tb, 0) > 4800));
    printf("  two in the call: dana hears 660 Hz at %.0f, erik hears 440 Hz at %.0f\n", heard(&ta, 1), heard(&tb, 0));
    CHECK(heard(&ta, 0) < 300 && heard(&tb, 1) < 300);
    occ_call_engine_stats(ea, &st);
    CHECK(st.active && st.n_peers == 1 && st.peers[0].user_id == ub && st.peers[0].packets > 20);
    CHECK(st.peers[0].keyed);
    /* A joiner misses at most the grace (CALLS.md §5.3): the others go on with
     * the previous key for a second, which a joiner never gets. After that
     * nothing fails to decrypt. The grace passing is a timer's test: the
     * ordinary build only. */
    if (!OC_UNDER_TSAN) {
        CALL_WAIT(3000, mono_ms() > joined_ms + 1000 + 300);   /* the grace (GRACE_MS), and a margin */
        occ_call_engine_stats(eb, &st);
        uint32_t u1 = st.n_peers ? st.peers[0].undecryptable : 0, p1 = st.n_peers ? st.peers[0].packets : 0;
        /* Twenty packets more, waited for as they come, not for a set time. */
        CHECK(CALL_WAIT(3000, (occ_call_engine_stats(eb, &st), st.n_peers == 1 && st.peers[0].packets > p1 + 20)));
        CHECK(st.n_peers == 1 && st.peers[0].undecryptable == u1 && st.peers[0].packets > p1 + 20);
        printf("  erik's first second: %u packets he could not decrypt, none since\n", u1);
    }

    /* faye joins: a new epoch, new keys all round, and everyone hears everyone. */
    uint32_t epoch2 = ma->call.epoch;
    oca_client_call_invite(a, id, &uc, 1);
    CHECK(CALL_WAIT(3000, calls_in(mc, id)));
    oca_client_call_join(c, id);
    CHECK(CALL_WAIT(3000, mc->in_call && ma->call.n_parts == 3 && mb->call.n_parts == 3));
    CHECK(ma->call.epoch > epoch2);
    CHECK(CALL_WAIT(8000, heard(&ta, 1) > 1000 && heard(&ta, 2) > 1000 && heard(&tb, 0) > 1000 &&
                           heard(&tb, 2) > 1000 && heard(&tc, 0) > 1000 && heard(&tc, 1) > 1000));
    if (v6) {
        occ_call_stats sc; occ_call_engine_stats(ec, &sc);
        CHECK(sc.active && sc.transport == 0);                                  /* by UDP... */
        CHECK(__atomic_load_n(&g_tap.n_v6, __ATOMIC_ACQUIRE) > v6_before);      /* ...over IPv6 */
    }
    printf("  three: dana hears 660 %.0f / 880 %.0f, faye hears 440 %.0f / 660 %.0f\n",
           heard(&ta, 1), heard(&ta, 2), heard(&tc, 0), heard(&tc, 1));

    /* faye leaves. Everyone after her epoch sends under keys she was never given:
     * the relay may forward to her or not, it makes no difference. */
    uint32_t her_last = mc->call.epoch;
    oca_client_call_leave(c, id);
    CHECK(CALL_WAIT(3000, !mc->in_call && ma->call.n_parts == 2));
    CHECK(ma->call.epoch > her_last);
    uint64_t after_leave = mono_ms() + 1100;          /* past the 1 s grace */
    if (!OC_UNDER_TSAN) {   /* the grace passing is a timer's test: the ordinary build only */
        CHECK(CALL_WAIT(3000, mono_ms() > after_leave + 500));
        int later = 0, newer = 0;
        pthread_mutex_lock(&g_tap.mu);
        for (int i = 0; i < g_tap.n_seen; i++)
            if (g_tap.seen[i].t_ms > after_leave) { later++; if ((g_tap.seen[i].kid >> 8) > her_last) newer++; }
        pthread_mutex_unlock(&g_tap.mu);
        CHECK(later > 20 && newer == later);
    }
    CHECK(CALL_WAIT(4000, heard(&ta, 2) < 300 && heard(&ta, 1) > 1000));    /* 880 Hz is gone */

    /* What the network carried was ciphertext: every audio payload an SFrame
     * header and then bytes that do not repeat. In the clear the first byte
     * after it would be the high byte of the frame number -- the same for every
     * packet of a call this short, one or two values in all. Ciphertext spreads
     * them: over 200 packets, more than 32 distinct is far past what plain audio
     * makes, however short the call (a few hundred packets give some 190). */
    {
        int distinct = 0, seen_b[256] = {0};
        pthread_mutex_lock(&g_tap.mu);
        for (int i = 0; i < g_tap.n_seen; i++) if (!seen_b[g_tap.seen[i].b0]++) distinct++;
        int n = g_tap.n_seen, bad = g_tap.bad_header;
        pthread_mutex_unlock(&g_tap.mu);
        printf("  the relay saw %d audio packets: %d distinct leading bytes, %d without an SFrame header\n",
               n, distinct, bad);
        CHECK(n > 200 && distinct > 32 && bad == 0);
    }

    /* erik mutes: dana stops hearing him. Push to talk, held, lets him through. */
    occ_call_engine_set_mute(eb, 1);
    CHECK(CALL_WAIT(4000, heard(&ta, 1) < 300));
    /* ...and she can see that he is muted, which only the call's keys say. */
    CHECK(CALL_WAIT(3000, ({ occ_call_engine_stats(ea, &st); st.n_peers == 1 && st.peers[0].muted; })));
    occ_call_engine_set_ptt(eb, 1);
    CHECK(CALL_WAIT(4000, heard(&ta, 1) > 1000));
    occ_call_engine_set_ptt(eb, 0);
    occ_call_engine_set_mute(eb, 0);

    /* dana turns erik down to nothing: she hears nothing of him, and he is
     * still sending. */
    occ_call_engine_set_volume(ea, ub, 0.0f);
    CHECK(CALL_WAIT(4000, heard(&ta, 1) < 100));
    occ_call_engine_stats(eb, &st);
    CHECK(st.sent > 100 && !st.muted);
    occ_call_engine_set_volume(ea, ub, 1.0f);

    share_e2e(a, b, c, ea, eb, ec);
    camera_e2e(a, b, ea, eb);
    record_e2e(a, b, ea, eb, &ta, &tb);

    /* erik may not end it; dana, who started it, may -- for everyone. */
    uint32_t errs = mb->call_error_seq;
    oca_client_call_end(b, id);
    CHECK(CALL_WAIT(3000, mb->call_error_seq != errs && mb->call_error == OCW_ERR_NOT_CALL_STARTER));
    oca_client_call_end(a, id);
    CHECK(CALL_WAIT(3000, !ma->in_call && !mb->in_call && !calls_in(ma, id) && !calls_in(mb, id)));
    occ_call_engine_stats(eb, &st);
    CHECK(!st.active);

    /* The call's message follows it: over, it says how long it lasted. */
    CHECK(CALL_WAIT(3000, ({
        const oca_channel *ch = oca_model_channel((oca_model *)mc, 1);
        int over = 0;
        for (size_t i = 0; ch && i < ch->n_msgs; i++)
            if (ch->msgs[i].kind == OCW_MSG_KIND_CALL && ch->msgs[i].body &&
                strstr(ch->msgs[i].body, "started a call: standup (ended after")) over = 1;   /* contract: the body says it ended (CALLS.md §1) */
        over; })));

    /* A call nobody takes: dana starts one from Calls home asking faye, nobody
     * comes, dana leaves. It ends, and leaves no line anywhere. */
    size_t lines = 0;
    { const oca_channel *ch = oca_model_channel((oca_model *)mc, 1); lines = ch ? ch->n_msgs : 0; }
    uint64_t inv_c[1] = { uc };
    oca_client_call_start(a, 0, "nobody came", inv_c, 1);
    CHECK(CALL_WAIT(3000, ma->in_call && ma->call.call_id != id));
    const uint64_t id2 = ma->call.call_id;
    CHECK(CALL_WAIT(3000, calls_in(mc, id2)));
    oca_client_call_leave(a, id2);
    CHECK(CALL_WAIT(3000, !ma->in_call && !calls_in(mc, id2)));
    { const oca_channel *ch = oca_model_channel((oca_model *)mc, 1); CHECK((ch ? ch->n_msgs : 0) == lines); }

    oca_client_set_call_media(a, NULL, NULL);
    oca_client_set_call_media(b, NULL, NULL);
    oca_client_stop(c);
    occ_call_engine_free(ea);
    occ_call_engine_free(eb);
    occ_call_engine_free(ec);
}
static void calls_e2e(oca_client *a, oca_client *b, int port) { media_drive_start(); calls_e2e_run(a, b, port); media_drive_stop(); }

/* A network that passes no UDP (PROTOCOL.md §5.17): with the tap dropping every
 * datagram both ways, each engine finds within seconds that the relay does not
 * answer and sends by the connection instead, and each hears the other's tone as
 * well as over UDP. When UDP comes back, the next probe finds it and both return
 * to it, still hearing each other. */
static void calls_tcp_run(oca_client *a, oca_client *b) {
    oca_client *c = NULL;
    tone_io ta = { 440, 0, PTHREAD_MUTEX_INITIALIZER, {0}, {{0}}, 0, 0 };
    tone_io tb = { 660, 0, PTHREAD_MUTEX_INITIALIZER, {0}, {{0}}, 0, 0 };
    occ_call_engine_opts oa = { NULL, NULL, 0, tone_source, tone_sink, &ta };
    occ_call_engine_opts ob = { NULL, NULL, 0, tone_source, tone_sink, &tb };
    /* The transport timers shortened (engine.c): falling back and coming
     * back are the same decisions at a fifth of the wait. */
    setenv("OPENCHIME_DEV_CALL_TIMERS", "probe:200,udp_wait:600,tcp_probe:800", 1);
    occ_call_engine *ea = occ_call_engine_new(&oa), *eb = occ_call_engine_new(&ob);
    unsetenv("OPENCHIME_DEV_CALL_TIMERS");
    oca_client_set_call_media(a, occ_call_engine_media(), ea);
    oca_client_set_call_media(b, occ_call_engine_media(), eb);
    const oca_model *ma = oca_client_model(a), *mb = oca_client_model(b);
    occ_call_stats sa, sb;

    __atomic_store_n(&g_tap.block, 1, __ATOMIC_RELEASE);
    oca_client_call_start(a, 0, "standup", &mb->user_id, 1);
    CHECK(CALL_WAIT(3000, ma->in_call && ma->call.call_id));
    const uint64_t id = ma->call.call_id;
    CHECK(CALL_WAIT(3000, calls_in(mb, id)));
    oca_client_call_join(b, id);
    CHECK(CALL_WAIT(3000, mb->in_call && mb->call.n_parts == 2 && ma->call.n_parts == 2));
    CHECK(CALL_WAIT(8000, (occ_call_engine_stats(ea, &sa), occ_call_engine_stats(eb, &sb),
                           sa.transport == 1 && sb.transport == 1)));
    /* As clear as over UDP: the level it was sent at, less what Opus and the
     * limiter take, which frames lost to the connection would not reach. */
    CHECK(CALL_WAIT(8000, heard(&ta, 1) > 4800 && heard(&tb, 0) > 4800));
    printf("  UDP blocked: both by the connection; dana hears 660 Hz at %.0f, erik 440 Hz at %.0f\n",
           heard(&ta, 1), heard(&tb, 0));
    CHECK(heard(&ta, 0) < 300 && heard(&tb, 1) < 300);
    occ_call_engine_stats(ea, &sa);
    CHECK(sa.n_peers == 1 && sa.peers[0].lost == 0 && sa.peers[0].late == 0);
    if (sa.n_peers) printf("  by the connection, dana from erik: %u packets, %u lost, %u late, jitter target %d ms\n",
                           sa.peers[0].packets, sa.peers[0].lost, sa.peers[0].late, sa.target_ms);

    __atomic_store_n(&g_tap.block, 0, __ATOMIC_RELEASE);
    CHECK(CALL_WAIT(4000, (occ_call_engine_stats(ea, &sa), occ_call_engine_stats(eb, &sb),
                           sa.transport == 0 && sb.transport == 0)));
    CHECK(CALL_WAIT(6000, heard(&ta, 1) > 4800 && heard(&tb, 0) > 4800));
    printf("  UDP back: both on it again; dana hears 660 Hz at %.0f, erik 440 Hz at %.0f\n",
           heard(&ta, 1), heard(&tb, 0));

    oca_client_call_leave(b, id);
    oca_client_call_leave(a, id);
    CHECK(CALL_WAIT(3000, !ma->in_call && !mb->in_call));
    oca_client_set_call_media(a, NULL, NULL);
    oca_client_set_call_media(b, NULL, NULL);
    occ_call_engine_free(ea);
    occ_call_engine_free(eb);
}
static void calls_tcp(oca_client *a, oca_client *b) { media_drive_start(); calls_tcp_run(a, b); media_drive_stop(); }

/* A TCP forwarder in front of the daemon, for one client: what passes through
 * it can be cut, as a front door's failover or a network change cuts a
 * connection, while the daemon and every other client go on. */
#define PROXY_PAIRS 8
static struct {
    int lfd, port, daemon_port;
    struct { int c, d; } pr[PROXY_PAIRS];
    int n;
    volatile int cut, stop;
} g_px;
static pthread_t g_px_th;

static void *proxy_thread(void *arg) {
    (void)arg;
    uint8_t buf[16384];
    while (!__atomic_load_n(&g_px.stop, __ATOMIC_ACQUIRE)) {
        if (__atomic_exchange_n(&g_px.cut, 0, __ATOMIC_ACQ_REL)) {
            for (int i = 0; i < g_px.n; i++) { close(g_px.pr[i].c); close(g_px.pr[i].d); }
            g_px.n = 0;
        }
        struct pollfd pf[1 + 2 * PROXY_PAIRS];
        pf[0].fd = g_px.lfd; pf[0].events = POLLIN; pf[0].revents = 0;
        int n = g_px.n;
        for (int i = 0; i < n; i++) {
            pf[1 + 2 * i] = (struct pollfd){ g_px.pr[i].c, POLLIN, 0 };
            pf[2 + 2 * i] = (struct pollfd){ g_px.pr[i].d, POLLIN, 0 };
        }
        if (poll(pf, (nfds_t)(1 + 2 * n), 50) <= 0) continue;
        int dead[PROXY_PAIRS] = { 0 };
        for (int i = 0; i < n; i++)
            for (int side = 0; side < 2; side++) {
                if (!(pf[1 + 2 * i + side].revents & (POLLIN | POLLHUP | POLLERR))) continue;
                int from = side ? g_px.pr[i].d : g_px.pr[i].c, to = side ? g_px.pr[i].c : g_px.pr[i].d;
                ssize_t r = recv(from, buf, sizeof buf, MSG_DONTWAIT);
                if (r <= 0) { dead[i] = 1; continue; }
                for (ssize_t off = 0; off < r; ) {
                    ssize_t w = send(to, buf + off, (size_t)(r - off), MSG_NOSIGNAL);
                    if (w <= 0) { dead[i] = 1; break; }
                    off += w;
                }
            }
        for (int i = n - 1; i >= 0; i--)
            if (dead[i]) { close(g_px.pr[i].c); close(g_px.pr[i].d); g_px.pr[i] = g_px.pr[--g_px.n]; }
        if ((pf[0].revents & POLLIN) && g_px.n < PROXY_PAIRS) {
            int c = accept(g_px.lfd, NULL, NULL);
            if (c < 0) continue;
            int d = socket(AF_INET, SOCK_STREAM, 0);
            struct sockaddr_in sa; memset(&sa, 0, sizeof sa);
            sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            sa.sin_port = htons((uint16_t)g_px.daemon_port);
            if (d < 0 || connect(d, (struct sockaddr *)&sa, sizeof sa) != 0) { close(c); if (d >= 0) close(d); continue; }
            nodelay(c); nodelay(d);
            g_px.pr[g_px.n].c = c; g_px.pr[g_px.n].d = d; g_px.n++;
        }
    }
    for (int i = 0; i < g_px.n; i++) { close(g_px.pr[i].c); close(g_px.pr[i].d); }
    return NULL;
}

static int proxy_start(int daemon_port) {
    memset(&g_px, 0, sizeof g_px);
    g_px.daemon_port = daemon_port;
    g_px.lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa; memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t sl = sizeof sa;
    if (g_px.lfd < 0 || bind(g_px.lfd, (struct sockaddr *)&sa, sizeof sa) != 0 || listen(g_px.lfd, 8) != 0 ||
        getsockname(g_px.lfd, (struct sockaddr *)&sa, &sl) != 0) return -1;
    g_px.port = ntohs(sa.sin_port);
    return pthread_create(&g_px_th, NULL, proxy_thread, NULL) == 0 ? g_px.port : -1;
}

static void proxy_stop(void) {
    __atomic_store_n(&g_px.stop, 1, __ATOMIC_RELEASE);
    pthread_join(g_px_th, NULL);
    close(g_px.lfd);
}

/* Whether `uid` is marked away in the call `m` is in: 1, 0, or -1 if not in it. */
static int away_in(const oca_model *m, uint64_t uid) {
    for (int i = 0; i < m->call.n_parts; i++) if (m->call.parts[i] == uid) return m->call.away[i] != 0;
    return -1;
}

/* A call survives what moves under it (REQ-152, PROTOCOL.md §5.17): faye's
 * connection is cut mid-call, and she is back in the same call by herself --
 * her seat held meanwhile, dana's roster never dropping her -- and they hear
 * each other again; then everyone's UDP path moves, as a NAT rebinding or a
 * front door's failover moves it, and each engine reports its path lost and
 * rejoins for a fresh token, and they hear each other over UDP again, not
 * left on the connection. */
static void calls_rejoin_run(oca_client *a, oca_client *b, int port) {
    int pport = proxy_start(port);
    CHECK(pport > 0);
    if (pport <= 0) return;
    tone_io ta = { 440, 0, PTHREAD_MUTEX_INITIALIZER, {0}, {{0}}, 0, 0 };
    tone_io tc = { 880, 0, PTHREAD_MUTEX_INITIALIZER, {0}, {{0}}, 0, 0 };
    occ_call_engine_opts oa = { NULL, NULL, 0, tone_source, tone_sink, &ta };
    occ_call_engine_opts occ = { NULL, NULL, 0, tone_source, tone_sink, &tc };
    /* A lost path is reported after 0.8 s of quiet rather than twelve. */
    setenv("OPENCHIME_DEV_CALL_TIMERS", "probe:200,udp_wait:600,udp_lost:800,tcp_probe:800", 1);
    occ_call_engine *ea = occ_call_engine_new(&oa), *ec = occ_call_engine_new(&occ);
    unsetenv("OPENCHIME_DEV_CALL_TIMERS");
    oca_client *c = start_as(NULL, "127.0.0.1", pport, "faye:pw-faye", NULL, NULL, 1, NULL);
    CHECK(c != NULL);
    if (!c) { occ_call_engine_free(ea); occ_call_engine_free(ec); proxy_stop(); return; }
    oca_client_set_call_media(a, occ_call_engine_media(), ea);
    oca_client_set_call_media(c, occ_call_engine_media(), ec);
    CHECK(WAIT_FOR(c, m->authed && oca_model_channel((oca_model *)m, 1) != NULL));
    const oca_model *ma = oca_client_model(a), *mc = oca_client_model(c);
    occ_call_stats sa, sc;

    oca_client_call_start(a, 0, "standup", &mc->user_id, 1);
    CHECK(CALL_WAIT(3000, ma->in_call && ma->call.call_id));
    uint64_t call_id = ma->call.call_id;
    CHECK(CALL_WAIT(3000, calls_in(mc, call_id)));
    /* dana talks alone -- nothing comes back but the relay's answers to her
     * keep-alives -- for twice the lost-path time: her path is not lost, and
     * she stays put, on UDP. */
    if (!OC_UNDER_TSAN) {   /* time passing is what is tested: the ordinary build only */
      uint32_t b0 = ma->call_back_seq;
      /* Real time, measured: the call's media runs on the real clock, so its
       * lost-path timer can only be shown to hold by letting it run. */
      uint64_t t0 = oc_test_mono_ms();
      CALL_WAIT(1700, oc_test_mono_ms() >= t0 + 1700);
      occ_call_engine_stats(ea, &sa);
      CHECK(ma->in_call && ma->call_back_seq == b0 && !ma->call_rejoining && sa.transport == 0); }
    oca_client_call_join(c, call_id);
    CHECK(CALL_WAIT(3000, mc->in_call && ma->call.n_parts == 2));
    CHECK(CALL_WAIT(8000, heard(&ta, 2) > 1500 && heard(&tc, 0) > 1500));

    /* faye's connection is cut: she is getting back in, and dana's roster still
     * has her -- the seat is held. dana, still connected, goes nowhere. */
    uint32_t back = mc->call_back_seq, epoch = ma->call.epoch, back_a0 = ma->call_back_seq;
    __atomic_store_n(&g_px.cut, 1, __ATOMIC_RELEASE);
    CHECK(CALL_WAIT(3000, mc->call_rejoining == call_id && !mc->in_call));
    /* ...and dana sees her marked as away, not gone. */
    CHECK(CALL_WAIT(3000, ma->call.n_parts == 2 && away_in(ma, mc->user_id) == 1));
    oca_client_reconnect(c);
    CHECK(CALL_WAIT(8000, mc->in_call && mc->call_back_seq == back + 1));
    CHECK(mc->call.call_id == call_id && mc->call_rejoining == 0 && mc->call_lost_seq == 0);
    CHECK(ma->call.n_parts == 2 && ma->call.epoch > epoch);
    CHECK(CALL_WAIT(3000, away_in(ma, mc->user_id) == 0));   /* back: not away */
    CHECK(ma->call_back_seq == back_a0);
    /* Heard since: faye's engine started afresh on the rejoin, so what it
     * counts from dana arrived after it. */
    CHECK(CALL_WAIT(8000, (occ_call_engine_stats(ec, &sc), sc.n_peers == 1 && sc.peers[0].keyed &&
                           sc.peers[0].packets > 25) && heard(&ta, 2) > 1500 && heard(&tc, 0) > 1500));
    printf("  faye's connection cut: back in the same call; dana hears 880 Hz at %.0f, faye 440 Hz at %.0f\n",
           heard(&ta, 2), heard(&tc, 0));

    /* Everyone's path moves. Both rejoin -- a new epoch each -- and are heard by
     * UDP again from the new addresses. */
    uint32_t back_a = ma->call_back_seq, back_c = mc->call_back_seq;
    epoch = ma->call.epoch;
    __atomic_store_n(&g_tap.rebind, 1, __ATOMIC_RELEASE);
    CHECK(CALL_WAIT(10000, ma->call_back_seq > back_a && mc->call_back_seq > back_c &&
                           ma->in_call && mc->in_call && ma->call.n_parts == 2));
    CHECK(ma->call.call_id == call_id && ma->call.epoch > epoch);
    CHECK(CALL_WAIT(6000, (occ_call_engine_stats(ea, &sa), occ_call_engine_stats(ec, &sc),
                           sa.transport == 0 && sc.transport == 0)));
    CHECK(CALL_WAIT(8000, (occ_call_engine_stats(ea, &sa), occ_call_engine_stats(ec, &sc),
                           sa.n_peers == 1 && sa.peers[0].packets > 25 && sc.n_peers == 1 && sc.peers[0].packets > 25) &&
                          heard(&ta, 2) > 1500 && heard(&tc, 0) > 1500));
    printf("  every path moved: both rejoined, by UDP; dana hears 880 Hz at %.0f, faye 440 Hz at %.0f\n",
           heard(&ta, 2), heard(&tc, 0));
    CHECK(ma->call_lost_seq == 0 && mc->call_lost_seq == 0);

    oca_client_call_leave(c, call_id);
    oca_client_call_leave(a, call_id);
    CHECK(CALL_WAIT(3000, !ma->in_call && !mc->in_call));
    oca_client_set_call_media(a, NULL, NULL);
    oca_client_set_call_media(c, NULL, NULL);
    oca_client_stop(c);
    occ_call_engine_free(ea);
    occ_call_engine_free(ec);
    proxy_stop();
}
static void calls_rejoin(oca_client *a, oca_client *b, int port) { media_drive_start(); calls_rejoin_run(a, b, port); media_drive_stop(); }

/* ---- a browser sign-in, end to end (AUTH.md §8.1, §8.2) ---------------------
 * A real daemon with the relay source on, the real client core, and a "browser"
 * played here: it reads the URL the daemon built, mints the token central would —
 * carrying the URL's nonce — and delivers it to the client's loopback address. */

/* A channel list too large for one frame, AND longer than one frame may carry
 * (OCW_CHANNEL_LIST_PAGE): 300 channels, each with a full-length topic, run to
 * about 110 KB against a 65 KiB frame. It used to go out as a single frame whose
 * failed encode left no length, desynchronising the client on connect; and a
 * client kept the first 256 entries of any frame and dropped the rest without a
 * word. Every channel has to arrive, and the one past the first page with its
 * topic whole. */

/* Trust instead of pinning (ARCH-10): a certificate a trusted root vouches for
 * under the workspace's name is taken as it is; one nobody vouches for is shown
 * to the person -- its fingerprint -- and taken only once they say so, and
 * then only that certificate; a CA-issued certificate replaces a trust the
 * person gave, which is forgotten. Reached at this machine's LAN address, where
 * loopback's exemption does not apply. */

/* --- local accounts in the browser (AUTH.md §8.10) --------------------------- */

/* A browser: one HTTP/1.1 exchange at `url` -- https verified as a browser does
 * (a trusted root, and the URL's name), or plain http to loopback -- sending
 * `method`, the extra header lines `hdrs` and `body`. The status, and the whole
 * response in `resp`. The daemon under test is on loopback whatever the name. */

/* The device flow's waits are the client's poll interval, a code's life and the
 * daemon's limit on a connection not yet signed in: all on the one clock, held
 * here and moved on 20 ms at every look while the test waits, so none of them
 * is sat out in real time. */
#define WAIT_FOR_DEV_STEP(cl, cond, step)                                      \
    WAIT_UNTIL_DO((oca_client_tick((cl)), ocs_clock_advance(step)),              \
                  ({ const oca_model *m = oca_client_model((cl)); (void)m; (cond); }))
#define WAIT_FOR_DEV(cl, cond) WAIT_FOR_DEV_STEP(cl, cond, 20)

/* The two clients of the live session, signed in as dana and erik against the
 * daemon run_client_core_tests starts, and that daemon's loop. */
static oca_client            *g_live_a, *g_live_b;
static struct core_loop_arg *g_live_arg;
static pthread_t           *g_live_th;

/* The calls (REQ-150, REQ-301-305, docs/details/CALLS.md): two clients, dana and
 * erik, in a call through the daemon's relay over UDP, over the connection
 * when UDP cannot reach it, and back in after being put out of it. The
 * nightly suite: real media through the call engine. */
static void test_call(void)        { calls_e2e(g_live_a, g_live_b, g_live_arg->port); }
static void test_call_tcp(void)    { calls_tcp(g_live_a, g_live_b); }
static void test_call_rejoin(void) { calls_rejoin(g_live_a, g_live_b, g_live_arg->port); }

int run_client_calls_tests(void) {
    printf("client_calls: a call over UDP and over the connection, cameras, a rejoin after being put out\n");
    if (oc_test_mkdtemp("client_calls", g_dir, sizeof g_dir) != 0) {
        printf("  FAIL client_calls: no directory of its own under $TMPDIR\n");
        return failures + 1;
    }
    mkdir(tpath("calls_data"), 0700);
    setenv("OPENCHIME_DATA_DIR", tpath("calls_data"), 1);

    ocn_tls_server srv;
    CHECK(ocn_tls_server_init(&srv, NULL, NULL) == 0);
    unlink_db(tpath("calls.db"));
    ocd_dbwriter *dbw = ocd_dbwriter_start(tpath("calls.db"));
    if (dbw) ocd_dbwriter_seam_set_pw_mem(dbw, 2048);   /* a cheap Argon2id for tests */
    CHECK(dbw != NULL);
    if (!dbw) { ocn_tls_server_free(&srv); oc_test_rmtree(g_dir); return failures; }
    CHECK(ocd_dbwriter_register_local(dbw, "dana", "pw-dana", OCW_ROLE_OWNER,  2048) != 0);
    CHECK(ocd_dbwriter_register_local(dbw, "erik", "pw-erik", OCW_ROLE_MEMBER, 2048) != 0);
    CHECK(ocd_dbwriter_register_local(dbw, "faye", "pw-faye", OCW_ROLE_MEMBER, 2048) != 0);

    /* A relay, and the tap in front of it that the daemon advertises. */
    g_relay.udp = socket(AF_INET, SOCK_DGRAM, 0);
    g_tap.front = socket(AF_INET6, SOCK_DGRAM, 0);
    int v6only = 0;
    CHECK(setsockopt(g_tap.front, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof v6only) == 0);
    struct sockaddr_in ra; memset(&ra, 0, sizeof ra);
    ra.sin_family = AF_INET; ra.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    struct sockaddr_in6 ta; memset(&ta, 0, sizeof ta);
    ta.sin6_family = AF_INET6; ta.sin6_addr = in6addr_any;
    CHECK(bind(g_relay.udp, (struct sockaddr *)&ra, sizeof ra) == 0);
    CHECK(bind(g_tap.front, (struct sockaddr *)&ta, sizeof ta) == 0);
    socklen_t l = sizeof ra; getsockname(g_relay.udp, (struct sockaddr *)&ra, &l);
    l = sizeof ta; getsockname(g_tap.front, (struct sockaddr *)&ta, &l);
    g_tap.relay_port = ntohs(ra.sin_port);
    pthread_mutex_init(&g_tap.mu, NULL);
    CHECK(pthread_create(&g_tap_th, NULL, tap_thread, NULL) == 0);
    ocd_netloop_set_audio(g_relay.udp, ntohs(ta.sin6_port));

    struct core_loop_arg arg;
    arg.port = 0;   /* the kernel picks (core_loop_start) */
    arg.srv = &srv;
    arg.dbw = dbw;
    arg.stop = 0;
    pthread_t th;
    CHECK(core_loop_start(&arg, &th) == 0);
    oca_client *a = start_as(NULL, "127.0.0.1", arg.port, "dana:pw-dana", NULL, NULL, 1, NULL);
    oca_client *b = start_as(NULL, "127.0.0.1", arg.port, "erik:pw-erik", NULL, NULL, 1, NULL);
    CHECK(a != NULL);
    CHECK(b != NULL);
    g_live_a = a;
    g_live_b = b;
    g_live_arg = &arg;
    g_live_th = &th;
    if (a && b) {
        CHECK(WAIT_FOR(a, m->authed && oca_model_channel((oca_model *)m, 1) != NULL));
        CHECK(WAIT_FOR(b, m->authed && oca_model_channel((oca_model *)m, 1) != NULL));
        test_call();
        test_call_tcp();
        test_call_rejoin();
    }
    if (a) oca_client_stop(a);
    if (b) oca_client_stop(b);

    __atomic_store_n(&arg.stop, 1, __ATOMIC_RELEASE);
    pthread_join(th, NULL);
    ocd_netloop_set_audio(-1, 0);
    __atomic_store_n(&g_tap.stop, 1, __ATOMIC_RELEASE);
    pthread_join(g_tap_th, NULL);
    close(g_relay.udp);
    close(g_tap.front);
    for (int i = 0; i < g_tap.n_cl; i++) close(g_tap.cl[i].up);
    ocd_dbwriter_stop(dbw);
    ocn_tls_server_free(&srv);
    unlink_db(tpath("calls.db"));
    oc_test_rmtree(g_dir);
    return failures;
}
