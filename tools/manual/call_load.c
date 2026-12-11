/* Call load benchmark client (REQ-305, CALLS.md §9). Opens N participants
 * against a running daemon, each a client core (libs/ocapp) with a headless
 * media engine (libs/occall): it signs in on the daemon's page as a person
 * does (testsignin.h), and its microphone is a steady tone, so it sends Opus
 * at the normal frame rate, encrypted, through the relay, as a person talking
 * all the time would. The first starts the call, inviting the rest; the rest
 * join one at a time, and each join is timed until every participant holds
 * the keys of the epoch it began (ARCH-113). Optionally some share a
 * synthetic screen and some send a synthetic camera; and during the hold the
 * last participant leaves and joins again every so often, so rekeying goes on
 * under load. At the end, what the participants heard over the hold: packets
 * lost, and their jitter buffers' targets.
 *
 * The daemon's side -- its CPU, its memory and the relay's traffic -- is read
 * by tools/manual/call_bench.sh while this runs, from the line this writes to
 * stderr when the hold begins. Not part of `make test` (it
 * drives a live daemon). Run it with OPENCHIME_MODE=development and
 * OPENCHIME_DEV_CAPTURE=synthetic, so a screen or a camera is the synthetic one.
 *
 * Usage: call_load <host> <port> <n> <hold_seconds> <user_prefix> <password>
 *                  [share=<k>] [cameras=<k>] [churn=<seconds>] [gap=<ms>]
 *
 * Users are <user_prefix>0 .. <user_prefix>N-1, all with <password>. One line of
 * key=value results on stdout; exit 0 only when every participant joined and
 * every rekey completed. */

#include "oca/client.h"
#include "oca/model.h"
#include "occ/engine.h"
#include "ocv/capture.h"
#include "testsignin.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAX_N         32
#define REKEY_LIMIT_MS 15000
#define MAX_REKEYS    256

typedef struct {
    int              i;
    char             user[64];
    oca_client      *c;
    occ_call_engine *e;
    uint64_t         uid;
    double           phase;
    int              in_call;
} part;

static part g_p[MAX_N];
static int  g_n;

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void nap_ms(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

/* The microphone: a tone of the participant's own pitch, loud enough to be
 * voice to the encoder, so nothing is held back as silence. */
static void tone(void *ctx, int16_t *pcm, int n) {
    part *p = ctx;
    double step = 2.0 * M_PI * (180.0 + 15.0 * p->i) / 16000.0;
    for (int k = 0; k < n; k++) {
        pcm[k] = (int16_t)(6000.0 * sin(p->phase));
        p->phase += step;
    }
    p->phase = fmod(p->phase, 2.0 * M_PI);
}

/* The speaker: what is played is dropped. */
static void sink(void *ctx, const int16_t *pcm, int n) { (void)ctx; (void)pcm; (void)n; }

/* Every client's events folded into its model. */
static void tick_all(void) {
    for (int k = 0; k < g_n; k++) if (g_p[k].c) oca_client_tick(g_p[k].c);
}

/* Tick until `done` says so or `ms` pass: 1 when it did. */
static int wait_for(int (*done)(void *), void *arg, int ms) {
    double end = now_ms() + ms;
    for (;;) {
        tick_all();
        if (done(arg)) return 1;
        if (now_ms() >= end) return 0;
        nap_ms(5);
    }
}

static int is_authed(void *arg) {
    part *p = arg;
    const oca_model *m = oca_client_model(p->c);
    return m && m->authed && m->user_id;
}

static int is_in_call(void *arg) {
    part *p = arg;
    const oca_model *m = oca_client_model(p->c);
    return m && m->in_call && m->call.call_id;
}

static int part_open(part *p, const char *host, int port, const char *pass) {
    char tok[OC_TEST_TOKEN_CAP], ver[OC_TEST_VERIFIER_CAP], why[256];
    if (oc_test_signin(host, port, NULL, p->user, pass, tok, sizeof tok, ver, sizeof ver, why, sizeof why) != 0) {
        fprintf(stderr, "call_load: %s could not sign in: %s\n", p->user, why);
        return -1;
    }
    oca_signin_result res = { "local", ver, tok, NULL };
    p->c = oca_client_start_signin_result(NULL, host, port, &res, NULL, NULL, 0, NULL);
    if (!p->c) return -1;
    occ_call_engine_opts o;
    memset(&o, 0, sizeof o);
    o.source = tone;
    o.sink = sink;
    o.io_ctx = p;
    p->e = occ_call_engine_new(&o);
    if (!p->e) return -1;
    oca_client_set_call_media(p->c, occ_call_engine_media(), p->e);
    if (!wait_for(is_authed, p, 60000)) {
        fprintf(stderr, "call_load: %s was not signed in within 60 s\n", p->user);
        return -1;
    }
    p->uid = oca_client_model(p->c)->user_id;
    return 0;
}

/* Does `p` hold the current keys of everyone else in the call, and they its? */
typedef struct { int upto; } keyed_arg;
static int all_keyed(void *arg) {
    keyed_arg *a = arg;
    for (int k = 0; k < a->upto; k++) {
        if (!g_p[k].in_call) continue;
        occ_call_stats st;
        occ_call_engine_stats(g_p[k].e, &st);
        if (!st.active || !st.epoch) return 0;
        for (int j = 0; j < a->upto; j++) {
            if (j == k || !g_p[j].in_call) continue;
            int have = 0;
            for (int q = 0; q < st.n_peers; q++)
                if (st.peers[q].user_id == g_p[j].uid && st.peers[q].keyed) have = 1;
            if (!have) return 0;
        }
    }
    return 1;
}

static double g_rekey[MAX_REKEYS];
static int    g_n_rekey, g_rekey_failed;

/* `p` into the call `call_id` (or starting it, inviting everyone, when 0), and
 * the time until every participant holds the keys the join brought. */
static uint64_t join_timed(part *p, uint64_t call_id) {
    double t0 = now_ms();
    if (!call_id) {
        uint64_t inv[MAX_N]; int n = 0;
        for (int k = 0; k < g_n; k++) if (&g_p[k] != p) inv[n++] = g_p[k].uid;
        oca_client_call_start(p->c, 0, "Load", inv, n);
    } else {
        oca_client_call_join(p->c, call_id);
    }
    if (!wait_for(is_in_call, p, 20000)) {
        fprintf(stderr, "call_load: %s did not get into the call\n", p->user);
        return 0;
    }
    p->in_call = 1;
    keyed_arg a = { g_n };
    if (wait_for(all_keyed, &a, REKEY_LIMIT_MS)) {
        if (g_n_rekey < MAX_REKEYS) g_rekey[g_n_rekey++] = now_ms() - t0;
    } else {
        fprintf(stderr, "call_load: the keys after %s joined were not all held within %d ms\n", p->user, REKEY_LIMIT_MS);
        g_rekey_failed++;
    }
    return oca_client_model(p->c)->call.call_id;
}

static int cmp_d(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static double quantile(double *v, int n, double q) {
    if (!n) return 0;
    qsort(v, (size_t)n, sizeof v[0], cmp_d);
    int k = (int)(q * (n - 1) + 0.5);
    return v[k];
}

/* Everything participant `k` has heard from everyone, summed. */
typedef struct { uint64_t packets, lost; } heard;
static heard heard_of(int k) {
    heard h = { 0, 0 };
    occ_call_stats st;
    occ_call_engine_stats(g_p[k].e, &st);
    for (int q = 0; q < st.n_peers; q++) { h.packets += st.peers[q].packets; h.lost += st.peers[q].lost; }
    return h;
}

static uint32_t sent_of(int k) {
    occ_call_stats st;
    occ_call_engine_stats(g_p[k].e, &st);
    return st.sent;
}

int main(int argc, char **argv) {
    if (argc < 7) {
        fprintf(stderr, "usage: call_load <host> <port> <n> <hold_seconds> <user_prefix> <password>"
                        " [share=<k>] [cameras=<k>] [churn=<seconds>] [gap=<ms>]\n");
        return 2;
    }
    const char *host = argv[1], *prefix = argv[5], *pass = argv[6];
    int port = atoi(argv[2]), hold = atoi(argv[4]);
    g_n = atoi(argv[3]);
    int share = 0, cameras = 0, churn = 0, gap = 500;
    for (int a = 7; a < argc; a++) {
        if (!strncmp(argv[a], "share=", 6)) share = atoi(argv[a] + 6);
        else if (!strncmp(argv[a], "cameras=", 8)) cameras = atoi(argv[a] + 8);
        else if (!strncmp(argv[a], "churn=", 6)) churn = atoi(argv[a] + 6);
        else if (!strncmp(argv[a], "gap=", 4)) gap = atoi(argv[a] + 4);
        else { fprintf(stderr, "call_load: unknown option %s\n", argv[a]); return 2; }
    }
    if (g_n < 2 || g_n > MAX_N || hold < 1 || share < 0 || share > g_n || cameras < 0 || cameras > g_n) {
        fprintf(stderr, "call_load: n is 2 to %d, hold at least 1 s, share and cameras at most n\n", MAX_N);
        return 2;
    }

    /* Everyone signed in first, so the joins are timed on their own. */
    for (int k = 0; k < g_n; k++) {
        g_p[k].i = k;
        snprintf(g_p[k].user, sizeof g_p[k].user, "%s%d", prefix, k);
        if (part_open(&g_p[k], host, port, pass) != 0) return 1;
    }
    int joined = 0;
    uint64_t call_id = join_timed(&g_p[0], 0);
    if (call_id) joined = 1;
    for (int k = 1; call_id && k < g_n; k++) {
        nap_ms(gap);
        if (join_timed(&g_p[k], call_id)) joined++;
    }

    /* Screens and cameras, the synthetic ones. */
    if (call_id && share) {
        ocv_capture_device d[4];
        int nd = ocv_capture_list_screens(d, 4);
        for (int k = 0; k < share && nd > 0; k++) {
            oca_client_call_share(g_p[k].c, call_id, 1);
            if (occ_call_engine_share_start(g_p[k].e, d[0].id, 1280, 720) != 0)
                fprintf(stderr, "call_load: %s could not share\n", g_p[k].user);
        }
        if (nd <= 0) fprintf(stderr, "call_load: no screen to share (OPENCHIME_DEV_CAPTURE=synthetic?)\n");
    }
    for (int k = 0; call_id && k < cameras; k++) {
        oca_client_call_camera(g_p[k].c, call_id, 1);
        if (occ_call_engine_camera_start(g_p[k].e, NULL, 640, 480, 30) != 0)
            fprintf(stderr, "call_load: %s could not start a camera\n", g_p[k].user);
    }

    /* The hold: what is heard from here on is the measurement. */
    heard h0[MAX_N]; uint32_t s0[MAX_N];
    for (int k = 0; k < g_n; k++) { h0[k] = heard_of(k); s0[k] = sent_of(k); }
    double t_hold = now_ms(), t_end = t_hold + hold * 1000.0, next_churn = churn ? t_hold + churn * 1000.0 : 0;
    fprintf(stderr, "call_load: the hold begins\n");   /* call_bench.sh measures the daemon from here */
    fflush(stderr);
    double jit_sum = 0, jit_max = 0; long jit_n = 0;
    while (now_ms() < t_end) {
        tick_all();
        for (int k = 0; k < g_n; k++) {
            if (!g_p[k].in_call) continue;
            occ_call_stats st;
            occ_call_engine_stats(g_p[k].e, &st);
            jit_sum += st.target_ms; jit_n++;
            if (st.target_ms > jit_max) jit_max = st.target_ms;
        }
        if (call_id && churn && now_ms() >= next_churn) {
            part *p = &g_p[g_n - 1];
            oca_client_call_leave(p->c, call_id);
            p->in_call = 0;
            nap_ms(gap);
            tick_all();
            join_timed(p, call_id);
            next_churn = now_ms() + churn * 1000.0;
        }
        nap_ms(100);
    }
    double secs = (now_ms() - t_hold) / 1000.0;
    double loss_sum = 0, loss_max = 0; int loss_n = 0;
    uint64_t sent = 0, got = 0;
    for (int k = 0; k < g_n; k++) {
        heard h = heard_of(k);
        uint64_t dp = h.packets - h0[k].packets, dl = h.lost - h0[k].lost;
        double l = dp + dl ? 100.0 * (double)dl / (double)(dp + dl) : 0;
        loss_sum += l; loss_n++;
        if (l > loss_max) loss_max = l;
        sent += sent_of(k) - s0[k];
        got += dp;
    }
    double rk[MAX_REKEYS];
    memcpy(rk, g_rekey, sizeof rk);
    printf("participants=%d joined=%d hold_s=%.1f share=%d cameras=%d churn_s=%d rekeys=%d rekey_failed=%d "
           "rekey_ms_p50=%.0f rekey_ms_p95=%.0f rekey_ms_max=%.0f loss_pct_avg=%.2f loss_pct_max=%.2f "
           "jitter_target_ms_avg=%.0f jitter_target_ms_max=%.0f audio_sent_pps=%.0f audio_heard_pps=%.0f\n",
           g_n, joined, secs, share, cameras, churn, g_n_rekey, g_rekey_failed,
           quantile(rk, g_n_rekey, 0.5), quantile(rk, g_n_rekey, 0.95), quantile(rk, g_n_rekey, 1.0),
           loss_n ? loss_sum / loss_n : 0, loss_max, jit_n ? jit_sum / (double)jit_n : 0, jit_max,
           (double)sent / secs, (double)got / secs);
    fflush(stdout);

    for (int k = 0; k < g_n; k++) {
        if (g_p[k].c && call_id && g_p[k].in_call) oca_client_call_leave(g_p[k].c, call_id);
        if (g_p[k].c) { oca_client_set_call_media(g_p[k].c, NULL, NULL); oca_client_stop(g_p[k].c); }
        if (g_p[k].e) occ_call_engine_free(g_p[k].e);
    }
    return joined == g_n && !g_rekey_failed ? 0 : 1;
}
