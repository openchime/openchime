/* The event loop (netloop.c) end to end, through its test seam (netloop.h,
 * ocd_netloop_seam_*): the loop's real dispatch, result delivery and timed
 * sweeps over a database writer run inline, all on this thread. A client here
 * is a connection of the seam: the frames a test sends are fed to it, and what
 * the loop wrote is read back; a sign-in is the page's token, minted without
 * the page (ocd_dbwriter_seam_mint_token), or the page itself as raw HTTP where
 * the password is what is tested. The clock is held, and moved by the tests
 * that are about time, and the sweeps run when a test ticks. The loop's workers
 * -- read-aloud, voice input, the export of a video message, call recording --
 * and the ones a test wires itself -- summaries, release notes, a direct
 * connection's relying party -- run on this thread too, a step at a time when a
 * read finds nothing more waiting; what the loop and they ask of a server
 * outside is answered by a recording hook (fakehttp.h). */
#include "ocs/clock.h"
#include "ocd/webapi.h"
#include "ocd/callrec_render.h"   /* the stand-in codecs (CALLS.md §8) */
#include "ocd/netloop.h"
#include "ocd/activity.h"
#include "ocd/appsocket.h"
#include "ocd/heavy_budget.h"   /* the heavy work's memory */
#include "ocd/enroll.h"        /* the address proof (AUTH.md §3.6) */
#include "ocd/webapp.h"
#include "ocd/webpages.h"     /* the pages' markers and error kinds */
#include "ocd/pwpolicy.h"     /* OCD_PW_RULE_TEXT, said beside a new password */
#include "ocs/port.h"      /* ocs_mkdir */
#include "ocd/audio.h"
#include "ocd/config.h"
#include "ocd/dbwriter.h"
#include "ocd/ioloop.h"
#include "ocw/framebuf.h"
#include "ocw/protocol.h"
#include "ocn/tls.h"
#include "ocd/tts_render.h"
#include "ocd/stt_render.h"
#include "ocd/widget.h"
#include "check.h"
#include "fakecentral.h"
#include "ocd/hookfwd.h"
#include "testenv.h"      /* the suite's own directory */
#include "testsignin.h"   /* a person's sign-in, on the daemon's page */
#include "ocd/sum_worker.h"
#include "sqlite3.h"
#include "oca/signin.h"       /* a verifier and its challenge, as a client makes them */
#include "ocd/localissuer.h"   /* a token the daemon did not sign, to refuse */
#include "issuer.h"        /* central's demo invite, minted here (AUTH.md §8.12) */
#include "ocd/devicecodes.h"
#include "ocd/oidcrp.h"        /* a direct connection's worker */
#include "ocd/jwt.h"
#include "ocd/webhooks_out.h"
#include "ocd/apppkg.h"
#include "ocd/apprt.h"
#include "ocd/unfurl.h"     /* a link preview, fetched for a replaced text */
#include "ocd/tgz.h"
#include "testpki.h"
#include <sys/mman.h>
#include <fcntl.h>
#include "widget_token.h"     /* a site's token for its visitor */
#include <mbedtls/md.h>
#include "oct/json.h"          /* a summary's document, parsed */
#include "ocd/export_render.h" /* the export's stub codecs (ARCH-135) */
#include "ocd/export_worker.h" /* where a copy is stored */
#include "ocd/release_notes.h" /* the clients' release notes (PROTOCOL.md §5.16r) */
#include "ocd/blobstore.h"
#include "ocd/feed_worker.h"  /* a channel's feeds, fetched by a stub */
#include "ocm/mp4.h"
#include <errno.h>
#include <mbedtls/sha256.h>
#include "ocd/totp.h"          /* a second step's codes, as an authenticator makes them */
#include "ocd/jwt.h"           /* ocd_base64url_encode */
#include "wa_fixture.h"    /* a passkey, as a browser's authenticator answers */
#include "fakehttp.h"      /* the servers the daemon calls out to, answered in place */
#include "dlp_endpoint.h"  /* the DLP stand-in (DLP.md) */
#include "preview_samples.h" /* an image to upload */
#include <mbedtls/base64.h>
#include <mbedtls/pk.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>

#include <arpa/inet.h>
#include <math.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* The Argon2id memory, in KiB, of the accounts the tests make and the
 * passwords the pages set: the least the daemon takes (auth.c), since what is
 * tested here is never the hash. */
#define PW_KIB 64

/* The daemon a test talks to through the seam: a writer started inline, and
 * the loop's state over it. */
typedef struct {
    ocd_dbwriter     *dbw;
    ocd_netloop_test *t;
    char              db[64];    /* its database, in the suite's directory */
    int               borrowed;  /* the shared daemon's writer, under a loop of its own */
} daemon_t;

/* The suite's directory (oc_test_mkdtemp): its databases and blobs, nobody
 * else's, so no other suite, run or checkout shares a path with it. */
static char g_dir[512];
/* The shared daemon most tests run against, and the one clients open to now:
 * the shared one, or a test's own. */
static daemon_t  g_shared;
static daemon_t *g_d;
/* The workers a test wires itself, stepped with the loop's when a read finds
 * nothing waiting (seam_work): summaries, release notes, a direct connection's
 * relying party. NULL when the test has none. */
static ocd_sum_worker           *g_sum_wk;
static ocd_release_notes_worker *g_rn_wk;
static ocd_feed_worker          *g_feed_wk;   /* stepped in seam_work */
static ocd_oidcrp               *g_rp;
/* Set while a test holds every worker where it is, to see what the loop does
 * while their work is under way. */
static int g_workers_held;
/* The relay's port: the socket the daemons take (ocd_netloop_set_audio). */
static int            g_audio_udp = -1;
static uint16_t       g_audio_port;
/* The account the output-cap test floods from. */
static uint64_t       g_flooder;
/* A file in it, into one of a few rotating buffers so two can be named in one
 * call. */
static const char *tpath(const char *name) {
    static char bufs[4][700];
    static int k;
    char *b = bufs[k++ & 3];
    return oc_test_path(b, sizeof bufs[0], g_dir, name);
}
/* A database's three files, gone. */
static void db_unlink(const char *name) {
    char p[720];
    unlink(tpath(name));
    snprintf(p, sizeof p, "%s-wal", tpath(name)); unlink(p);
    snprintf(p, sizeof p, "%s-shm", tpath(name)); unlink(p);
}

/* A daemon over a fresh database `db`, its writer inline and its loop the seam;
 * the configuration as loaded now. 0, or -1 with nothing left running. */
static int daemon_start(daemon_t *d, const char *db) {
    memset(d, 0, sizeof *d);
    snprintf(d->db, sizeof d->db, "%s", db);
    db_unlink(db);
    d->dbw = ocd_dbwriter_seam_start_inline(tpath(db));
    if (!d->dbw) return -1;
    ocd_dbwriter_seam_set_pw_mem(d->dbw, PW_KIB);   /* a cheap Argon2id for tests */
    d->t = ocd_netloop_seam_start(d->dbw);
    if (!d->t) { ocd_dbwriter_stop(d->dbw); d->dbw = NULL; return -1; }
    return 0;
}
static void daemon_stop(daemon_t *d) {
    ocd_netloop_seam_stop(d->t);
    ocd_dbwriter_stop(d->dbw);
    db_unlink(d->db);
    memset(d, 0, sizeof *d);
}
/* The shared daemon's loop stopped (one seam at a time), its database kept, and
 * the call socket it held given back; own_end starts it again. */
static void shared_pause(void) {
    ocd_netloop_seam_stop(g_shared.t);
    g_shared.t = NULL;
}
/* A test's own daemon, in place of the shared one (shared_pause): the
 * configuration reloaded first, so whatever the test set in the environment is
 * the daemon's. */
static int own_begin(daemon_t *d, const char *db) {
    char cfgerr[128];
    shared_pause();
    ocd_config_load(cfgerr, sizeof cfgerr);
    int rc = daemon_start(d, db);
    g_d = rc == 0 ? d : NULL;
    return rc;
}
/* A loop of the test's own over the shared daemon's writer and database,
 * started with the configuration as the test set it -- the configuration given
 * to the seam, for a test about what the loop reads at its start, rather than a
 * daemon made for it. 0, or -1. */
static int own_seam(daemon_t *d) {
    char cfgerr[128];
    shared_pause();
    ocd_config_load(cfgerr, sizeof cfgerr);
    memset(d, 0, sizeof *d);
    d->dbw = g_shared.dbw;
    d->borrowed = 1;
    snprintf(d->db, sizeof d->db, "%s", g_shared.db);
    d->t = d->dbw ? ocd_netloop_seam_start(d->dbw) : NULL;
    g_d = d->t ? d : NULL;
    return d->t ? 0 : -1;
}
/* The test's daemon stopped, and the shared one started again with the
 * configuration as it is now and the suite's call socket. */
static void own_end(daemon_t *d) {
    char cfgerr[128];
    if (d->borrowed) { ocd_netloop_seam_stop(d->t); memset(d, 0, sizeof *d); }
    else if (d->t || d->dbw) daemon_stop(d);          /* a test may have stopped the loop itself */
    ocd_config_load(cfgerr, sizeof cfgerr);
    if (g_audio_udp >= 0) ocd_netloop_set_audio(g_audio_udp, g_audio_port);
    g_shared.t = g_shared.dbw ? ocd_netloop_seam_start(g_shared.dbw) : NULL;
    g_d = &g_shared;
}
/* A fresh daemon of the test's own, with the suite's first people in it --
 * alice the owner, bob and carol -- so what it finds is only what it made. */
static int own_fresh(daemon_t *d, const char *db) {
    if (own_begin(d, db) != 0) return -1;
    int ok = ocd_dbwriter_register_local(d->dbw, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB) != 0 &&
             ocd_dbwriter_register_local(d->dbw, "bob", "pw-bob", OCW_ROLE_MEMBER, PW_KIB) != 0 &&
             ocd_dbwriter_register_local(d->dbw, "carol", "pw", OCW_ROLE_MEMBER, PW_KIB) != 0;
    return ok ? 0 : -1;
}
/* The loop's timed sweeps, once, at the clock as it reads now. */
static void tick(void) { ocd_netloop_seam_tick(g_d->t); }
/* The clock, moved on `ms` and the sweeps run at it. */
static void pass_ms(uint64_t ms) { ocs_clock_advance(ms); tick(); }

/* token + seq(u16 BE) + stream(u8) + payload -> the relay. */
static void udp_send_stream(int fd, const struct sockaddr_in *to, const uint8_t *tok, size_t tlen,
                            uint16_t seq, uint8_t stream, const char *payload) {
    uint8_t pkt[128]; size_t pl = payload ? strlen(payload) : 0;
    memcpy(pkt, tok, tlen);
    pkt[tlen] = (uint8_t)(seq >> 8); pkt[tlen + 1] = (uint8_t)seq;
    pkt[tlen + 2] = stream;
    if (pl) memcpy(pkt + tlen + 3, payload, pl);
    sendto(fd, pkt, tlen + 3 + pl, 0, (const struct sockaddr *)to, sizeof *to);
}
/* ...on the audio stream. */
static void udp_send_audio_n(int fd, const struct sockaddr_in *to, const uint8_t *tok, size_t tlen,
                             uint16_t seq, const char *payload) {
    udp_send_stream(fd, to, tok, tlen, seq, OCW_CALL_STREAM_AUDIO, payload);
}
static void udp_send_audio(int fd, const struct sockaddr_in *to, const uint8_t *tok,
                           uint16_t seq, const char *payload) {
    udp_send_audio_n(fd, to, tok, OCD_AUDIO_TOKEN_RAND, seq, payload);
}
/* The stream of the last datagram udp_recv_audio took. */
static uint8_t g_udp_stream;
/* A forwarded datagram, if one is waiting: sender(u64) seq(u16) stream(u8)
 * payload. -1 when none is. Through the seam the relay has sent everything it
 * will before the pump returns, so nothing is waited for. */
static int udp_recv_audio(int fd, uint64_t *sender, uint16_t *seq, char *out, size_t cap) {
    uint8_t pkt[256];
    if (g_d && g_d->t) ocd_netloop_seam_relay(g_d->t);   /* what is waiting for the relay, relayed */
    ssize_t n = recv(fd, pkt, sizeof pkt, MSG_DONTWAIT);
    if (n < (ssize_t)OCD_AUDIO_S2C_HDR) return -1;
    uint64_t s = 0; for (int i = 0; i < 8; i++) s = (s << 8) | pkt[i];
    *sender = s; *seq = (uint16_t)((pkt[8] << 8) | pkt[9]);
    g_udp_stream = pkt[10];
    size_t pl = (size_t)n - OCD_AUDIO_S2C_HDR; if (pl > cap) pl = cap;
    memcpy(out, pkt + OCD_AUDIO_S2C_HDR, pl);
    return (int)pl;
}


static int mk_udp_client(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    return fd;
}

/* A client: a connection of the current daemon's seam. What the seam wrote to
 * it is gathered in `in` and read a frame at a time from `in_off`. */
typedef struct {
    daemon_t *d;
    uint64_t  id;
    uint8_t  *in;
    size_t    in_len, in_off, in_cap;
} client;

/* A connection of the current daemon's seam, from `source`, as accepted and
 * through its handshake. 0, or -1. */
static int seam_open_from(client *c, const char *source) {
    memset(c, 0, sizeof *c);
    c->d = g_d;
    c->id = g_d && g_d->t ? ocd_netloop_seam_open(g_d->t, source) : 0;
    if (!c->id) { c->d = NULL; return -1; }
    return 0;
}
static int seam_open(client *c) { return seam_open_from(c, "127.0.0.1"); }

/* One through admission (ocd_netloop_seam_connect): from `peer`, after what a
 * forwarder wrote before TLS. */
static int seam_connect(client *c, const char *peer, const uint8_t *prefix, size_t prefix_len) {
    memset(c, 0, sizeof *c);
    c->d = g_d;
    c->id = ocd_netloop_seam_connect(g_d->t, peer, prefix, prefix_len);
    if (!c->id) { c->d = NULL; return -1; }
    return 0;
}

static void client_close(client *c) {
    if (!c->d) return;
    if (c->d->t) ocd_netloop_seam_hangup(c->d->t, c->id);
    free(c->in);
    c->in = NULL;
    c->d = NULL;
}

/* Bytes from the client: fed to the seam, which runs what they start to the
 * end before this returns; -1 when the connection was already closed. */
static int send_frame(client *c, const uint8_t *buf, size_t len) {
    if (!c->d || !c->d->t || !ocd_netloop_seam_is_open(c->d->t, c->id)) return -1;
    (void)ocd_netloop_seam_feed_to(c->d->t, c->id, buf, len);
    return 0;
}

/* The workers' turn, on this thread: the loop's (ocd_netloop_seam_work) and
 * the ones the test wired itself, each stepped at the held clock, and what
 * they posted delivered, until none has anything left to do. A summary model
 * that calls back into the test while it runs is not stepped again from
 * inside itself. Unless the test holds them: then only what is outstanding is
 * run. */
static int g_in_sum_step;
static void seam_work(daemon_t *d) {
    if (!d || !d->t) return;
    if (g_workers_held) { ocd_netloop_seam_pump(d->t); return; }
    for (;;) {
        size_t n = ocd_netloop_seam_work(d->t);
        if (g_sum_wk && !g_in_sum_step) {
            g_in_sum_step = 1;
            while (ocd_sum_worker_step(g_sum_wk, ocs_clock_mono_ms())) n++;
            g_in_sum_step = 0;
        }
        if (g_rn_wk) n += (size_t)ocd_release_notes_step(g_rn_wk, ocs_clock_wall_ms());
        if (g_rp) n += (size_t)ocd_oidcrp_step(g_rp);
        if (g_feed_wk) n += (size_t)ocd_feed_worker_step(g_feed_wk);
        if (!n) return;
    }
}

/* What the seam has written to `c` since, appended to what is unread. */
static int seam_gather(client *c) {
    size_t n = 0;
    const uint8_t *out = ocd_netloop_seam_output_of(c->d->t, c->id, &n);
    if (!n) return 0;
    if (c->in_off && c->in_off == c->in_len) c->in_off = c->in_len = 0;
    if (c->in_len + n > c->in_cap) {
        size_t nc = c->in_cap ? c->in_cap : 65536;
        while (nc < c->in_len + n) nc *= 2;
        uint8_t *g = realloc(c->in, nc);
        if (!g) return -1;
        c->in = g; c->in_cap = nc;
    }
    memcpy(c->in + c->in_len, out, n);
    c->in_len += n;
    ocd_netloop_seam_take_of(c->d->t, c->id);
    return 1;
}

/* The next whole frame the seam wrote to `c`, or -1 when it has written no
 * more: what is outstanding is run first, and the workers stepped, so nothing
 * they would still write is missed. The payload lasts until the next read. */
static int read_frame_raw(client *c, ocw_header *hdr, ocw_rbuf *payload) {
    if (!c->d) return -1;
    for (int round = 0; ; round++) {
        size_t have = c->in_len - c->in_off;
        if (have >= 4) {
            const uint8_t *f = c->in + c->in_off;
            size_t whole = 4 + ((size_t)f[0] << 24 | (size_t)f[1] << 16 | (size_t)f[2] << 8 | f[3]);
            if (whole <= have) {
                c->in_off += whole;
                return ocw_parse_frame(f, whole, hdr, payload) == OCW_OK ? 0 : -1;
            }
        }
        if (round == 2 || !c->d->t) return -1;
        if (round == 1) seam_work(c->d);
        if (seam_gather(c) < 0) return -1;
    }
}

/* Presence/typing are tenant-wide async notifications the server may inject into
 * any connection at any time (a peer coming online, a member typing). Verticals
 * that aren't testing presence use this wrapper so those frames don't desync
 * their expected read stream; the presence/typing test uses read_frame_raw. */
static int read_frame(client *c, ocw_header *hdr, ocw_rbuf *payload) {
    for (;;) {
        int r = read_frame_raw(c, hdr, payload);
        if (r != 0) return r;
        /* Also skip the post-AUTH_OK WORKSPACE_INFO and TTS_INFO pushes (like
         * presence/typing, they arrive unsolicited and would desync a fixed
         * expected-frame stream). */
        if (hdr->msg_type != OCW_MSG_PRESENCE_UPDATE &&
            hdr->msg_type != OCW_MSG_TYPING_UPDATE &&
            hdr->msg_type != OCW_MSG_WORKSPACE_INFO &&
            hdr->msg_type != OCW_MSG_WORKSPACE_SETTINGS &&
            hdr->msg_type != OCW_MSG_READ_CURSOR &&     /* seen-by, beside reads (REQ-090) */
            hdr->msg_type != OCW_MSG_SERVER_BUILD &&
            hdr->msg_type != OCW_MSG_CAPABILITIES &&
            hdr->msg_type != OCW_MSG_TTS_INFO &&
            hdr->msg_type != OCW_MSG_STT_INFO &&
            hdr->msg_type != OCW_MSG_CALL_STATE &&
            hdr->msg_type != OCW_MSG_CHANNEL_GROUPS &&  /* beside every CHANNEL_INFO (REQ-309) */
            hdr->msg_type != OCW_MSG_GROUP_INFO &&      /* the groups, unasked after a sign-in's */
            hdr->msg_type != OCW_MSG_GROUPS_END &&      /*   user list (REQ-307) */
            hdr->msg_type != OCW_MSG_ALERTS_SUMMARY &&  /* an owner's or admin's, at sign-in (REQ-263) */
            hdr->msg_type != OCW_MSG_PROFILE_FIELDS &&  /* the workspace's own, at sign-in and on a change */
            hdr->msg_type != OCW_MSG_LINKIFIERS &&      /* likewise (MARKDOWN.md §4) */
            /* Every live message frame is followed by its ACTION (REQ-058,
             * ARCH-115); the action verticals read them with read_frame_raw. */
            hdr->msg_type != OCW_MSG_ACTION)
            return 0;
    }
}

static int send_hello(client *c, uint16_t mn, uint16_t mx) {
    uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_hello h = { mn, mx, ocw_slice_str("itest") };
    if (ocw_encode_hello(&w, &h) != OCW_OK) return -1;
    return send_frame(c, buf, w.len);
}

static int do_handshake(client *c) {
    /* Track the codec, not a literal: hardcoding 1 here meant a protocol bump
     * failed this test rather than the mismatch it is supposed to detect. */
    if (send_hello(c, OCW_PROTOCOL_VERSION, OCW_PROTOCOL_VERSION) != 0) return -1;
    ocw_header hdr; ocw_rbuf p;
    if (read_frame(c, &hdr, &p) != 0 || hdr.msg_type != OCW_MSG_WELCOME) return -1;
    ocw_welcome wel;
    if (ocw_decode_welcome(&p, &wel) != OCW_OK) return -1;
    /* The daemon follows WELCOME with AUTH_CHALLENGE advertising its methods. */
    if (read_frame(c, &hdr, &p) != 0 || hdr.msg_type != OCW_MSG_AUTH_CHALLENGE) return -1;
    ocw_auth_challenge ch;
    if (ocw_decode_auth_challenge(&p, &ch) != OCW_OK) return -1;
    for (uint8_t i = 0; i < ch.n_sources; i++)
        if (ch.sources[i].kind == OCW_SOURCE_LOCAL) return 0;
    return -1;
}

/* What the last do_auth was told of voice input: the capability, and the cap. */
static int      g_auth_stt;
static uint32_t g_auth_stt_max_ms;

static int g_auth_summarize;   /* the last sign-in was told "summarize" (REQ-310) */
static int g_auth_polls;       /* ... and "polls" (REQ-225) */
static int g_auth_export;      /* ... and "h264-export" (ARCH-135) */
static int g_auth_callrec;     /* ... and "call-recording" (CALLS.md §8) */
static ocw_alerts_summary g_auth_alerts;   /* what the last owner's or admin's sign-in was told */
/* The last sign-in's WORKSPACE_SETTINGS: up to 8 key/value pairs. */
static char g_auth_settings[OCW_WS_SETTINGS_MAX][2][128];
/* The WORKSPACE_ADDRESS the last do_auth was sent, or "" when none was. */
static char g_auth_address[256];
static int  g_auth_settings_n;

/* AUTH with a sign-in's token and its verifier, and the post-auth pushes read,
 * so the stream is positional after. */
static int auth_with(client *c, const char *tok, const char *ver, uint64_t *user_id) {
    uint8_t buf[8192]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_auth a = { OCW_AUTH_OIDC, ocw_slice_str("local"), ocw_slice_str(tok), ocw_slice_str(ver), { NULL, 0 } };
    if (ocw_encode_auth(&w, OCW_PROTOCOL_VERSION, &a) != 0) return -1;
    if (send_frame(c, buf, w.len) != 0) return -1;
    ocw_header hdr; ocw_rbuf p;
    if (read_frame(c, &hdr, &p) != 0 || hdr.msg_type != OCW_MSG_AUTH_OK) return -1;
    ocw_auth_ok ok;
    if (ocw_decode_auth_ok(&p, &ok) != OCW_OK) return -1;
    *user_id = ok.user_id;
    /* The daemon pushes WORKSPACE_INFO immediately after AUTH_OK (before the
     * presence snapshot). Consume it here so both read_frame and the raw
     * presence/typing test start from a clean stream. */
    if (read_frame_raw(c, &hdr, &p) != 0 || hdr.msg_type != OCW_MSG_WORKSPACE_INFO) return -1;
    {
        /* It tells the client the video cap its recorder stays within: the
         * default here, as nothing sets OPENCHIME_MAX_VIDEO_SIZE (REQ-164). */
        ocw_workspace_info wi;
        if (ocw_decode_workspace_info(&p, &wi) != OCW_OK || wi.max_video_size != 160ull * 1024 * 1024) return -1;
    }
    /* Then the workspace's settings, read-only (CONFIG.md's client-visible
     * rows), kept for the test that checks them. */
    if (read_frame_raw(c, &hdr, &p) != 0 || hdr.msg_type != OCW_MSG_WORKSPACE_SETTINGS) return -1;
    {
        ocw_workspace_settings ws;
        if (ocw_decode_workspace_settings(&p, &ws) != OCW_OK) return -1;
        g_auth_settings_n = 0;
        for (uint8_t k = 0; k < ws.count && k < OCW_WS_SETTINGS_MAX; k++) {
            snprintf(g_auth_settings[k][0], sizeof g_auth_settings[k][0], "%.*s", (int)ws.keys[k].len, (const char *)ws.keys[k].ptr);
            snprintf(g_auth_settings[k][1], sizeof g_auth_settings[k][1], "%.*s", (int)ws.values[k].len, (const char *)ws.values[k].ptr);
            g_auth_settings_n++;
        }
    }
    /* Then where the workspace is now, when it has an address: a managed
     * address, or a name adopted from central (TLS.md) -- kept for its test. */
    g_auth_address[0] = '\0';
    if (read_frame_raw(c, &hdr, &p) != 0) return -1;
    if (hdr.msg_type == OCW_MSG_WORKSPACE_ADDRESS) {
        ocw_workspace_address wa;
        if (ocw_decode_workspace_address(&p, &wa) != OCW_OK || wa.address.len >= sizeof g_auth_address) return -1;
        memcpy(g_auth_address, wa.address.ptr, wa.address.len);
        g_auth_address[wa.address.len] = '\0';
        if (read_frame_raw(c, &hdr, &p) != 0) return -1;
    }
    /* Then which build the daemon is (About in a client): always, and never empty. */
    if (hdr.msg_type != OCW_MSG_SERVER_BUILD) return -1;
    {
        ocw_server_build sb;
        if (ocw_decode_server_build(&p, &sb) != OCW_OK || sb.build.len == 0) return -1;
    }
    /* Then what this daemon offers (REQ-295), told to every client at auth. */
    if (read_frame_raw(c, &hdr, &p) != 0 || hdr.msg_type != OCW_MSG_CAPABILITIES) return -1;
    {
        ocw_capabilities cp;
        if (ocw_decode_capabilities(&p, &cp) != OCW_OK) return -1;
        g_auth_stt = 0;
        g_auth_summarize = 0;
        g_auth_polls = 0;
        g_auth_export = 0;
        g_auth_callrec = 0;
        for (uint8_t k = 0; k < cp.count; k++) {
            if (cp.names[k].len == strlen(OCW_CAP_CALL_RECORDING) &&
                memcmp(cp.names[k].ptr, OCW_CAP_CALL_RECORDING, cp.names[k].len) == 0) g_auth_callrec = 1;
            if (cp.names[k].len == strlen(OCW_CAP_H264_EXPORT) &&
                memcmp(cp.names[k].ptr, OCW_CAP_H264_EXPORT, cp.names[k].len) == 0) g_auth_export = 1;
            if (cp.names[k].len == strlen(OCW_CAP_POLLS) &&
                memcmp(cp.names[k].ptr, OCW_CAP_POLLS, cp.names[k].len) == 0) g_auth_polls = 1;
            if (cp.names[k].len == 3 && memcmp(cp.names[k].ptr, OCW_CAP_STT, 3) == 0) g_auth_stt = 1;
            if (cp.names[k].len == strlen(OCW_CAP_SUMMARIZE) &&
                memcmp(cp.names[k].ptr, OCW_CAP_SUMMARIZE, cp.names[k].len) == 0) g_auth_summarize = 1;
        }
    }
    /* Then read-aloud's voices, sent whether or not it is offered. */
    if (read_frame_raw(c, &hdr, &p) != 0 || hdr.msg_type != OCW_MSG_TTS_INFO) return -1;
    { ocw_tts_info ti; if (ocw_decode_tts_info(&p, &ti) != OCW_OK) return -1; }
    /* Then voice input's recognizer, likewise sent whether or not it is offered. */
    if (read_frame_raw(c, &hdr, &p) != 0 || hdr.msg_type != OCW_MSG_STT_INFO) return -1;
    { ocw_stt_info si; if (ocw_decode_stt_info(&p, &si) != OCW_OK) return -1; g_auth_stt_max_ms = si.max_segment_ms; }
    /* Then the pause (REQ-278), which outlives the session that set it and so is
     * told at auth rather than only on request. Asserted, not skipped: a fresh
     * account is not paused, and reading it here keeps every later test's stream
     * positional. */
    if (read_frame_raw(c, &hdr, &p) != 0 || hdr.msg_type != OCW_MSG_SNOOZE) return -1;
    { ocw_snooze sn; if (ocw_decode_snooze(&p, &sn) != OCW_OK) return -1; }
    /* Then, for an owner or admin only, the daemon's critical failures (REQ-263). */
    if (ok.role == OCW_ROLE_OWNER || ok.role == OCW_ROLE_ADMIN) {
        if (read_frame_raw(c, &hdr, &p) != 0 || hdr.msg_type != OCW_MSG_ALERTS_SUMMARY) return -1;
        ocw_alerts_summary sm;
        if (ocw_decode_alerts_summary(&p, &sm) != OCW_OK) return -1;
        g_auth_alerts = sm;
    }
    /* Then the workspace's own profile fields, always, empty when it has none. */
    if (read_frame_raw(c, &hdr, &p) != 0 || hdr.msg_type != OCW_MSG_PROFILE_FIELDS) return -1;
    {
        ocw_profile_field pf[OCW_MAX_PROFILE_FIELDS]; uint8_t npf = 0;
        if (ocw_decode_profile_fields(&p, pf, &npf) != OCW_OK) return -1;
    }
    /* Then its linkifiers (MARKDOWN.md §4), always, empty when it has none. */
    if (read_frame_raw(c, &hdr, &p) != 0 || hdr.msg_type != OCW_MSG_LINKIFIERS) return -1;
    {
        static ocw_linkifier_entry lk[OCW_MAX_LINKIFIERS]; uint16_t nlk = 0;
        if (ocw_decode_linkifiers(&p, lk, OCW_MAX_LINKIFIERS, &nlk) != OCW_OK) return -1;
    }
    return 0;
}

/* The page's token for `user`, an enabled local account of daemon `d`, and its
 * verifier, minted without the page or its password check
 * (ocd_dbwriter_seam_mint_token): the account looked up in the database once
 * what was submitted has run. 0, or -1 when there is no such account. */
static int local_token(daemon_t *d, const char *user, char *tok, size_t tcap, char *ver, size_t vcap) {
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    uint64_t uid = 0;
    if (!d || !d->t) return -1;
    ocd_netloop_seam_pump(d->t);
    if (sqlite3_open_v2(tpath(d->db), &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK &&
        sqlite3_prepare_v2(db, "SELECT id FROM users WHERE subject='local:'||? AND disabled=0;", -1, &st, NULL) ==
            SQLITE_OK) {
        sqlite3_bind_text(st, 1, user, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st) == SQLITE_ROW) uid = (uint64_t)sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    sqlite3_close(db);
    return uid ? oc_test_mint_signin(d->dbw, uid, tok, tcap, ver, vcap) : -1;
}

/* Sign `c` in as `user`, with the page's token minted for the account without
 * the page or its password check (local_token): what is tested here is the
 * session, and the page has tests of its own (the password is not looked at). */
static int do_auth(client *c, const char *user, const char *pass, uint64_t *user_id) {
    char tok[OC_TEST_TOKEN_CAP], ver[OC_TEST_VERIFIER_CAP];
    (void)pass;
    if (local_token(c->d, user, tok, sizeof tok, ver, sizeof ver) != 0) return -1;
    return auth_with(c, tok, ver, user_id);
}

/* --- HTTP through the seam --------------------------------------------------- */

/* One request to the current daemon, as raw HTTP on a connection of the seam
 * from `source` (`plain`: on the health port's site): the status (or -1), with
 * the whole response in `resp`. The daemon answers and closes before the feed
 * returns, or holds the connection while what it waits on is outstanding. */
static int seam_http_from(const char *source, int plain, const char *req, size_t len, char *resp, size_t cap) {
    resp[0] = '\0';
    uint64_t id = ocd_netloop_seam_open_http(g_d->t, source, plain);
    if (!id) return -1;
    (void)ocd_netloop_seam_feed_to(g_d->t, id, (const uint8_t *)req, len);
    ocd_netloop_seam_pump(g_d->t);
    size_t n = 0;
    const uint8_t *out = ocd_netloop_seam_output_of(g_d->t, id, &n);
    if (n > cap - 1) n = cap - 1;
    memcpy(resp, out, n);
    resp[n] = '\0';
    ocd_netloop_seam_hangup(g_d->t, id);
    return strncmp(resp, "HTTP/1.1 ", 9) == 0 ? atoi(resp + 9) : -1;
}

/* An HTTP connection of the current daemon's seam, for a test that writes its
 * request itself (send_frame) and reads the answer (http_read_response): a
 * peer that did not negotiate oc/1 on the TLS port. 0, or -1. */
static int http_seam_open(client *c) {
    memset(c, 0, sizeof *c);
    c->d = g_d;
    c->id = ocd_netloop_seam_open_http(g_d->t, "127.0.0.1", 0);
    if (!c->id) { c->d = NULL; return -1; }
    return 0;
}

/* The HTTP response written to `c`, NUL-terminated, once what the daemon waited
 * on to answer has been run. Its length. */
static size_t http_read_response(client *c, char *buf, size_t cap) {
    ocd_netloop_seam_pump(c->d->t);
    size_t n = 0;
    const uint8_t *out = ocd_netloop_seam_output_of(c->d->t, c->id, &n);
    if (n > cap - 1) n = cap - 1;
    if (n) memcpy(buf, out, n);
    buf[n] = '\0';
    return n;
}

/* One request to the pages, as a browser sends it; the status, and the whole
 * response in `resp`. `origin` NULL sends none. */
static int web_call(const char *method, const char *path, const char *origin, const char *ctype, const char *body,
                    char *resp, size_t cap) {
    static char req[70000];
    char ob[300] = "", cb[160] = "";
    if (origin) snprintf(ob, sizeof ob, "Origin: %s\r\n", origin);
    if (ctype) snprintf(cb, sizeof cb, "Content-Type: %s\r\n", ctype);
    size_t bl = body ? strlen(body) : 0;
    int n = snprintf(req, sizeof req, "%s %s HTTP/1.1\r\nHost: web.test\r\n%s%sContent-Length: %zu\r\n"
                     "Connection: close\r\n\r\n%s", method, path, ob, cb, bl, body ? body : "");
    if (n < 0 || (size_t)n >= sizeof req) { resp[0] = '\0'; return -1; }
    return seam_http_from("127.0.0.1", 0, req, (size_t)n, resp, cap);
}

#define FORM "application/x-www-form-urlencoded"
#define GOOD_ORIGIN "https://web.test"

/* The page's own sign-in, through the seam (AUTH.md §8.10): the form posted with
 * the password, checked as the page checks it, and the token its 303 carries.
 * 0 with `tok` and `ver`, or -1. */
static int page_signin(const char *user, const char *pass, char *tok, size_t tcap, char ver[OC_TEST_VERIFIER_CAP]) {
    static char resp[65536];
    char ch[OC_TEST_VERIFIER_CAP], u[256], p[1024], body[1600];
    if (oc_test_pkce(ver, ch) != 0) return -1;
    pct(user, u, sizeof u); pct(pass, p, sizeof p);
    snprintf(body, sizeof body, "redirect_uri=%s&nonce=%s&username=%s&password=%s", REDIRECT, ch, u, p);
    if (web_call("POST", "/signin", GOOD_ORIGIN, FORM, body, resp, sizeof resp) != 303) return -1;
    const char *l = strstr(resp, "\r\nLocation: ");
    const char *q = l ? strchr(l + 12, '?') : NULL;
    char query[OC_TEST_TOKEN_CAP + 64];
    if (!q) return -1;
    snprintf(query, sizeof query, "%.*s", (int)strcspn(q + 1, "\r\n"), q + 1);
    return oct_query_get(query, "token", tok, tcap) == 1 ? 0 : -1;
}

/* A sign-up through the seam with an invitation or the first-run setup token
 * (`invite`, 64 hex characters): the account is made and signed in, as
 * oc_test_signup does over TLS. 0 with `token` and `verifier`, or -1 with
 * `why` (the status). */
static int seam_signup(const char *invite, const char *user, const char *pass, char *token, size_t tcap,
                       char *verifier, size_t vcap, char *why, size_t wcap) {
    static char resp[65536];
    char ver[OC_TEST_VERIFIER_CAP], ch[OC_TEST_VERIFIER_CAP], u[256], p[1024], body[3000];
    if (vcap < sizeof ver || oc_test_pkce(ver, ch) != 0) { snprintf(why, wcap, "no verifier"); return -1; }
    pct(user, u, sizeof u); pct(pass, p, sizeof p);
    snprintf(body, sizeof body, "redirect_uri=%s&nonce=%s&invite=%s&username=%s&password=%s&confirm=%s",
             REDIRECT, ch, invite, u, p, p);
    int st = web_call("POST", "/signup", GOOD_ORIGIN, FORM, body, resp, sizeof resp);
    const char *l = st == 303 ? strstr(resp, "\r\nLocation: ") : NULL;
    const char *q = l ? strchr(l + 12, '?') : NULL;
    char query[OC_TEST_TOKEN_CAP + 64];
    if (!q) { snprintf(why, wcap, "/signup: HTTP %d", st); return -1; }
    snprintf(query, sizeof query, "%.*s", (int)strcspn(q + 1, "\r\n"), q + 1);
    if (oct_query_get(query, "token", token, tcap) != 1) { snprintf(why, wcap, "/signup: 303 with no token"); return -1; }
    memcpy(verifier, ver, sizeof ver);
    return 0;
}

/* Sign `c` in through the page itself, the password checked: for the tests
 * whose subject is the password. */
static int do_auth_page(client *c, const char *user, const char *pass, uint64_t *user_id) {
    char tok[OC_TEST_TOKEN_CAP], ver[OC_TEST_VERIFIER_CAP];
    if (page_signin(user, pass, tok, sizeof tok, ver) != 0) return -1;
    return auth_with(c, tok, ver, user_id);
}

/* The password page (AUTH.md §8.10): `user`'s password from `current` to
 * `next`. 0 when the page reports it changed. */
static int change_password(const char *user, const char *current, const char *next) {
    static char resp[65536];
    char u[256], c[1024], n[1024], body[3400];
    pct(user, u, sizeof u); pct(current, c, sizeof c); pct(next, n, sizeof n);
    snprintf(body, sizeof body, "username=%s&current=%s&password=%s&confirm=%s", u, c, n, n);
    int st = web_call("POST", "/account/password", GOOD_ORIGIN, FORM, body, resp, sizeof resp);
    return st == 200 && oc_test_page_result(resp, "password-changed") ? 0 : -1;
}

static void test_version_reject(void) {
    client c;
    CHECK(seam_open(&c) == 0);
    CHECK(send_hello(&c, OCW_PROTOCOL_VERSION + 1, OCW_PROTOCOL_VERSION + 1) == 0);  /* too new */
    ocw_header hdr; ocw_rbuf p;
    CHECK(read_frame(&c, &hdr, &p) == 0);
    CHECK(hdr.msg_type == OCW_MSG_REJECT);
    ocw_reject rej;
    CHECK(ocw_decode_reject(&p, &rej) == OCW_OK);
    CHECK(rej.code == OCW_ERR_VERSION_TOO_NEW);
    client_close(&c);

    /* And the previous version is refused as TOO_OLD. This is what a version
     * bump has to buy to be worth making: v8 reassigned TYPING/TYPING_UPDATE to
     * 0x007E/0x007F, so a v7 peer's TYPING frame would arrive as PROFILE_INFO —
     * the daemon advertises min == max == OCW_PROTOCOL_VERSION precisely so that
     * pair never reaches a decoder. */
    client d;
    CHECK(seam_open(&d) == 0);
    CHECK(send_hello(&d, OCW_PROTOCOL_VERSION - 1, OCW_PROTOCOL_VERSION - 1) == 0);
    CHECK(read_frame(&d, &hdr, &p) == 0);
    CHECK(hdr.msg_type == OCW_MSG_REJECT);
    CHECK(ocw_decode_reject(&p, &rej) == OCW_OK);
    CHECK(rej.code == OCW_ERR_VERSION_TOO_OLD);
    client_close(&d);
}

/* Edit + delete over the wire (REQ-032/051/052): the author edits, the fan-out
 * reaches every member, an owner moderator-deletes another user's message, and a
 * follow-up edit on the tombstone is refused with a non-fatal ERROR. */
static void test_edit_delete_vertical(void) {
    client a, b;   /* a = owner (moderator), b = author */
    CHECK(seam_open(&a) == 0);
    CHECK(seam_open(&b) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);   /* owner */
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);        /* member */

    /* bob sends; learn the id from his SEND_ACK, and drain both members' BROADCAST. */
    uint8_t idem[OCW_IDEM_SIZE]; memset(idem, 0x3D, sizeof idem);
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s = {0}; s.channel_id = 1; memcpy(s.idem, idem, OCW_IDEM_SIZE);
    s.body = ocw_slice_str("first draft");
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);

    uint64_t mid = 0;
    for (int i = 0; i < 2; i++) {
        ocw_header hdr; ocw_rbuf p; CHECK(read_frame(&b, &hdr, &p) == 0);
        if (hdr.msg_type == OCW_MSG_SEND_ACK) {
            ocw_send_ack ack; CHECK(ocw_decode_send_ack(&p, &ack) == OCW_OK);
            mid = ack.message_id;
        }
    }
    CHECK(mid != 0);
    { ocw_header hdr; ocw_rbuf p; CHECK(read_frame(&a, &hdr, &p) == 0);
      CHECK(hdr.msg_type == OCW_MSG_BROADCAST); }

    /* bob edits his own message -> both members receive MSG_EDITED, new body. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_edit e = { 1, mid, ocw_slice_str("second draft") };
    CHECK(ocw_encode_edit(&w, OCW_PROTOCOL_VERSION, &e) == OCW_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    for (int who = 0; who < 2; who++) {
        client *cc = who ? &a : &b;
        ocw_header hdr; ocw_rbuf p; CHECK(read_frame(cc, &hdr, &p) == 0);
        CHECK(hdr.msg_type == OCW_MSG_MSG_EDITED);
        ocw_msg_edited m; CHECK(ocw_decode_msg_edited(&p, &m) == OCW_OK);
        CHECK(m.message_id == mid && m.author_id == ub);
        CHECK(m.body.len == 12 && memcmp(m.body.ptr, "second draft", 12) == 0);   /* contract: the test's own input, echoed */
    }

    /* alice (owner) moderator-deletes bob's message -> both get MSG_DELETED with
     * deleted_by == alice, author == bob (self vs moderator, REQ-032). */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_delete d = { 1, mid };
    CHECK(ocw_encode_delete(&w, OCW_PROTOCOL_VERSION, &d) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    for (int who = 0; who < 2; who++) {
        client *cc = who ? &a : &b;
        ocw_header hdr; ocw_rbuf p; CHECK(read_frame(cc, &hdr, &p) == 0);
        CHECK(hdr.msg_type == OCW_MSG_MSG_DELETED);
        ocw_msg_deleted m; CHECK(ocw_decode_msg_deleted(&p, &m) == OCW_OK);
        CHECK(m.message_id == mid && m.author_id == ub && m.deleted_by == ua);
    }

    /* A follow-up edit on the tombstone is refused with a non-fatal ERROR whose
     * context echoes the offending message id (8 bytes, big-endian). */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_edit e2 = { 1, mid, ocw_slice_str("third") };
    CHECK(ocw_encode_edit(&w, OCW_PROTOCOL_VERSION, &e2) == OCW_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    { ocw_header hdr; ocw_rbuf p; CHECK(read_frame(&b, &hdr, &p) == 0);
      CHECK(hdr.msg_type == OCW_MSG_ERROR);
      ocw_error er; CHECK(ocw_decode_error(&p, &er) == OCW_OK);
      CHECK(er.code == OCW_ERR_UNKNOWN_MESSAGE && er.fatal == 0);
      CHECK(er.context.len == 8);
      uint64_t ctx = 0; for (int i = 0; i < 8; i++) ctx = (ctx << 8) | er.context.ptr[i];
      CHECK(ctx == mid);
    }

    client_close(&a);
    client_close(&b);
}

/* Channel management over the wire (REQ-031/033/050): create a private channel,
 * a non-member is refused, an invite grants access + pushes CHANNEL_INFO to the
 * invitee, both members then exchange a BROADCAST, and a third user never sees
 * the private channel in LIST_CHANNELS. */
static int read_type(client *c, uint16_t type, ocw_header *hdr, ocw_rbuf *p);   /* below */

/* A channel's managers over the wire (REQ-036b): the creator is named in the
 * channel's state, and a grant reaches the channel's other members as a
 * CHANNEL_INFO naming the new manager. */
static void test_channel_managers_vertical(void) {
    client a, b;
    CHECK(seam_open(&a) == 0);
    CHECK(seam_open(&b) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    client a2;                                        /* alice's second device */
    uint64_t ua2 = 0;
    CHECK(seam_open(&a2) == 0 && do_handshake(&a2) == 0 && do_auth(&a2, "alice", "pw-alice", &ua2) == 0 && ua2 == ua);
    uint8_t buf[256]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;

    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_channel cch = { ocw_slice_str("mgr-room"), 1, {0}, {0} };
    CHECK(ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &cch) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    static ocw_channel_info info;
    CHECK(ocw_decode_channel_info(&p, &info) == OCW_OK);
    CHECK(info.creator_id == ua && info.n_managers == 1 && info.managers[0] == ua);
    uint64_t cid = info.channel_id;
    /* alice's other device is given the channel she made there. */
    CHECK(read_type(&a2, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    { static ocw_channel_info i2; CHECK(ocw_decode_channel_info(&p, &i2) == OCW_OK && i2.channel_id == cid && i2.joined); }
    client_close(&a2);

    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_channel_ref jr = { cid };
    CHECK(ocw_encode_join_channel(&w, OCW_PROTOCOL_VERSION, &jr) == OCW_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    /* alice, in it, is told he joined. */
    CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    CHECK(ocw_decode_channel_info(&p, &info) == OCW_OK && info.channel_id == cid);

    /* alice names bob: her ack and his push both name him. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_channel_member_op mo = { cid, ub };
    CHECK(ocw_encode_channel_add_manager(&w, OCW_PROTOCOL_VERSION, &mo) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    CHECK(ocw_decode_channel_info(&p, &info) == OCW_OK && info.channel_id == cid && info.n_managers == 2);
    CHECK(read_type(&b, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    CHECK(ocw_decode_channel_info(&p, &info) == OCW_OK && info.channel_id == cid);
    int named = 0;
    for (uint16_t i = 0; i < info.n_managers; i++) if (info.managers[i] == ub) named = 1;
    CHECK(named);

    client_close(&a);
    client_close(&b);
}

/* A channel's bookmarks over the wire: a change reaches every connected
 * member as the whole list; a member lists them; a non-member is refused. */
static void test_bookmarks_fanout(void) {
    client a, b;
    CHECK(seam_open(&a) == 0 && seam_open(&b) == 0);
    CHECK(do_handshake(&a) == 0 && do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0 && do_auth(&b, "bob", "pw-bob", &ub) == 0);
    uint8_t buf[512]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_channel cch = { ocw_slice_str("marks-room"), 1, {0}, {0} };
    CHECK(ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &cch) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    static ocw_channel_info info;
    CHECK(ocw_decode_channel_info(&p, &info) == OCW_OK);
    uint64_t cid = info.channel_id;
    /* bob, not in it, may not list them. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_list_bookmarks lb = { cid };
    CHECK(ocw_encode_list_bookmarks(&w, OCW_PROTOCOL_VERSION, &lb) == OCW_OK && send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_ERROR, &hdr, &p) == 0);
    { ocw_error e; CHECK(ocw_decode_error(&p, &e) == OCW_OK && e.code == OCW_ERR_NOT_A_MEMBER); }
    /* In it, he hears alice's change as the whole list, as she does. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_channel_ref jr = { cid };
    CHECK(ocw_encode_join_channel(&w, OCW_PROTOCOL_VERSION, &jr) == OCW_OK && send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_bookmark sb = { cid, 0, ocw_slice_str("Design"), ocw_slice_str("https://example.com/design"), 0 };
    CHECK(ocw_encode_set_bookmark(&w, OCW_PROTOCOL_VERSION, &sb) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    static ocw_bookmarks bm;
    CHECK(read_type(&a, OCW_MSG_BOOKMARKS, &hdr, &p) == 0 && ocw_decode_bookmarks(&p, &bm) == OCW_OK && bm.n == 1);
    CHECK(read_type(&b, OCW_MSG_BOOKMARKS, &hdr, &p) == 0 && ocw_decode_bookmarks(&p, &bm) == OCW_OK &&
          bm.channel_id == cid && bm.n == 1 && bm.items[0].title.len == 6 && !memcmp(bm.items[0].title.ptr, "Design", 6));
    /* And lists them himself; he may not change them. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_list_bookmarks(&w, OCW_PROTOCOL_VERSION, &lb) == OCW_OK && send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_BOOKMARKS, &hdr, &p) == 0 && ocw_decode_bookmarks(&p, &bm) == OCW_OK && bm.n == 1);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_remove_bookmark rb = { cid, bm.items[0].id };
    CHECK(ocw_encode_remove_bookmark(&w, OCW_PROTOCOL_VERSION, &rb) == OCW_OK && send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_ERROR, &hdr, &p) == 0);
    { ocw_error e; CHECK(ocw_decode_error(&p, &e) == OCW_OK && e.code == OCW_ERR_FORBIDDEN); }
    client_close(&a);
    client_close(&b);
}

/* The stub feed server: what the next fetch answers (status 0: no answer),
 * and what each fetch asked for. */
static struct {
    int  status;
    char body[8192];
    char etag[64];
    int  fetches;
    char last_url[256];
    char last_extra[512];
} g_feed_srv;

static int stub_feed_fetch(void *ctx, const char *url, const char *extra, ocd_public_resp *out) {
    (void)ctx;
    g_feed_srv.fetches++;
    snprintf(g_feed_srv.last_url, sizeof g_feed_srv.last_url, "%s", url);
    snprintf(g_feed_srv.last_extra, sizeof g_feed_srv.last_extra, "%s", extra ? extra : "");
    if (!g_feed_srv.status) return -1;
    memset(out, 0, sizeof *out);
    out->status = g_feed_srv.status;
    snprintf(out->etag, sizeof out->etag, "%s", g_feed_srv.etag);
    if (g_feed_srv.status == 200) {
        out->body = strdup(g_feed_srv.body);
        out->len = strlen(g_feed_srv.body);
    }
    return 0;
}

/* The stub's feed: items `from`..`to`, the newest first. */
static void feed_serve(int from, int to) {
    size_t o = (size_t)snprintf(g_feed_srv.body, sizeof g_feed_srv.body,
                                "<rss version=\"2.0\"><channel><title>Example news</title>");
    for (int i = to; i >= from; i--)
        o += (size_t)snprintf(g_feed_srv.body + o, sizeof g_feed_srv.body - o,
                              "<item><title>Post %d</title><link>https://news.example.test/%d</link>"
                              "<guid>id-%d</guid></item>", i, i, i);
    snprintf(g_feed_srv.body + o, sizeof g_feed_srv.body - o, "</channel></rss>");
    g_feed_srv.status = 200;
    snprintf(g_feed_srv.etag, sizeof g_feed_srv.etag, "\"v%d\"", to);
}

/* The next BROADCAST `c` is sent: its body into `body`, the name it is under into `name`. */
static int read_post(client *c, char *body, size_t bcap, char *name, size_t ncap) {
    ocw_header hdr; ocw_rbuf p;
    if (read_type(c, OCW_MSG_BROADCAST, &hdr, &p) != 0) return -1;
    ocw_broadcast bc;
    if (ocw_decode_broadcast(&p, &bc) != OCW_OK) return -1;
    snprintf(body, bcap, "%.*s", (int)bc.body.len, (const char *)bc.body.ptr);
    snprintf(name, ncap, "%.*s", (int)bc.author_name.len, (const char *)bc.author_name.ptr);
    return 0;
}

/* A channel's feed over the wire: an owner adds it and every member hears the
 * list; the loop takes it when due and the worker fetches it, asking with the
 * last answer's validators; the first poll posts the newest item, under the
 * feed's title; a later one the new items, at most five and the rest counted;
 * ten failures in a row pause it, with one notice and the list told again. */
/* The clock moved on `ms`, the sweeps run, and what they handed the workers done. */
static void feed_pass(uint64_t ms) { pass_ms(ms); seam_work(g_d); }

static void test_channel_feed_vertical(void) {
    memset(&g_feed_srv, 0, sizeof g_feed_srv);
    g_feed_wk = ocd_feed_worker_new(g_d->dbw, stub_feed_fetch, NULL);
    CHECK(g_feed_wk != NULL);
    ocd_netloop_set_feed_worker(g_feed_wk);
    client a, b;
    CHECK(seam_open(&a) == 0 && seam_open(&b) == 0);
    CHECK(do_handshake(&a) == 0 && do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0 && do_auth(&b, "bob", "pw-bob", &ub) == 0);
    uint8_t buf[512]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_channel cch = { ocw_slice_str("feeds-room"), 1, {0}, {0} };
    CHECK(ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &cch) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    static ocw_channel_info info;
    CHECK(ocw_decode_channel_info(&p, &info) == OCW_OK);
    uint64_t cid = info.channel_id;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_channel_ref jr = { cid };
    CHECK(ocw_encode_join_channel(&w, OCW_PROTOCOL_VERSION, &jr) == OCW_OK && send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);

    /* bob, a member, may not add one. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_channel_feed sf = { OCW_FEED_ADD, cid, 0, ocw_slice_str("https://news.example.test/rss.xml") };
    CHECK(ocw_encode_set_channel_feed(&w, OCW_PROTOCOL_VERSION, &sf) == OCW_OK && send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_ERROR, &hdr, &p) == 0);
    { ocw_error e; CHECK(ocw_decode_error(&p, &e) == OCW_OK && e.code == OCW_ERR_FORBIDDEN); }
    /* alice adds it: both hear the list, untitled until it is fetched. */
    feed_serve(1, 3);
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_set_channel_feed(&w, OCW_PROTOCOL_VERSION, &sf) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    ocw_channel_feed_entry fe[OCW_MAX_CHANNEL_FEEDS]; uint16_t n = 0; uint64_t ch = 0;
    CHECK(read_type(&a, OCW_MSG_CHANNEL_FEEDS, &hdr, &p) == 0);
    CHECK(read_type(&b, OCW_MSG_CHANNEL_FEEDS, &hdr, &p) == 0 &&
          ocw_decode_channel_feeds(&p, &ch, fe, OCW_MAX_CHANNEL_FEEDS, &n) == OCW_OK && ch == cid && n == 1 &&
          fe[0].title.len == 0 && fe[0].added_by == ua && !fe[0].paused);

    /* The first poll: the newest item alone, under the feed's title. */
    feed_pass(0);
    char body[512], name[128];
    CHECK(read_post(&b, body, sizeof body, name, sizeof name) == 0 &&
          !strcmp(body, "Post 3\nhttps://news.example.test/3") && !strcmp(name, "Example news"));
    CHECK(g_feed_srv.fetches == 1 && !strcmp(g_feed_srv.last_url, "https://news.example.test/rss.xml") &&
          g_feed_srv.last_extra[0] == '\0');
    /* The list, titled now (asked for, after whatever was told). */
    ocw_list_channel_feeds lf = { cid };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_list_channel_feeds(&w, OCW_PROTOCOL_VERSION, &lf) == OCW_OK && send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_CHANNEL_FEEDS, &hdr, &p) == 0 &&
          ocw_decode_channel_feeds(&p, &ch, fe, OCW_MAX_CHANNEL_FEEDS, &n) == OCW_OK && n == 1 &&
          fe[0].title.len == 12 && !memcmp(fe[0].title.ptr, "Example news", 12));

    /* Not again before its interval (the loop asks once a minute). */
    feed_pass(14ull * 60000);
    CHECK(g_feed_srv.fetches == 1);
    /* Unchanged (304): asked with the validator it had, and nothing posted. */
    g_feed_srv.status = 304;
    feed_pass(60000);
    CHECK(g_feed_srv.fetches == 2 && strstr(g_feed_srv.last_extra, "If-None-Match: \"v3\"\r\n") != NULL);
    CHECK(read_type(&b, OCW_MSG_BROADCAST, &hdr, &p) == -1);

    /* Seven new items: the five newest, oldest first, and the other two counted. */
    feed_serve(1, 10);
    feed_pass(15ull * 60000);
    CHECK(g_feed_srv.fetches == 3);
    for (int i = 6; i <= 10; i++) {
        char want[64]; snprintf(want, sizeof want, "Post %d\n", i);
        CHECK(read_post(&b, body, sizeof body, name, sizeof name) == 0 && !strncmp(body, want, strlen(want)) &&
              !strcmp(name, "Example news"));
    }
    CHECK(read_post(&b, body, sizeof body, name, sizeof name) == 0 && !strcmp(body, "\xE2\x80\xA6" "and 2 more."));

    /* Ten failures in a row: paused, with one notice, and the list says so. */
    g_feed_srv.status = 0;
    for (int k = 0; k < OCD_FEED_FAILURES_MAX; k++) feed_pass(15ull * 60000);
    CHECK(g_feed_srv.fetches == 3 + OCD_FEED_FAILURES_MAX);
    CHECK(read_post(&b, body, sizeof body, name, sizeof name) == 0 && strstr(body, "paused") && name[0] == '\0');
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_list_channel_feeds(&w, OCW_PROTOCOL_VERSION, &lf) == OCW_OK && send_frame(&b, buf, w.len) == 0);
    for (int k = 0; k < 2 && !(n == 1 && fe[0].paused); k++)   /* the list as told, then as asked for */
        CHECK(read_type(&b, OCW_MSG_CHANNEL_FEEDS, &hdr, &p) == 0 &&
              ocw_decode_channel_feeds(&p, &ch, fe, OCW_MAX_CHANNEL_FEEDS, &n) == OCW_OK);
    CHECK(n == 1 && fe[0].paused == 1);
    feed_pass(15ull * 60000);
    CHECK(g_feed_srv.fetches == 3 + OCD_FEED_FAILURES_MAX);   /* not fetched again */
    CHECK(read_type(&b, OCW_MSG_BROADCAST, &hdr, &p) == -1);

    /* Removed by alice: both hear the empty list. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_channel_feed rf = { OCW_FEED_REMOVE, cid, fe[0].feed_id, ocw_slice_str("") };
    CHECK(ocw_encode_set_channel_feed(&w, OCW_PROTOCOL_VERSION, &rf) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_CHANNEL_FEEDS, &hdr, &p) == 0 &&
          ocw_decode_channel_feeds(&p, &ch, fe, OCW_MAX_CHANNEL_FEEDS, &n) == OCW_OK && n == 0);
    client_close(&a);
    client_close(&b);
    ocd_netloop_set_feed_worker(NULL);
    ocd_feed_worker_stop(g_feed_wk);
    g_feed_wk = NULL;
}

static void test_channels_vertical(void) {
    client a, b, cc;
    CHECK(seam_open(&a) == 0);
    CHECK(seam_open(&b) == 0);
    CHECK(seam_open(&cc) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_handshake(&b) == 0);
    CHECK(do_handshake(&cc) == 0);
    uint64_t ua = 0, ub = 0, uc = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&cc, "carol", "pw", &uc) == 0);

    uint8_t buf[256]; ocw_wbuf w;
    ocw_header hdr; ocw_rbuf p;

    /* alice creates a private channel and auto-joins. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_channel cch = { ocw_slice_str("war-room"), 0, {0}, {0} };
    CHECK(ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &cch) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_CHANNEL_INFO);
    ocw_channel_info info; CHECK(ocw_decode_channel_info(&p, &info) == OCW_OK);
    CHECK(info.is_public == 0 && info.joined == 1);
    uint64_t cid = info.channel_id;

    /* bob is not a member: his SEND is refused with a non-fatal NOT_A_MEMBER. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s1 = {0}; s1.channel_id = cid; memset(s1.idem, 0x11, OCW_IDEM_SIZE);
    s1.body = ocw_slice_str("intruding");
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s1) == OCW_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    CHECK(read_frame(&b, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_ERROR);
    ocw_error er; CHECK(ocw_decode_error(&p, &er) == OCW_OK);
    CHECK(er.code == OCW_ERR_NOT_A_MEMBER && er.fatal == 0);

    /* alice invites bob: alice gets a CHANNEL_INFO ack, bob gets a pushed one. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_channel_member_op inv = { cid, ub };
    CHECK(ocw_encode_invite_to_channel(&w, OCW_PROTOCOL_VERSION, &inv) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_CHANNEL_INFO);
    CHECK(read_frame(&b, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_CHANNEL_INFO);
    ocw_channel_info pushed; CHECK(ocw_decode_channel_info(&p, &pushed) == OCW_OK);
    CHECK(pushed.channel_id == cid && pushed.joined == 1);

    /* Now bob posts to the private channel; both members receive the BROADCAST.
     * His @channel reaches them under the workspace's default rule (REQ-221),
     * and the frame says so. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s2 = {0}; s2.channel_id = cid; memset(s2.idem, 0x22, OCW_IDEM_SIZE);
    s2.body = ocw_slice_str("@channel war plans");
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s2) == OCW_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    /* By type: bob was just told, in his DM with the workspace, that alice
     * added him, and everyone connected was told the workspace's sender
     * (USER_LIST) when that notice made it. */
    uint64_t bmid = 0;
    if (read_type(&b, OCW_MSG_SEND_ACK, &hdr, &p) == 0) {
        ocw_send_ack ack; CHECK(ocw_decode_send_ack(&p, &ack) == OCW_OK); bmid = ack.message_id;
    }
    CHECK(bmid != 0);
    CHECK(read_type(&a, OCW_MSG_BROADCAST, &hdr, &p) == 0);
    ocw_broadcast bc; CHECK(ocw_decode_broadcast(&p, &bc) == OCW_OK);
    CHECK(bc.channel_id == cid && bc.author_id == ub && bc.message_id == bmid);
    CHECK(bc.broadcast_stored == 1);

    /* carol (a non-member) never sees the private channel in LIST_CHANNELS. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_list_channels(&w, OCW_PROTOCOL_VERSION) == OCW_OK);
    CHECK(send_frame(&cc, buf, w.len) == 0);
    CHECK(read_type(&cc, OCW_MSG_CHANNEL_LIST, &hdr, &p) == 0);
    ocw_channel_list_entry ents[64]; uint16_t n = 0;
    CHECK(ocw_decode_channel_list(&p, ents, 64, &n) == OCW_OK);
    int saw_private = 0, saw_general = 0;
    for (uint16_t i = 0; i < n && i < 64; i++) {
        if (ents[i].channel_id == cid) saw_private = 1;
        if (ents[i].channel_id == 1)   saw_general = 1;
    }
    CHECK(saw_general == 1 && saw_private == 0);

    client_close(&a);
    client_close(&b);
    client_close(&cc);
}

/* Threads over the wire (REQ-060): a reply is delivered as THREAD_REPLY (never a
 * BROADCAST in the main scroll), LIST_THREAD streams the replies + a THREAD
 * terminator, and a reconnect backfill carries a THREAD_META for the parent. */
static void test_threads_vertical(void) {
    daemon_t own;
    CHECK(own_fresh(&own, "itest_threads.db") == 0);
    client a, b;
    CHECK(seam_open(&a) == 0);
    CHECK(seam_open(&b) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    /* A third member who never touches the thread. THREAD_REPLY's `participant`
     * byte is per-recipient (REQ-061) and the fan-out encodes the frame twice to
     * carry it, so proving it needs someone the answer differs for. */
    client d;
    CHECK(seam_open(&d) == 0);
    CHECK(do_handshake(&d) == 0);
    uint64_t ud = 0;
    CHECK(do_auth(&d, "carol", "pw", &ud) == 0);

    uint8_t buf[256]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;

    /* alice posts a top-level message; learn its id, drain both BROADCASTs. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s = {0}; s.channel_id = 1; memset(s.idem, 0x71, OCW_IDEM_SIZE);
    s.body = ocw_slice_str("thread root");
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    uint64_t mid = 0;
    for (int i = 0; i < 2; i++) {
        CHECK(read_frame(&a, &hdr, &p) == 0);
        if (hdr.msg_type == OCW_MSG_SEND_ACK) { ocw_send_ack ack; CHECK(ocw_decode_send_ack(&p, &ack) == OCW_OK); mid = ack.message_id; }
    }
    CHECK(mid != 0);
    CHECK(read_frame(&b, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_BROADCAST);
    CHECK(read_frame(&d, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_BROADCAST);

    /* bob replies: he gets a SEND_ACK, and every member gets a THREAD_REPLY (not
     * a BROADCAST — the reply stays out of the main scroll). */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send_reply sr = {0}; sr.channel_id = 1; memset(sr.idem, 0x72, OCW_IDEM_SIZE);
    sr.parent_id = mid; sr.body = ocw_slice_str("first reply");
    CHECK(ocw_encode_send_reply(&w, OCW_PROTOCOL_VERSION, &sr) == OCW_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    ocw_thread_reply tr = {0};
    for (int i = 0; i < 2; i++) {          /* bob: SEND_ACK + THREAD_REPLY */
        CHECK(read_frame(&b, &hdr, &p) == 0);
        CHECK(hdr.msg_type == OCW_MSG_SEND_ACK || hdr.msg_type == OCW_MSG_THREAD_REPLY);
        if (hdr.msg_type == OCW_MSG_THREAD_REPLY) {
            CHECK(ocw_decode_thread_reply(&p, &tr) == OCW_OK);
            CHECK(tr.participant == 1);    /* he wrote the reply */
        }
    }
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_THREAD_REPLY);
    CHECK(ocw_decode_thread_reply(&p, &tr) == OCW_OK);
    CHECK(tr.parent_id == mid && tr.author_id == ub && tr.reply_count == 1);
    CHECK(tr.body.len == 11 && memcmp(tr.body.ptr, "first reply", 11) == 0);   /* contract: the test's own input, echoed */
    CHECK(tr.participant == 1);            /* alice wrote the root */
    /* The same reply, the same instant, the other answer: carol is in the
     * channel and not in the thread. One encoding could not have carried both,
     * which is the whole reason the fan-out encodes two. */
    CHECK(read_frame(&d, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_THREAD_REPLY);
    ocw_thread_reply trc = {0};
    CHECK(ocw_decode_thread_reply(&p, &trc) == OCW_OK);
    CHECK(trc.message_id == tr.message_id);
    CHECK(trc.participant == 0);
    CHECK(trc.body.len == 11 && memcmp(trc.body.ptr, "first reply", 11) == 0);   /* contract: the test's own input, echoed */

    /* Then every member is sent the parent's THREAD_META (REQ-060): the new
     * count, the reply's time and who replied, so an open transcript keeps
     * them without a reload. Read past the reply's ACTION. */
    client *members[3] = { &a, &b, &d };
    for (int k = 0; k < 3; k++) {
        CHECK(read_type(members[k], OCW_MSG_THREAD_META, &hdr, &p) == 0);
        ocw_thread_meta tm; memset(&tm, 0, sizeof tm);
        CHECK(ocw_decode_thread_meta(&p, &tm) == OCW_OK);
        CHECK(tm.message_id == mid && tm.reply_count == 1 && tm.last_reply_at == tr.server_time);
        CHECK(tm.n_repliers == 1 && tm.repliers[0] == ub);
    }

    /* alice opens the thread: the reply is streamed, then a THREAD terminator. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_list_thread lt = { 1, mid };
    CHECK(ocw_encode_list_thread(&w, OCW_PROTOCOL_VERSION, &lt) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_THREAD_REPLY);
    CHECK(ocw_decode_thread_reply(&p, &tr) == OCW_OK && tr.parent_id == mid);
    /* A replay reports participation truthfully — it is the same question, and
     * the client suppresses its own toasts for history it asked for. */
    CHECK(tr.participant == 1);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_THREAD);
    ocw_thread th; CHECK(ocw_decode_thread(&p, &th) == OCW_OK);
    CHECK(th.parent_id == mid && th.count == 1);

    /* A reconnecting member backfills the channel: the parent replays as a
     * BROADCAST followed by a THREAD_META carrying its reply count. */
    client c;
    CHECK(seam_open(&c) == 0);
    CHECK(do_handshake(&c) == 0);
    uint64_t uc = 0;
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_cursor cur = { 1, 0 };
    ocw_backfill_request req = { 1, &cur };
    CHECK(ocw_encode_backfill_request(&w, OCW_PROTOCOL_VERSION, &req) == OCW_OK);
    CHECK(send_frame(&c, buf, w.len) == 0);
    int saw_meta = 0;
    for (int i = 0; i < 3000; i++) {
        CHECK(read_frame(&c, &hdr, &p) == 0);
        if (hdr.msg_type == OCW_MSG_BROADCAST) { ocw_broadcast bx; CHECK(ocw_decode_broadcast(&p, &bx) == OCW_OK); }
        else if (hdr.msg_type == OCW_MSG_THREAD_META) {
            ocw_thread_meta tm; CHECK(ocw_decode_thread_meta(&p, &tm) == OCW_OK);
            if (tm.message_id == mid) { saw_meta = 1; CHECK(tm.reply_count == 1 && tm.n_repliers == 1 && tm.repliers[0] == ub); }
        } else if (hdr.msg_type == OCW_MSG_REACTION_UPDATED) {
            /* A backfill also carries the reaction state of what it replays, so
             * reactions survive a reload on a client that caches nothing. */
            ocw_reaction_updated ru; CHECK(ocw_decode_reaction_updated(&p, &ru) == OCW_OK);
        } else if (hdr.msg_type == OCW_MSG_BACKFILL_DONE) break;
        else CHECK(0 /* unexpected frame during backfill */);
    }
    CHECK(saw_meta == 1);

    client_close(&a);
    client_close(&b);
    client_close(&c);
    client_close(&d);
    own_end(&own);
}

static int read_type(client *c, uint16_t type, ocw_header *hdr, ocw_rbuf *p);   /* below */

/* The next frame on the wire, raw, must be the ACTION for `mid`: the daemon
 * follows every live message frame with exactly one, and the client relies on
 * nothing coming between them (REQ-058, ARCH-115). */
static int next_is_action(client *c, uint64_t mid, uint32_t start, uint32_t len) {
    ocw_header hdr; ocw_rbuf p;
    if (read_frame_raw(c, &hdr, &p) != 0 || hdr.msg_type != OCW_MSG_ACTION) return 0;
    ocw_action ac;
    if (ocw_decode_action(&p, &ac) != OCW_OK) return 0;
    return ac.message_id == mid && ac.text_start == start && ac.text_len == len;
}

/* Read `c`'s frames up to the answer to a request that must fail (LIST_THREAD
 * for a message that does not exist): a fence, after which the connection has
 * been sent everything earlier work produced for it. Returns how many
 * THREAD_META frames came before the fence, or -1 when the fence never came. */
static int metas_before_fence(client *c) {
    uint8_t buf[64]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_list_thread lt = { 1, 0x7FFFFFFFFFFFull };
    if (ocw_encode_list_thread(&w, OCW_PROTOCOL_VERSION, &lt) != OCW_OK || send_frame(c, buf, w.len) != 0) return -1;
    int metas = 0;
    for (int i = 0; i < 256; i++) {
        if (read_frame_raw(c, &hdr, &p) != 0) return -1;
        if (hdr.msg_type == OCW_MSG_THREAD_META) metas++;
        if (hdr.msg_type == OCW_MSG_ERROR) return metas;
    }
    return -1;
}

/* The parent's THREAD_META, live (REQ-060): every member of the channel is
 * sent it after a reply is posted, after the reply's THREAD_REPLY and ACTION,
 * and after a reply is deleted, after the MSG_DELETED, with the repliers worked
 * out again. A member of another channel is sent neither, and a top-level
 * message's delete sends none. */
static void test_thread_meta_vertical(void) {
    client a, b, cc, r;
    uint64_t ua = 0, ub = 0, uc = 0, ur = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(seam_open(&b) == 0 && do_handshake(&b) == 0 && do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(seam_open(&cc) == 0 && do_handshake(&cc) == 0 && do_auth(&cc, "carol", "pw", &uc) == 0);
    /* Someone in the workspace, not in the channel the thread is in. */
    CHECK(seam_open(&r) == 0 && do_handshake(&r) == 0 && do_auth(&r, "tm-outsider", "pw-tmo", &ur) == 0);
    uint8_t buf[256]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;

    /* Alice's private channel, with Bob and Carol in it. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_channel cch = { ocw_slice_str("repliers-room"), 0, {0}, {0} };
    CHECK(ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &cch) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    ocw_channel_info info; CHECK(ocw_decode_channel_info(&p, &info) == OCW_OK);
    uint64_t cid = info.channel_id;
    const uint64_t invitees[2] = { ub, uc };
    client *invited[2] = { &b, &cc };
    for (int k = 0; k < 2; k++) {
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_channel_member_op inv = { cid, invitees[k] };
        CHECK(ocw_encode_invite_to_channel(&w, OCW_PROTOCOL_VERSION, &inv) == OCW_OK && send_frame(&a, buf, w.len) == 0);
        CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
        CHECK(read_type(invited[k], OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    }

    /* The parent. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s = {0}; s.channel_id = cid; memset(s.idem, 0x91, OCW_IDEM_SIZE);
    s.body = ocw_slice_str("the parent");
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_SEND_ACK, &hdr, &p) == 0);
    ocw_send_ack ack; CHECK(ocw_decode_send_ack(&p, &ack) == OCW_OK);
    uint64_t root = ack.message_id;
    CHECK(read_type(&b, OCW_MSG_BROADCAST, &hdr, &p) == 0);
    CHECK(read_type(&cc, OCW_MSG_BROADCAST, &hdr, &p) == 0);

    client *members[3] = { &a, &b, &cc };
    /* A reply from Bob, then one from Carol: each member gets the reply, its
     * ACTION, and next the parent's THREAD_META, newest replier first. */
    const uint8_t idem[2] = { 0x92, 0x93 };
    client *author[2] = { &b, &cc };
    uint64_t reply[2] = { 0, 0 };
    for (int n = 0; n < 2; n++) {
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_send_reply sr = {0}; sr.channel_id = cid; memset(sr.idem, idem[n], OCW_IDEM_SIZE);
        sr.parent_id = root; sr.body = ocw_slice_str("a reply");
        CHECK(ocw_encode_send_reply(&w, OCW_PROTOCOL_VERSION, &sr) == OCW_OK && send_frame(author[n], buf, w.len) == 0);
        for (int k = 0; k < 3; k++) {
            CHECK(read_type(members[k], OCW_MSG_THREAD_REPLY, &hdr, &p) == 0);
            ocw_thread_reply tr; memset(&tr, 0, sizeof tr);
            CHECK(ocw_decode_thread_reply(&p, &tr) == OCW_OK && tr.parent_id == root);
            reply[n] = tr.message_id;
            CHECK(next_is_action(members[k], tr.message_id, 0, 0));
            CHECK(read_frame_raw(members[k], &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_THREAD_META);
            ocw_thread_meta tm; memset(&tm, 0, sizeof tm);
            CHECK(ocw_decode_thread_meta(&p, &tm) == OCW_OK);
            CHECK(tm.message_id == root && tm.reply_count == (uint32_t)(n + 1) && tm.last_reply_at == tr.server_time);
            if (n == 0) CHECK(tm.n_repliers == 1 && tm.repliers[0] == ub);
            else        CHECK(tm.n_repliers == 2 && tm.repliers[0] == uc && tm.repliers[1] == ub);
        }
    }

    /* Carol deletes hers, her only one: each member gets the MSG_DELETED and
     * next the parent's THREAD_META, with Carol gone from the repliers. The
     * count still counts the deleted reply, as it always has. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_delete del = { cid, reply[1] };
    CHECK(ocw_encode_delete(&w, OCW_PROTOCOL_VERSION, &del) == OCW_OK && send_frame(&cc, buf, w.len) == 0);
    for (int k = 0; k < 3; k++) {
        CHECK(read_type(members[k], OCW_MSG_MSG_DELETED, &hdr, &p) == 0);
        ocw_msg_deleted md; CHECK(ocw_decode_msg_deleted(&p, &md) == OCW_OK && md.message_id == reply[1]);
        CHECK(read_frame_raw(members[k], &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_THREAD_META);
        ocw_thread_meta tm; memset(&tm, 0, sizeof tm);
        CHECK(ocw_decode_thread_meta(&p, &tm) == OCW_OK);
        CHECK(tm.message_id == root && tm.reply_count == 2 && tm.n_repliers == 1 && tm.repliers[0] == ub);
    }

    /* A top-level message's delete is no thread's: no THREAD_META follows. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s2 = {0}; s2.channel_id = cid; memset(s2.idem, 0x94, OCW_IDEM_SIZE);
    s2.body = ocw_slice_str("on its own");
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s2) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_SEND_ACK, &hdr, &p) == 0);
    CHECK(ocw_decode_send_ack(&p, &ack) == OCW_OK);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_delete del2 = { cid, ack.message_id };
    CHECK(ocw_encode_delete(&w, OCW_PROTOCOL_VERSION, &del2) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    for (int k = 0; k < 3; k++) {
        CHECK(read_type(members[k], OCW_MSG_MSG_DELETED, &hdr, &p) == 0);
        CHECK(metas_before_fence(members[k]) == 0);
    }

    /* The member of another channel was sent none of it. */
    CHECK(metas_before_fence(&r) == 0);

    client_close(&a);
    client_close(&b);
    client_close(&cc);
    client_close(&r);
}

/* Actions over the wire (REQ-058, ARCH-115): a send, an edit that makes and
 * unmakes one, a reply, a thread's replay and a backfill, each with the ACTION
 * where the client expects it. */
static void test_action_vertical(void) {
    daemon_t own;
    CHECK(own_fresh(&own, "itest_action.db") == 0);
    client a, b;
    CHECK(seam_open(&a) == 0);
    CHECK(seam_open(&b) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    uint8_t buf[256]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;

    /* alice: "/me waves". bob gets the BROADCAST and, next, its ACTION. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s = {0}; s.channel_id = 1; memset(s.idem, 0x81, OCW_IDEM_SIZE);
    s.body = ocw_slice_str("/me waves");
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_BROADCAST, &hdr, &p) == 0);
    ocw_broadcast bc; CHECK(ocw_decode_broadcast(&p, &bc) == OCW_OK);
    uint64_t act = bc.message_id;
    CHECK(next_is_action(&b, act, 4, 5));
    CHECK(read_type(&a, OCW_MSG_BROADCAST, &hdr, &p) == 0);   /* the author too */
    CHECK(next_is_action(&a, act, 4, 5));

    /* An ordinary message is answered too: "not an action". */
    ocw_wbuf_init(&w, buf, sizeof buf);
    memset(s.idem, 0x82, OCW_IDEM_SIZE); s.body = ocw_slice_str("hello");
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_BROADCAST, &hdr, &p) == 0);
    CHECK(ocw_decode_broadcast(&p, &bc) == OCW_OK);
    uint64_t plain = bc.message_id;
    CHECK(next_is_action(&b, plain, 0, 0));
    CHECK(read_type(&a, OCW_MSG_BROADCAST, &hdr, &p) == 0 && next_is_action(&a, plain, 0, 0));

    /* An edit makes one, and another unmakes it. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_edit e = { 1, plain, ocw_slice_str("/me hi") };
    CHECK(ocw_encode_edit(&w, OCW_PROTOCOL_VERSION, &e) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_MSG_EDITED, &hdr, &p) == 0 && next_is_action(&b, plain, 4, 2));
    CHECK(read_type(&a, OCW_MSG_MSG_EDITED, &hdr, &p) == 0 && next_is_action(&a, plain, 4, 2));
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_edit e2 = { 1, plain, ocw_slice_str("hi") };
    CHECK(ocw_encode_edit(&w, OCW_PROTOCOL_VERSION, &e2) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_MSG_EDITED, &hdr, &p) == 0 && next_is_action(&b, plain, 0, 0));
    CHECK(read_type(&a, OCW_MSG_MSG_EDITED, &hdr, &p) == 0 && next_is_action(&a, plain, 0, 0));

    /* bob replies with one: the THREAD_REPLY, then its ACTION. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send_reply sr = {0}; sr.channel_id = 1; memset(sr.idem, 0x83, OCW_IDEM_SIZE);
    sr.parent_id = act; sr.body = ocw_slice_str("/me nods");
    CHECK(ocw_encode_send_reply(&w, OCW_PROTOCOL_VERSION, &sr) == OCW_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_THREAD_REPLY, &hdr, &p) == 0);
    ocw_thread_reply tr; CHECK(ocw_decode_thread_reply(&p, &tr) == OCW_OK);
    uint64_t rep = tr.message_id;
    CHECK(next_is_action(&a, rep, 4, 4));
    CHECK(read_type(&b, OCW_MSG_THREAD_REPLY, &hdr, &p) == 0 && next_is_action(&b, rep, 4, 4));

    /* alice opens the thread: the reply, its action, then the terminator. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_list_thread lt = { 1, act };
    CHECK(ocw_encode_list_thread(&w, OCW_PROTOCOL_VERSION, &lt) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_THREAD_REPLY, &hdr, &p) == 0);
    CHECK(next_is_action(&a, rep, 4, 4));
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_THREAD);

    /* A reconnect's backfill replays the action -- and only real ones. */
    client c;
    CHECK(seam_open(&c) == 0);
    CHECK(do_handshake(&c) == 0);
    uint64_t uc = 0;
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_cursor cur = { 1, 0 };
    ocw_backfill_request req = { 1, &cur };
    CHECK(ocw_encode_backfill_request(&w, OCW_PROTOCOL_VERSION, &req) == OCW_OK);
    CHECK(send_frame(&c, buf, w.len) == 0);
    int saw = 0, empty = 0;
    for (int i = 0; i < 3000; i++) {
        CHECK(read_frame_raw(&c, &hdr, &p) == 0);
        if (hdr.msg_type == OCW_MSG_ACTION) {
            ocw_action ac; CHECK(ocw_decode_action(&p, &ac) == OCW_OK);
            if (ac.message_id == act) saw = ac.text_start == 4 && ac.text_len == 5;
            if (ac.text_len == 0) empty++;
        } else if (hdr.msg_type == OCW_MSG_BACKFILL_DONE) break;
    }
    CHECK(saw == 1);
    CHECK(empty == 0);

    client_close(&a);
    client_close(&b);
    client_close(&c);
    own_end(&own);
}

/* The next frame on the wire, raw, must be the POLL for `mid` (REQ-225),
 * decoded into `out`. */
static int next_is_poll(client *c, uint64_t mid, ocw_poll_msg *out) {
    ocw_header hdr; ocw_rbuf p;
    if (read_frame_raw(c, &hdr, &p) != 0 || hdr.msg_type != OCW_MSG_POLL) return 0;
    if (ocw_decode_poll(&p, out) != OCW_OK) return 0;
    return out->message_id == mid;
}

/* Send a VOTE from `c`. */
static int send_vote(client *c, uint64_t mid, const uint8_t *picks, uint8_t n) {
    uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_vote v; memset(&v, 0, sizeof v);
    v.channel_id = 1; v.message_id = mid; v.count = n;
    memcpy(v.picks, picks, n);
    if (ocw_encode_vote(&w, OCW_PROTOCOL_VERSION, &v) != OCW_OK) return -1;
    return send_frame(c, buf, w.len);
}

/* Polls over the wire (REQ-225, ARCH-119): posted as a message whose
 * BROADCAST and ACTION are followed by its POLL; a vote's tally reaching the
 * conversation without anyone's choice and the voter with theirs; who voted,
 * refused for an anonymous poll by the daemon itself; a bad vote refused; and
 * a reconnect's backfill carrying each poll with the asker's selection. */
static void test_poll_vertical(void) {
    daemon_t own;
    CHECK(own_fresh(&own, "itest_poll.db") == 0);
    client a, b;
    CHECK(seam_open(&a) == 0);
    CHECK(seam_open(&b) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(g_auth_polls == 1);   /* offered, so a client may offer "Create a poll" */
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    uint8_t buf[512]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;

    /* alice posts "Lunch?": she is acked, and bob gets the BROADCAST, its
     * ACTION, then the POLL, every option at nothing. */
    ocw_post_poll pp; memset(&pp, 0, sizeof pp);
    pp.channel_id = 1; memset(pp.idem, 0x91, OCW_IDEM_SIZE);
    pp.question = ocw_slice_str("Lunch?"); pp.n_options = 3;
    pp.options[0] = ocw_slice_str("Tacos"); pp.options[1] = ocw_slice_str("Soup"); pp.options[2] = ocw_slice_str("Salad");
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_post_poll(&w, OCW_PROTOCOL_VERSION, &pp) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_SEND_ACK, &hdr, &p) == 0);
    CHECK(read_type(&b, OCW_MSG_BROADCAST, &hdr, &p) == 0);
    ocw_broadcast bc; CHECK(ocw_decode_broadcast(&p, &bc) == OCW_OK);
    uint64_t lunch = bc.message_id;
    CHECK(bc.body.len == 6 && memcmp(bc.body.ptr, "Lunch?", 6) == 0);
    CHECK(next_is_action(&b, lunch, 0, 0));
    ocw_poll_msg pm;
    CHECK(next_is_poll(&b, lunch, &pm));
    CHECK(pm.n_options == 3 && pm.voters == 0 && !(pm.flags & OCW_POLL_HAS_MINE));
    CHECK(pm.options[2].label.len == 5 && memcmp(pm.options[2].label.ptr, "Salad", 5) == 0);
    CHECK(read_type(&a, OCW_MSG_BROADCAST, &hdr, &p) == 0 && next_is_action(&a, lunch, 0, 0));
    CHECK(next_is_poll(&a, lunch, &pm));

    /* bob votes Soup: alice sees the count and not his choice; bob gets one
     * POLL, with his choice in it. */
    uint8_t soup[1] = { 1 };
    CHECK(send_vote(&b, lunch, soup, 1) == 0);
    CHECK(read_type(&a, OCW_MSG_POLL, &hdr, &p) == 0 && ocw_decode_poll(&p, &pm) == OCW_OK);
    CHECK(pm.message_id == lunch && pm.options[1].count == 1 && pm.voters == 1);
    CHECK(!(pm.flags & OCW_POLL_HAS_MINE) && pm.mine == 0);
    CHECK(read_type(&b, OCW_MSG_POLL, &hdr, &p) == 0 && ocw_decode_poll(&p, &pm) == OCW_OK);
    CHECK(pm.message_id == lunch && (pm.flags & OCW_POLL_HAS_MINE) && pm.mine == 0x2);

    /* Two picks on a single-choice poll: refused, to bob alone. */
    uint8_t both[2] = { 0, 1 };
    CHECK(send_vote(&b, lunch, both, 2) == 0);
    CHECK(read_type(&b, OCW_MSG_ERROR, &hdr, &p) == 0);
    ocw_error er; CHECK(ocw_decode_error(&p, &er) == OCW_OK && er.code == OCW_ERR_INVALID_POLL);

    /* Who voted: bob, for Soup. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_list_poll_voters lv = { 1, lunch };
    CHECK(ocw_encode_list_poll_voters(&w, OCW_PROTOCOL_VERSION, &lv) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_POLL_VOTERS, &hdr, &p) == 0);
    ocw_poll_voter vs[4]; uint16_t nv = 0; uint64_t vmid = 0;
    CHECK(ocw_decode_poll_voters(&p, vs, 4, &nv, &vmid) == OCW_OK);
    CHECK(vmid == lunch && nv == 1 && vs[0].option == 1 && vs[0].user_id == ub);

    /* An anonymous poll: the daemon will not say who. */
    memset(pp.idem, 0x92, OCW_IDEM_SIZE); pp.question = ocw_slice_str("Honestly?");
    pp.flags = OCW_POLL_ANONYMOUS;
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_post_poll(&w, OCW_PROTOCOL_VERSION, &pp) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_SEND_ACK, &hdr, &p) == 0);
    ocw_send_ack ack; CHECK(ocw_decode_send_ack(&p, &ack) == OCW_OK);
    uint64_t anon = ack.message_id;
    CHECK(read_type(&a, OCW_MSG_POLL, &hdr, &p) == 0 && ocw_decode_poll(&p, &pm) == OCW_OK);
    CHECK(pm.message_id == anon && (pm.flags & OCW_POLL_ANONYMOUS));
    CHECK(read_type(&b, OCW_MSG_POLL, &hdr, &p) == 0);
    ocw_wbuf_init(&w, buf, sizeof buf);
    lv.message_id = anon;
    CHECK(ocw_encode_list_poll_voters(&w, OCW_PROTOCOL_VERSION, &lv) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_ERROR, &hdr, &p) == 0);
    CHECK(ocw_decode_error(&p, &er) == OCW_OK && er.code == OCW_ERR_FORBIDDEN);

    /* alice changes the anonymous poll, nobody having voted: bob is told; bob
     * cannot change it, not being its author. */
    ocw_edit_poll epl; memset(&epl, 0, sizeof epl);
    epl.channel_id = 1; epl.message_id = anon; epl.flags = OCW_POLL_ANONYMOUS; epl.n_options = 2;
    epl.options[0] = ocw_slice_str("Yes"); epl.options[1] = ocw_slice_str("No");
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_edit_poll(&w, OCW_PROTOCOL_VERSION, &epl) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_POLL, &hdr, &p) == 0 && ocw_decode_poll(&p, &pm) == OCW_OK);
    CHECK(pm.message_id == anon && pm.n_options == 2 && pm.options[1].label.len == 2);
    CHECK(read_type(&a, OCW_MSG_POLL, &hdr, &p) == 0);
    CHECK(send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_ERROR, &hdr, &p) == 0);
    CHECK(ocw_decode_error(&p, &er) == OCW_OK && er.code == OCW_ERR_FORBIDDEN);

    /* bob again, on a second connection: the backfill carries the poll with
     * his own choice in it. */
    client b2;
    CHECK(seam_open(&b2) == 0);
    CHECK(do_handshake(&b2) == 0);
    uint64_t ub2 = 0;
    CHECK(do_auth(&b2, "bob", "pw-bob", &ub2) == 0 && ub2 == ub);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_cursor cur = { 1, 0 };
    ocw_backfill_request req = { 1, &cur };
    CHECK(ocw_encode_backfill_request(&w, OCW_PROTOCOL_VERSION, &req) == OCW_OK);
    CHECK(send_frame(&b2, buf, w.len) == 0);
    int saw = 0;
    for (int i = 0; i < 3000; i++) {
        CHECK(read_frame_raw(&b2, &hdr, &p) == 0);
        if (hdr.msg_type == OCW_MSG_POLL) {
            CHECK(ocw_decode_poll(&p, &pm) == OCW_OK);
            if (pm.message_id == lunch)
                saw = (pm.flags & OCW_POLL_HAS_MINE) && pm.mine == 0x2 && pm.options[1].count == 1;
        } else if (hdr.msg_type == OCW_MSG_BACKFILL_DONE) break;
    }
    CHECK(saw == 1);

    client_close(&a);
    client_close(&b);
    client_close(&b2);
    own_end(&own);
}

/* Whether wire string `s` is `t`. */
static int todo_is(ocw_slice s, const char *t) {
    return s.len == strlen(t) && (s.len == 0 || memcmp(s.ptr, t, s.len) == 0);
}

/* A TODO frame from `c`, skipping others, decoded into *out (static: a frame
 * holds up to OCW_TODO_CHUNK tasks). 0 when the next TODO is `mid`'s. */
static int read_todo(client *c, uint64_t mid, ocw_todo_msg *out) {
    ocw_header hdr; ocw_rbuf p;
    if (read_type(c, OCW_MSG_TODO, &hdr, &p) != 0 || ocw_decode_todo(&p, out) != OCW_OK) return -1;
    return out->message_id == mid ? 0 : -1;
}

/* Send a to-do change from `c`: TODO_ADD (name, desc), TODO_MARK (task, done)
 * or TODO_RENAME (name). */
static int send_todo(client *c, uint16_t type, uint64_t mid, const char *name, const char *desc,
                     uint16_t task, uint8_t done) {
    uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_result r;
    if (type == OCW_MSG_TODO_ADD) {
        ocw_todo_add m = { 1, mid, ocw_slice_str(name), ocw_slice_str(desc ? desc : "") };
        r = ocw_encode_todo_add(&w, OCW_PROTOCOL_VERSION, &m);
    } else if (type == OCW_MSG_TODO_MARK) {
        ocw_todo_mark m = { 1, mid, task, done };
        r = ocw_encode_todo_mark(&w, OCW_PROTOCOL_VERSION, &m);
    } else {
        ocw_todo_rename m = { 1, mid, ocw_slice_str(name) };
        r = ocw_encode_todo_rename(&w, OCW_PROTOCOL_VERSION, &m);
    }
    return r == OCW_OK ? send_frame(c, buf, w.len) : -1;
}

/* To-do lists over the wire: a "/todo" message reaches every reader with its
 * list after its ACTION; each change reaches them all live; a refusal goes to
 * its sender alone; an edit is refused; and a backfill carries the list as it
 * stands. */
static void test_todo_vertical(void) {
    daemon_t own;
    CHECK(own_fresh(&own, "itest_todo.db") == 0);
    client a, b;
    CHECK(seam_open(&a) == 0);
    CHECK(seam_open(&b) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    uint8_t buf[512]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;
    static ocw_todo_msg tm;

    /* alice sends a "/todo" body: bob gets the BROADCAST as written, its
     * ACTION, then the TODO, nothing done. */
    const char *body = "/todo Launch\n- Write the notes: for the release\n- Tag it";
    ocw_send s; memset(&s, 0, sizeof s);
    s.channel_id = 1; memset(s.idem, 0x9A, OCW_IDEM_SIZE);
    s.body = ocw_slice_str(body);
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_SEND_ACK, &hdr, &p) == 0);
    CHECK(read_type(&b, OCW_MSG_BROADCAST, &hdr, &p) == 0);
    ocw_broadcast bc; CHECK(ocw_decode_broadcast(&p, &bc) == OCW_OK);
    uint64_t list = bc.message_id;
    CHECK(bc.body.len == strlen(body) && memcmp(bc.body.ptr, body, bc.body.len) == 0);
    CHECK(next_is_action(&b, list, 0, 0));
    CHECK(read_todo(&b, list, &tm) == 0);
    CHECK(tm.author_id == ua && tm.total == 2 && tm.first == 0 && tm.n == 2 && todo_is(tm.title, "Launch"));
    CHECK(todo_is(tm.tasks[0].name, "Write the notes") && todo_is(tm.tasks[0].description, "for the release"));
    CHECK(todo_is(tm.tasks[1].name, "Tag it") && !tm.tasks[1].done);
    CHECK(read_todo(&a, list, &tm) == 0);

    /* bob marks Tag it done: both get the list, saying bob did. */
    CHECK(send_todo(&b, OCW_MSG_TODO_MARK, list, NULL, NULL, 1, 1) == 0);
    CHECK(read_todo(&a, list, &tm) == 0 && tm.tasks[1].done && tm.tasks[1].done_by == ub && tm.tasks[1].done_at_ms);
    CHECK(read_todo(&b, list, &tm) == 0 && tm.tasks[1].done_by == ub);

    /* alice marks it done too, as if at once: nothing changes, bob still
     * marked it, and both are told so. */
    CHECK(send_todo(&a, OCW_MSG_TODO_MARK, list, NULL, NULL, 1, 1) == 0);
    CHECK(read_todo(&b, list, &tm) == 0 && tm.tasks[1].done && tm.tasks[1].done_by == ub);
    CHECK(read_todo(&a, list, &tm) == 0);

    /* bob adds a task: at the end, for both. A name the list has: refused,
     * to bob alone, the message id the context. */
    CHECK(send_todo(&b, OCW_MSG_TODO_ADD, list, "Book the room", "the big one", 0, 0) == 0);
    CHECK(read_todo(&a, list, &tm) == 0 && tm.total == 3 && todo_is(tm.tasks[2].name, "Book the room"));
    CHECK(read_todo(&b, list, &tm) == 0 && tm.total == 3);
    CHECK(send_todo(&b, OCW_MSG_TODO_ADD, list, "Tag it", "", 0, 0) == 0);
    CHECK(read_type(&b, OCW_MSG_ERROR, &hdr, &p) == 0);
    ocw_error er; CHECK(ocw_decode_error(&p, &er) == OCW_OK && er.code == OCW_ERR_TODO_DUPLICATE);
    CHECK(er.context.len == 8);

    /* Only alice renames it. */
    CHECK(send_todo(&b, OCW_MSG_TODO_RENAME, list, "Mine now", NULL, 0, 0) == 0);
    CHECK(read_type(&b, OCW_MSG_ERROR, &hdr, &p) == 0);
    CHECK(ocw_decode_error(&p, &er) == OCW_OK && er.code == OCW_ERR_FORBIDDEN);
    CHECK(send_todo(&a, OCW_MSG_TODO_RENAME, list, "Launch day", NULL, 0, 0) == 0);
    CHECK(read_todo(&b, list, &tm) == 0 && todo_is(tm.title, "Launch day") && tm.total == 3);
    CHECK(read_todo(&a, list, &tm) == 0);

    /* Not edited. */
    ocw_edit ed; memset(&ed, 0, sizeof ed);
    ed.channel_id = 1; ed.message_id = list; ed.body = ocw_slice_str("/todo Something else");
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_edit(&w, OCW_PROTOCOL_VERSION, &ed) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_ERROR, &hdr, &p) == 0);
    CHECK(ocw_decode_error(&p, &er) == OCW_OK && er.code == OCW_ERR_TODO_NO_EDIT);

    /* bob again, on a second connection: the backfill carries the list as it
     * stands -- renamed, three tasks, Tag it done by bob. */
    client b2;
    CHECK(seam_open(&b2) == 0);
    CHECK(do_handshake(&b2) == 0);
    uint64_t ub2 = 0;
    CHECK(do_auth(&b2, "bob", "pw-bob", &ub2) == 0 && ub2 == ub);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_cursor cur = { 1, 0 };
    ocw_backfill_request req = { 1, &cur };
    CHECK(ocw_encode_backfill_request(&w, OCW_PROTOCOL_VERSION, &req) == OCW_OK);
    CHECK(send_frame(&b2, buf, w.len) == 0);
    int saw = 0;
    for (int i = 0; i < 3000; i++) {
        CHECK(read_frame_raw(&b2, &hdr, &p) == 0);
        if (hdr.msg_type == OCW_MSG_TODO) {
            CHECK(ocw_decode_todo(&p, &tm) == OCW_OK);
            if (tm.message_id == list)
                saw = todo_is(tm.title, "Launch day") && tm.total == 3 && tm.n == 3
                      && tm.tasks[1].done && tm.tasks[1].done_by == ub && !tm.tasks[0].done;
        } else if (hdr.msg_type == OCW_MSG_BACKFILL_DONE) break;
    }
    CHECK(saw == 1);

    client_close(&a);
    client_close(&b);
    client_close(&b2);
    own_end(&own);
}

/* Presence + typing over the wire (REQ-120/121): a connecting user is announced
 * online (and gets a snapshot of who's online), an away change propagates, a
 * typing signal reaches other channel members, and a disconnect announces
 * offline. */
/* Drafts across two connections of the SAME user (REQ-223, ARCH-101). This is
 * the half no unit test can reach: the fan-out rule is "every connection of this
 * user EXCEPT the one that wrote it", and getting that backwards is invisible
 * until two devices are actually attached. */
static void test_drafts_vertical(void) {
    client a, b;
    uint64_t ua = 0, ub = 0;
    CHECK(seam_open(&a) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    /* alice's SECOND device, not a second person. */
    CHECK(seam_open(&b) == 0);
    CHECK(do_handshake(&b) == 0);
    CHECK(do_auth(&b, "alice", "pw-alice", &ub) == 0);
    CHECK(ua == ub);

    ocw_header hdr; ocw_rbuf p; uint8_t buf[512]; ocw_wbuf w;

    /* Device A writes a draft; device B is told, and A is NOT — echoing it back
     * to the writer is how a client overwrites the composer being typed in. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_draft sd = { 1, 0, ocw_slice_str(""), ocw_slice_str("half a thought"), 0, ocw_slice_str("") };
    CHECK(ocw_encode_set_draft(&w, OCW_PROTOCOL_VERSION, &sd) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);

    CHECK(read_frame_raw(&b, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_DRAFT);
    ocw_draft d;
    CHECK(ocw_decode_draft(&p, &d) == OCW_OK);
    CHECK(d.channel_id == 1 && d.thread_root == 0 && d.updated_ms != 0);
    CHECK(d.body.len == 14 && memcmp(d.body.ptr, "half a thought", 14) == 0);   /* contract: the test's own input, echoed */

    /* B lists and sees it, which is also what a cold start does. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_list_drafts(&w, OCW_PROTOCOL_VERSION) == OCW_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    CHECK(read_frame_raw(&b, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_DRAFT);
    CHECK(ocw_decode_draft(&p, &d) == OCW_OK && d.channel_id == 1);
    CHECK(read_frame_raw(&b, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_DRAFTS);
    ocw_drafts dl; CHECK(ocw_decode_drafts(&p, &dl) == OCW_OK && dl.count == 1);

    /* Deleting arrives as the same frame with an empty body. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_draft del = { 1, 0, ocw_slice_str(""), ocw_slice_str(""), 0, ocw_slice_str("") };
    CHECK(ocw_encode_set_draft(&w, OCW_PROTOCOL_VERSION, &del) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame_raw(&b, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_DRAFT);
    CHECK(ocw_decode_draft(&p, &d) == OCW_OK && d.body.len == 0);

    /* And SENDING clears it server-side: write one, send a message, and the
     * list comes back empty without anyone asking it to. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_draft again = { 1, 0, ocw_slice_str(""), ocw_slice_str("about to send"), 0, ocw_slice_str("") };
    CHECK(ocw_encode_set_draft(&w, OCW_PROTOCOL_VERSION, &again) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame_raw(&b, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_DRAFT);

    {
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_send sm = {0};
        sm.channel_id = 1;
        memset(sm.idem, 0x5A, OCW_IDEM_SIZE);   /* used by no other send here: a repeat is a replay, acknowledged and not sent */
        sm.body = ocw_slice_str("about to send");
        CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &sm) == OCW_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
    }
    /* And the WRITER is never told about its own drafts. Asserted here rather
     * than asserted in a comment: A has written two drafts and just sent a
     * message, so if the fan-out included the originator there would be a DRAFT
     * frame waiting in front of A's SEND_ACK. Drain until the ack and require
     * that nothing on the way is one. */
    for (int i = 0; i < 8; i++) {
        CHECK(read_frame_raw(&a, &hdr, &p) == 0);
        CHECK(hdr.msg_type != OCW_MSG_DRAFT);
        if (hdr.msg_type == OCW_MSG_SEND_ACK) break;
    }
    /* Drain until the list answers; the send also broadcasts to both devices. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_list_drafts(&w, OCW_PROTOCOL_VERSION) == OCW_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    for (int i = 0; i < 8; i++) {
        CHECK(read_frame_raw(&b, &hdr, &p) == 0);
        if (hdr.msg_type == OCW_MSG_DRAFTS) {
            CHECK(ocw_decode_drafts(&p, &dl) == OCW_OK && dl.count == 0);
            break;
        }
        CHECK(hdr.msg_type != OCW_MSG_DRAFT);   /* a cleared draft must not be listed */
    }

    client_close(&a);
    client_close(&b);
}

static void test_presence_typing(void) {
    client a;
    CHECK(seam_open(&a) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);   /* first user: no presence yet */

    client b;
    CHECK(seam_open(&b) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ub = 0;
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);

    ocw_header hdr; ocw_rbuf p; uint8_t buf[128]; ocw_wbuf w;

    /* bob connecting -> alice sees bob online; bob gets a snapshot incl. alice. */
    CHECK(read_frame_raw(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_PRESENCE_UPDATE);
    ocw_presence_update pu; CHECK(ocw_decode_presence_update(&p, &pu) == OCW_OK);
    CHECK(pu.user_id == ub && pu.status == OCW_PRESENCE_ONLINE);
    CHECK(read_frame_raw(&b, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_PRESENCE_UPDATE);
    CHECK(ocw_decode_presence_update(&p, &pu) == OCW_OK && pu.user_id == ua && pu.status == OCW_PRESENCE_ONLINE);

    /* alice goes away -> bob sees it. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_presence sp = { OCW_PRESENCE_AWAY };
    CHECK(ocw_encode_set_presence(&w, OCW_PROTOCOL_VERSION, &sp) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame_raw(&b, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_PRESENCE_UPDATE);
    CHECK(ocw_decode_presence_update(&p, &pu) == OCW_OK && pu.user_id == ua && pu.status == OCW_PRESENCE_AWAY);

    /* bob types in the shared channel -> alice (a member) gets TYPING_UPDATE. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_typing ty = { 1, 0 };
    CHECK(ocw_encode_typing(&w, OCW_PROTOCOL_VERSION, &ty) == OCW_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    CHECK(read_frame_raw(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_TYPING_UPDATE);
    ocw_typing_update tu; CHECK(ocw_decode_typing_update(&p, &tu) == OCW_OK);
    CHECK(tu.channel_id == 1 && tu.user_id == ub && tu.thread_root == 0);   /* the main scroll */

    /* ...and in a thread: the root comes through as sent (REQ-121). The rate
     * limit allows this second one well inside its window. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_typing tth = { 1, 777 };
    CHECK(ocw_encode_typing(&w, OCW_PROTOCOL_VERSION, &tth) == OCW_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    CHECK(read_frame_raw(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_TYPING_UPDATE);
    CHECK(ocw_decode_typing_update(&p, &tu) == OCW_OK);
    CHECK(tu.channel_id == 1 && tu.user_id == ub && tu.thread_root == 777);

    /* alice disconnects -> bob sees her offline. */
    client_close(&a);
    CHECK(read_frame_raw(&b, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_PRESENCE_UPDATE);
    CHECK(ocw_decode_presence_update(&p, &pu) == OCW_OK && pu.user_id == ua && pu.status == OCW_PRESENCE_OFFLINE);

    client_close(&b);
}

/* Do-not-disturb is visible to OTHER PEOPLE, and both halves of it are
 * (REQ-122/136/278). The badge exists for the sender — someone deciding whether
 * to write — so a colleague inside their configured quiet hours reading as
 * ordinarily interruptible is the one case it was built for.
 *
 * Driven end to end through a real netloop because that is where the defect
 * lived: the rule itself (oct_notify_quiet) was always right and always unit
 * tested, and the presence path simply never asked it. */
static void wait_presence_dnd(client *c, uint64_t of_user, int want) {
    ocw_header hdr; ocw_rbuf p;
    /* The schedule half is announced by the loop's turn, not by the frame that
     * changed it: the turn's sweeps run, then this reads to the answer, past
     * presence frames for other users and other transitions. Nothing more
     * written to the connection ends the reading. */
    tick();
    int got = 0;
    for (;;) {
        if (read_frame_raw(c, &hdr, &p) != 0) break;      /* closed */
        if (hdr.msg_type != OCW_MSG_PRESENCE_UPDATE) continue;
        ocw_presence_update pu;
        CHECK(ocw_decode_presence_update(&p, &pu) == OCW_OK);
        if (pu.user_id != of_user) continue;
        if (pu.dnd == (want ? 1 : 0)) { got = 1; break; }
    }
    CHECK(got);   /* no PRESENCE_UPDATE carrying the expected dnd bit */
}

static void set_schedule(client *c, uint8_t mode, int16_t tz,
                         uint16_t start, uint16_t end) {
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_schedule sc = { mode, tz, start, end, 0, NULL };
    CHECK(ocw_encode_set_schedule(&w, OCW_PROTOCOL_VERSION, &sc) == OCW_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
}

static void set_tz(client *c, int16_t off) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_tz_offset tz = { off };
    CHECK(ocw_encode_set_tz_offset(&w, OCW_PROTOCOL_VERSION, &tz) == OCW_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
}

/* An offset that puts this user's local clock at `want_local` right now, inside
 * the range SET_TZ_OFFSET accepts. Computed rather than hardcoded because the
 * assertions below are about a real wall clock: a fixed "quiet after 18:00"
 * window would pass or fail depending on the hour the suite happened to run. */
static int16_t offset_for_local(int want_local) {
    int utc_min = (int)(((long long)ocs_clock_wall_s() / 60) % 1440);
    int off = want_local - utc_min;
    if (off < -720) off += 1440;        /* UTC-12 is the westmost real offset */
    return (int16_t)off;
}

static void set_snooze(client *c, uint32_t minutes) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_snooze sn = { minutes };
    CHECK(ocw_encode_set_snooze(&w, OCW_PROTOCOL_VERSION, &sn) == OCW_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
}

/* Read receipts (REQ-090): a member who stops sharing has their read
 * position kept from the others and still sees theirs; turning it back on
 * shows only what is read from then. The next READ_CURSOR about `of_user`
 * (1), or 0 if the connection ends first. */
static int await_cursor(client *c, uint64_t of_user, uint64_t *mid) {
    int got = 0;
    ocw_header hdr; ocw_rbuf p;
    while (!got) {
        if (read_frame_raw(c, &hdr, &p) != 0) break;
        if (hdr.msg_type != OCW_MSG_READ_CURSOR) continue;
        ocw_read_cursor rc;
        if (ocw_decode_read_cursor(&p, &rc) == OCW_OK && rc.user_id == of_user) { got = 1; if (mid) *mid = rc.message_id; }
    }
    return got;
}
static uint64_t rr_send(client *c, uint8_t tag, const char *body) {
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s = {0}; s.channel_id = 1; memset(s.idem, tag, OCW_IDEM_SIZE);
    s.body = ocw_slice_str(body);
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
    ocw_header hdr; ocw_rbuf p;
    CHECK(read_type(c, OCW_MSG_SEND_ACK, &hdr, &p) == 0);
    ocw_send_ack ack; CHECK(ocw_decode_send_ack(&p, &ack) == OCW_OK);
    return ack.message_id;
}
static void rr_ack(client *c, uint64_t mid) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_client_ack ca = { 1, mid };
    CHECK(ocw_encode_client_ack(&w, OCW_PROTOCOL_VERSION, &ca) == OCW_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
}
static void rr_share(client *c, uint8_t share) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_read_receipts rr = { share };
    CHECK(ocw_encode_read_receipts(&w, OCW_PROTOCOL_VERSION, &rr) == OCW_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
    ocw_header hdr; ocw_rbuf p;
    CHECK(read_type(c, OCW_MSG_READ_RECEIPTS, &hdr, &p) == 0);
    CHECK(ocw_decode_read_receipts(&p, &rr) == OCW_OK && rr.share == (share == OCW_RECEIPTS_ASK ? 1 : share));
}
static void test_read_receipts(void) {
    client a, b;
    CHECK(seam_open(&a) == 0);
    CHECK(seam_open(&b) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    rr_share(&b, OCW_RECEIPTS_ASK);                         /* shared, by default */

    /* Shared: bob's read reaches alice. */
    uint64_t m1 = rr_send(&a, 0x71, "one");
    rr_ack(&b, m1);
    uint64_t seen = 0;
    CHECK(await_cursor(&a, ub, &seen) && seen == m1);

    /* bob stops sharing: his next read does not reach alice... */
    rr_share(&b, 0);
    uint64_t m2 = rr_send(&a, 0x72, "two");
    rr_ack(&b, m2);
    /* ...and he still sees hers. */
    rr_ack(&a, m2);
    CHECK(await_cursor(&b, ua, &seen) && seen == m2);

    /* bob shares again: alice's next read is not answered with his read from
     * before he did, and his next one reaches her. */
    ocs_clock_advance(1);   /* later than the read he made unshared */
    rr_share(&b, 1);
    uint64_t m3 = rr_send(&a, 0x73, "three");
    rr_ack(&a, m3);
    ocs_clock_advance(1);   /* a read counts once recorded after sharing began, to the millisecond */
    rr_ack(&b, m3);
    /* The first of bob's reads alice is told of since m1 is m3: neither the one
     * he made unshared nor the old one answering hers came before it. */
    CHECK(await_cursor(&a, ub, &seen) && seen == m3);

    client_close(&a);
    client_close(&b);
}

/* Asks for the channel list, then reads up to and including `fence_type`,
 * the reply to a request sent after it: the READ_CURSORs that came between, in
 * `ch`/`mid` (up to 8), and their count; -1 when the list never came. */
static int list_cursors(client *c, uint64_t of_user, uint64_t ch[8], uint64_t mid[8]) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_list_channels(&w, OCW_PROTOCOL_VERSION) == OCW_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
    ocw_header hdr; ocw_rbuf p;
    if (read_type(c, OCW_MSG_CHANNEL_LIST, &hdr, &p) != 0) return -1;
    /* The fence: a send, whose SEND_ACK the daemon writes after everything the
     * list brought. */
    ocw_send s = {0}; s.channel_id = 1; memset(s.idem, 0x5c, OCW_IDEM_SIZE);
    static uint8_t tag;
    s.idem[0] = ++tag;
    s.body = ocw_slice_str("fence");
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
    int n = 0;
    while (read_frame_raw(c, &hdr, &p) == 0) {
        if (hdr.msg_type == OCW_MSG_SEND_ACK) return n;
        if (hdr.msg_type != OCW_MSG_READ_CURSOR) continue;
        ocw_read_cursor rc;
        if (ocw_decode_read_cursor(&p, &rc) != OCW_OK || rc.user_id != of_user) continue;
        if (n < 8) { ch[n] = rc.channel_id; mid[n] = rc.message_id; }
        n++;
    }
    return -1;
}

/* A client keeps no history between runs (ARCH-88), so it learns where the
 * person left off from the server at sign-in (ARCH-45, REQ-201): after the
 * first channel list on a connection, its own read position in each
 * conversation that has one; never again on that connection. */
static void test_read_cursor_at_signin(void) {
    client a, b, a2;
    CHECK(seam_open(&a) == 0 && seam_open(&b) == 0);
    CHECK(do_handshake(&a) == 0 && do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    rr_share(&b, OCW_RECEIPTS_ASK);
    /* alice reads #general to m1; bob being told so is the sign it is kept. */
    uint64_t m1 = rr_send(&b, 0x81, "read this");
    rr_ack(&a, m1);
    uint64_t seen = 0;
    CHECK(await_cursor(&b, ua, &seen) && seen == m1);
    (void)rr_send(&b, 0x82, "and then this");
    /* She signs in again: the list, then her position in #general alone --
     * no other conversation of hers has one. */
    CHECK(seam_open(&a2) == 0 && do_handshake(&a2) == 0);
    uint64_t ua2 = 0;
    CHECK(do_auth(&a2, "alice", "pw-alice", &ua2) == 0 && ua2 == ua);
    uint64_t ch[8] = {0}, mid[8] = {0};
    int n = list_cursors(&a2, ua, ch, mid);
    CHECK(n == 1 && ch[0] == 1 && mid[0] == m1);
    /* A later list on the same connection brings none. */
    n = list_cursors(&a2, ua, ch, mid);
    CHECK(n == 0);
    client_close(&a);
    client_close(&b);
    client_close(&a2);
}

static void test_presence_dnd(void) {
    client a, b;
    CHECK(seam_open(&a) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);

    CHECK(seam_open(&b) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ub = 0;
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    (void)ub;

    /* Quiet ALWAYS: the window is the hours notifications are ALLOWED, and an
     * empty one allows nothing. Independent of the wall clock, which is what
     * makes this the assertion the issue is actually about — before the fix the
     * schedule reached the presence path through nothing at all. */
    set_schedule(&a, OCW_DND_EVERY_DAY, 0, 0, 0);
    wait_presence_dnd(&b, ua, 1);

    /* And it CLEARS. A latch would satisfy the line above and be useless. */
    set_schedule(&a, OCW_DND_OFF, 0, 0, 0);
    wait_presence_dnd(&b, ua, 0);

    /* The offset is consulted, and SET_TZ_OFFSET reaches the net thread.
     *
     * Allowed 00:00-12:00, with the offset chosen so alice's local clock is at
     * 13:20 — quiet — and then moved so it reads 05:00, which is not. Nothing
     * about the schedule changes between the two: only where she is. Both
     * offsets are computed from the current time so each step is a real
     * transition whatever hour this runs at.
     *
     * The second half is the one that was unwired: SET_TZ_OFFSET returned no
     * result at all, so the net thread went on evaluating against whatever
     * offset AUTH_OK had seeded. */
    set_schedule(&a, OCW_DND_EVERY_DAY, offset_for_local(800), 0, 720);
    wait_presence_dnd(&b, ua, 1);
    set_tz(&a, offset_for_local(300));
    wait_presence_dnd(&b, ua, 0);

    /* The pause still works, and works ALONGSIDE the schedule rather than
     * instead of it — the regression this change could most easily cause. */
    set_snooze(&a, 30);
    wait_presence_dnd(&b, ua, 1);
    set_snooze(&a, 0);
    wait_presence_dnd(&b, ua, 0);

    /* Leave the account as it was found: these tests share one daemon. The
     * schedule is already off in effect, so this asserts no further frame —
     * waiting for one would be waiting for a transition that does not happen. */
    set_schedule(&a, OCW_DND_OFF, 0, 0, 0);

    client_close(&a);
    client_close(&b);
}

/* An upload cancelled and begun again before the first one's create is answered
 * (REQ-140, ARCH-69). The writer is held, so both creates are queued behind
 * BEGIN, CANCEL, BEGIN; released, the first answer comes back while the second
 * upload awaits its own. It must be taken for what it is -- the cancelled
 * upload's -- and the second upload streams, finishes and downloads under its
 * own attachment: its name, its size. Taken for the second's, the upload would
 * be streaming into the first's row, promised 1000 bytes, and 3000 are refused. */
/* A snippet's text (REQ-226) is held to its cap at UPLOAD_BEGIN, before a byte
 * of it is sent: one byte over is refused there, while the same size declared
 * as an ordinary file is taken (protocol 44's `media_kind`). */
static void test_snippet_upload_cap(void) {
    client a;
    uint64_t ua = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    uint8_t buf[512]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;
    ocw_upload_begin big = { OCD_DEFAULT_CHANNEL, {0}, ocw_slice_str("big.txt"), ocw_slice_str("text/plain"),
                            OCW_SNIPPET_MAX_SIZE + 1, OCW_MEDIA_SNIPPET, {0} };
    memset(big.idem, 0x5C, OCW_IDEM_SIZE);
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_upload_begin(&w, OCW_PROTOCOL_VERSION, &big) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_ERROR);
    ocw_error e;
    CHECK(ocw_decode_error(&p, &e) == OCW_OK && e.code == OCW_ERR_ATTACHMENT_TOO_LARGE && e.fatal == 0);
    /* The same size as a file is an ordinary upload. */
    ocw_upload_begin file = big;
    file.media_kind = 0;
    memset(file.idem, 0x5D, OCW_IDEM_SIZE);
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_upload_begin(&w, OCW_PROTOCOL_VERSION, &file) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_UPLOAD_READY);
    client_close(&a);
}

/* A page of the PDF `att`, asked for as `page`: 0 with its INFO and the whole of its
 * bytes counted, or the ERROR's code; -1 when the answer was neither. */
static int page_of(client *c, uint64_t att, uint32_t page, ocw_preview_page_info *pi, size_t *got) {
    uint8_t buf[64]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;
    ocw_preview_page pp = { att, page };
    *got = 0;
    ocw_wbuf_init(&w, buf, sizeof buf);
    if (ocw_encode_preview_page(&w, OCW_PROTOCOL_VERSION, &pp) != OCW_OK || send_frame(c, buf, w.len) != 0 || read_frame(c, &hdr, &p) != 0) return -1;
    if (hdr.msg_type == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(&p, &e) == OCW_OK && !e.fatal ? (int)e.code : -1; }
    if (hdr.msg_type != OCW_MSG_PREVIEW_PAGE_INFO || ocw_decode_preview_page_info(&p, pi) != OCW_OK) return -1;
    for (uint32_t seq = 0; ; seq++) {
        if (read_frame(c, &hdr, &p) != 0) return -1;
        if (hdr.msg_type == OCW_MSG_PREVIEW_END) { ocw_preview_end e; return ocw_decode_preview_end(&p, &e) == OCW_OK && e.attachment_id == att && e.rung == OCW_PREVIEW_RUNG_PAGE_WIRE ? 0 : -1; }
        ocw_preview_chunk ch;
        if (hdr.msg_type != OCW_MSG_PREVIEW_CHUNK || ocw_decode_preview_chunk(&p, &ch) != OCW_OK || ch.rung != OCW_PREVIEW_RUNG_PAGE_WIRE || ch.seq != seq) return -1;
        *got += ch.data.len;
    }
}

/* A PDF's pages one at a time (REQ-416): to whom may download it, as many as there are,
 * and the connection kept through every refusal. */
static void test_pdf_pages(void) {
    client a;
    uint64_t ua = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    uint8_t *fbuf = malloc(OCW_MAX_FRAME_SIZE);
    size_t n = 0, got = 0;
    uint8_t *pdf = sample_pdf(3, &n);
    ocw_header hdr; ocw_rbuf p; ocw_wbuf w;
    uint64_t id[2] = { 0, 0 };
    CHECK(fbuf && pdf);
    for (int k = 0; fbuf && pdf && k < 2; k++) {                /* the PDF, and a file that only says it is one */
        ocw_upload_begin ub = { OCD_DEFAULT_CHANNEL, {0}, ocw_slice_str(k ? "not.pdf" : "three.pdf"), ocw_slice_str("application/pdf"), k ? 5 : n, 0, {0} };
        memset(ub.idem, 0xD0 + k, OCW_IDEM_SIZE);
        ocw_wbuf_init(&w, fbuf, OCW_MAX_FRAME_SIZE);
        CHECK(ocw_encode_upload_begin(&w, OCW_PROTOCOL_VERSION, &ub) == OCW_OK && send_frame(&a, fbuf, w.len) == 0);
        ocw_upload_ready rd = { 0 };
        CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_UPLOAD_READY && ocw_decode_upload_ready(&p, &rd) == OCW_OK);
        id[k] = rd.attachment_id;
        ocw_upload_chunk uc = { id[k], 0, { k ? (const uint8_t *)"hello" : pdf, k ? 5 : n } };
        ocw_wbuf_init(&w, fbuf, OCW_MAX_FRAME_SIZE);
        CHECK(ocw_encode_upload_chunk(&w, OCW_PROTOCOL_VERSION, &uc) == OCW_OK && send_frame(&a, fbuf, w.len) == 0);
        CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_UPLOAD_ACK);
        ocw_upload_end ue = { id[k] };
        ocw_wbuf_init(&w, fbuf, OCW_MAX_FRAME_SIZE);
        CHECK(ocw_encode_upload_end(&w, OCW_PROTOCOL_VERSION, &ue) == OCW_OK && send_frame(&a, fbuf, w.len) == 0);
        CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_UPLOAD_OK);
    }
    ocw_preview_page_info pi = { 0 };
    for (uint32_t k = 0; k < 3; k++) {
        CHECK(page_of(&a, id[0], k, &pi, &got) == 0 && pi.attachment_id == id[0] && pi.page == k && pi.pages == 3 &&
              pi.width == 1067 && pi.height == 1600 && got == pi.total_size && got > 1000);
    }
    CHECK(page_of(&a, id[0], 3, &pi, &got) == OCW_ERR_PREVIEW_MISSING);          /* past the end */
    CHECK(page_of(&a, id[1], 0, &pi, &got) == OCW_ERR_PREVIEW_MISSING);          /* no PDF, whatever it says */
    CHECK(page_of(&a, 987654321, 0, &pi, &got) == OCW_ERR_UNKNOWN_ATTACHMENT);
    /* Somebody else's, not yet posted: the download's own gate. */
    client b;
    uint64_t ub_ = 0;
    CHECK(seam_open(&b) == 0 && do_handshake(&b) == 0 && do_auth(&b, "bob", "pw-bob", &ub_) == 0);
    ocw_preview_begin pb = { id[0], OCW_PREVIEW_RUNG_PAGE_WIRE };
    ocw_wbuf_init(&w, fbuf, OCW_MAX_FRAME_SIZE);
    CHECK(ocw_encode_preview_begin(&w, OCW_PROTOCOL_VERSION, &pb) == OCW_OK && send_frame(&b, fbuf, w.len) == 0);
    ocw_error e = { 0 };
    CHECK(read_frame(&b, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_ERROR && ocw_decode_error(&p, &e) == OCW_OK && e.code == OCW_ERR_PREVIEW_RUNG);   /* a page is asked for by its own frame */
    client_close(&b);
    CHECK(page_of(&a, id[0], 0, &pi, &got) == 0 && pi.page == 0);               /* and after it all, still served */

    /* While one is drawn the connection is served: what is asked after it is answered before. */
    ocw_preview_page pp = { id[0], 1 };
    ocw_list_members lm = { OCD_DEFAULT_CHANNEL };
    ocw_transfer_cancel tc = { id[0] };
    for (int k = 0; k < 2; k++) {
        ocd_netloop_seam_hold_transfers(a.d->t, 1);
        ocw_wbuf_init(&w, fbuf, OCW_MAX_FRAME_SIZE);
        CHECK(ocw_encode_preview_page(&w, OCW_PROTOCOL_VERSION, &pp) == OCW_OK && send_frame(&a, fbuf, w.len) == 0);
        ocw_wbuf_init(&w, fbuf, OCW_MAX_FRAME_SIZE);
        CHECK(ocw_encode_list_members(&w, OCW_PROTOCOL_VERSION, &lm) == OCW_OK && send_frame(&a, fbuf, w.len) == 0);
        while (read_frame(&a, &hdr, &p) == 0 && hdr.msg_type != OCW_MSG_MEMBERS) CHECK(hdr.msg_type != OCW_MSG_PREVIEW_PAGE_INFO);
        CHECK(hdr.msg_type == OCW_MSG_MEMBERS);
        if (!k) {                                                              /* then the page comes */
            ocd_netloop_seam_hold_transfers(a.d->t, 0);
            CHECK(read_type(&a, OCW_MSG_PREVIEW_PAGE_INFO, &hdr, &p) == 0 && ocw_decode_preview_page_info(&p, &pi) == OCW_OK && pi.page == 1);
            while (read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_PREVIEW_CHUNK) { }
            CHECK(hdr.msg_type == OCW_MSG_PREVIEW_END);
            continue;
        }
        /* Given up, it is answered at once, and never again: the next page asked for is the next to come. */
        ocw_wbuf_init(&w, fbuf, OCW_MAX_FRAME_SIZE);
        CHECK(ocw_encode_transfer_cancel(&w, OCW_PROTOCOL_VERSION, &tc) == OCW_OK && send_frame(&a, fbuf, w.len) == 0);
        CHECK(read_type(&a, OCW_MSG_ERROR, &hdr, &p) == 0 && ocw_decode_error(&p, &e) == OCW_OK && e.code == OCW_ERR_PREVIEW_MISSING && !e.fatal);
        pp.page = 2;
        ocw_wbuf_init(&w, fbuf, OCW_MAX_FRAME_SIZE);
        CHECK(ocw_encode_preview_page(&w, OCW_PROTOCOL_VERSION, &pp) == OCW_OK && send_frame(&a, fbuf, w.len) == 0);
        ocd_netloop_seam_hold_transfers(a.d->t, 0);
        CHECK(read_type(&a, OCW_MSG_PREVIEW_PAGE_INFO, &hdr, &p) == 0 && ocw_decode_preview_page_info(&p, &pi) == OCW_OK && pi.page == 2);
        while (read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_PREVIEW_CHUNK) { }
        CHECK(hdr.msg_type == OCW_MSG_PREVIEW_END);
    }
    /* Given up with none being drawn: nothing to answer. */
    ocw_wbuf_init(&w, fbuf, OCW_MAX_FRAME_SIZE);
    CHECK(ocw_encode_transfer_cancel(&w, OCW_PROTOCOL_VERSION, &tc) == OCW_OK && send_frame(&a, fbuf, w.len) == 0);
    CHECK(page_of(&a, id[0], 0, &pi, &got) == 0 && pi.page == 0);
    /* Gone while one is drawn: it is drawn for nobody, and everyone else is served. */
    ocd_netloop_seam_hold_transfers(a.d->t, 1);
    ocw_wbuf_init(&w, fbuf, OCW_MAX_FRAME_SIZE);
    CHECK(ocw_encode_preview_page(&w, OCW_PROTOCOL_VERSION, &pp) == OCW_OK && send_frame(&a, fbuf, w.len) == 0);
    ocd_netloop_test *seam = a.d->t;
    client_close(&a);
    ocd_netloop_seam_hold_transfers(seam, 0);
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(page_of(&a, id[0], 2, &pi, &got) == 0 && pi.page == 2);
    client_close(&a);
    free(fbuf);
    free(pdf);
}

static int read_until(client *c, uint16_t type, ocw_rbuf *out);

static void test_upload_restarted(void) {
    ocd_dbwriter *dbw = g_d->dbw;
    client a;
    uint64_t ua = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    uint8_t *fbuf = malloc(OCW_MAX_FRAME_SIZE), *payload = malloc(3000);
    CHECK(fbuf && payload);
    if (!fbuf || !payload) { free(fbuf); free(payload); client_close(&a); return; }
    for (int i = 0; i < 3000; i++) payload[i] = (uint8_t)(i * 13u + 1u);
    ocw_header hdr; ocw_rbuf p; ocw_wbuf w;

    ocd_dbwriter_hold(dbw, OCD_DBW_HOLD_ALL);
    ocw_upload_begin first = { OCD_DEFAULT_CHANNEL, {0}, ocw_slice_str("first.bin"), ocw_slice_str("application/octet-stream"), 1000, 0, {0} };
    memset(first.idem, 0xA1, OCW_IDEM_SIZE);
    ocw_wbuf_init(&w, fbuf, OCW_MAX_FRAME_SIZE);
    CHECK(ocw_encode_upload_begin(&w, OCW_PROTOCOL_VERSION, &first) == OCW_OK && send_frame(&a, fbuf, w.len) == 0);
    ocw_transfer_cancel tc = { 0 };
    ocw_wbuf_init(&w, fbuf, OCW_MAX_FRAME_SIZE);
    CHECK(ocw_encode_transfer_cancel(&w, OCW_PROTOCOL_VERSION, &tc) == OCW_OK && send_frame(&a, fbuf, w.len) == 0);
    ocw_upload_begin second = { OCD_DEFAULT_CHANNEL, {0}, ocw_slice_str("second.bin"), ocw_slice_str("application/octet-stream"), 3000, 0, {0} };
    memset(second.idem, 0xB2, OCW_IDEM_SIZE);
    ocw_wbuf_init(&w, fbuf, OCW_MAX_FRAME_SIZE);
    CHECK(ocw_encode_upload_begin(&w, OCW_PROTOCOL_VERSION, &second) == OCW_OK && send_frame(&a, fbuf, w.len) == 0);
    CHECK(ocd_dbwriter_jobs_waiting(dbw, OCD_JOB_ATTACH_CREATE) == 2);   /* both asked, neither answered */
    ocd_dbwriter_hold(dbw, 0);

    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_UPLOAD_READY);
    ocw_upload_ready rd = { 0 };
    CHECK(ocw_decode_upload_ready(&p, &rd) == OCW_OK && rd.attachment_id);
    ocw_upload_chunk uc = { rd.attachment_id, 0, { payload, 3000 } };
    ocw_wbuf_init(&w, fbuf, OCW_MAX_FRAME_SIZE);
    CHECK(ocw_encode_upload_chunk(&w, OCW_PROTOCOL_VERSION, &uc) == OCW_OK && send_frame(&a, fbuf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_UPLOAD_ACK);   /* all 3000 taken */
    ocw_upload_end ue = { rd.attachment_id };
    ocw_wbuf_init(&w, fbuf, OCW_MAX_FRAME_SIZE);
    CHECK(ocw_encode_upload_end(&w, OCW_PROTOCOL_VERSION, &ue) == OCW_OK && send_frame(&a, fbuf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_UPLOAD_OK);
    ocw_upload_ok ok = { 0 };
    CHECK(ocw_decode_upload_ok(&p, &ok) == OCW_OK && ok.attachment_id == rd.attachment_id && ok.size == 3000);

    /* Stored as the second upload: its name and its size, not the first's. */
    ocw_download_begin db = { rd.attachment_id };
    ocw_wbuf_init(&w, fbuf, OCW_MAX_FRAME_SIZE);
    CHECK(ocw_encode_download_begin(&w, OCW_PROTOCOL_VERSION, &db) == OCW_OK && send_frame(&a, fbuf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_DOWNLOAD_INFO);
    ocw_download_info di;
    memset(&di, 0, sizeof di);
    CHECK(ocw_decode_download_info(&p, &di) == OCW_OK && di.total_size == 3000 &&
          di.filename.len == 10 && !memcmp(di.filename.ptr, "second.bin", 10));
    client_close(&a);

    /* The same with a refusal: the cancelled upload's create fails (a channel
     * that does not exist), and its error is not the next upload's -- which is
     * made ready, not ended. */
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    ocd_dbwriter_hold(dbw, OCD_DBW_HOLD_ALL);
    first.channel_id = 987654321;
    memset(first.idem, 0xA3, OCW_IDEM_SIZE);
    ocw_wbuf_init(&w, fbuf, OCW_MAX_FRAME_SIZE);
    CHECK(ocw_encode_upload_begin(&w, OCW_PROTOCOL_VERSION, &first) == OCW_OK && send_frame(&a, fbuf, w.len) == 0);
    ocw_wbuf_init(&w, fbuf, OCW_MAX_FRAME_SIZE);
    CHECK(ocw_encode_transfer_cancel(&w, OCW_PROTOCOL_VERSION, &tc) == OCW_OK && send_frame(&a, fbuf, w.len) == 0);
    memset(second.idem, 0xB4, OCW_IDEM_SIZE);
    ocw_wbuf_init(&w, fbuf, OCW_MAX_FRAME_SIZE);
    CHECK(ocw_encode_upload_begin(&w, OCW_PROTOCOL_VERSION, &second) == OCW_OK && send_frame(&a, fbuf, w.len) == 0);
    CHECK(ocd_dbwriter_jobs_waiting(dbw, OCD_JOB_ATTACH_CREATE) == 2);
    ocd_dbwriter_hold(dbw, 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_UPLOAD_READY);
    free(fbuf); free(payload);
    client_close(&a);
}

/* What a person sends while their upload is opened, or while its end is stored,
 * is taken up when that is done, with nothing more sent (ARCH-69). */
static int said_meanwhile(client *a, const char *text, uint8_t tag) {
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s = {0};
    s.channel_id = OCD_DEFAULT_CHANNEL; memset(s.idem, tag, OCW_IDEM_SIZE); s.body = ocw_slice_str(text);
    return ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK ? send_frame(a, buf, w.len) : -1;
}

static void test_upload_meanwhile(void) {
    client a;
    uint64_t ua = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    uint8_t *fbuf = malloc(OCW_MAX_FRAME_SIZE);
    CHECK(fbuf != NULL);
    if (!fbuf) { client_close(&a); return; }
    uint8_t payload[1000];
    memset(payload, 0x5A, sizeof payload);
    ocw_header hdr; ocw_rbuf p; ocw_wbuf w;
    ocd_netloop_test *seam = a.d->t;

    ocd_netloop_seam_hold_transfers(seam, 1);
    ocw_upload_begin ub = { OCD_DEFAULT_CHANNEL, {0}, ocw_slice_str("meanwhile.bin"), ocw_slice_str("application/octet-stream"), sizeof payload, 0, {0} };
    memset(ub.idem, 0xC1, OCW_IDEM_SIZE);
    ocw_wbuf_init(&w, fbuf, OCW_MAX_FRAME_SIZE);
    CHECK(ocw_encode_upload_begin(&w, OCW_PROTOCOL_VERSION, &ub) == OCW_OK && send_frame(&a, fbuf, w.len) == 0);
    CHECK(said_meanwhile(&a, "while it opens", 0xC2) == 0);
    ocd_netloop_seam_hold_transfers(seam, 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_UPLOAD_READY);
    ocw_upload_ready rd = { 0 };
    CHECK(ocw_decode_upload_ready(&p, &rd) == OCW_OK && rd.attachment_id);
    CHECK(read_until(&a, OCW_MSG_SEND_ACK, &p) == 0);

    ocw_upload_chunk uc = { rd.attachment_id, 0, { payload, sizeof payload } };
    ocw_wbuf_init(&w, fbuf, OCW_MAX_FRAME_SIZE);
    CHECK(ocw_encode_upload_chunk(&w, OCW_PROTOCOL_VERSION, &uc) == OCW_OK && send_frame(&a, fbuf, w.len) == 0);
    CHECK(read_until(&a, OCW_MSG_UPLOAD_ACK, &p) == 0);
    ocd_netloop_seam_hold_transfers(seam, 1);
    ocw_upload_end ue = { rd.attachment_id };
    ocw_wbuf_init(&w, fbuf, OCW_MAX_FRAME_SIZE);
    CHECK(ocw_encode_upload_end(&w, OCW_PROTOCOL_VERSION, &ue) == OCW_OK && send_frame(&a, fbuf, w.len) == 0);
    CHECK(said_meanwhile(&a, "while it is stored", 0xC3) == 0);
    ocd_netloop_seam_hold_transfers(seam, 0);
    CHECK(read_until(&a, OCW_MSG_UPLOAD_OK, &p) == 0);
    CHECK(read_until(&a, OCW_MSG_SEND_ACK, &p) == 0);
    free(fbuf);
    client_close(&a);
}

/* Read-aloud over the wire (REQ-291-295, ARCH-111), with a stub engine in place
 * of the voice model: a message is asked for, rendered, streamed and cached; the
 * second ask is served from the cache without rendering again; a message with
 * nothing to say and one in a channel the asker cannot read are refused. */
static int g_stub_says;                       /* renders the stub actually did */

static void *stub_open(void *ctx, char *err, size_t cap) { (void)ctx; (void)err; (void)cap; static int t; return &t; }
static void stub_close(void *e) { (void)e; }
static const char *stub_voice_id(int v) { return v % 2 == 0 ? "test-voice-m" : "test-voice-f"; }
static const char *stub_voice_label(int v) { return v % 2 == 0 ? "Test Low" : "Test High"; }

static int stub_say(void *e, const char *segment, int voice, float **pcm, size_t *n,
                    char *err, size_t cap) {
    (void)e; (void)voice; (void)err; (void)cap;
    __sync_fetch_and_add(&g_stub_says, 1);
    size_t samples = strlen(segment) * 240;   /* 10 ms a character at 24 kHz */
    *pcm = malloc(samples * sizeof **pcm);
    if (!*pcm) return -1;
    for (size_t i = 0; i < samples; i++) (*pcm)[i] = (float)(0.25 * sin(2 * M_PI * 300.0 * (double)i / 24000.0));
    *n = samples;
    return 0;
}

static const ocd_tts_engine STUB_TTS = {
    .version = "itest-stub-1", .lang = "en-US", .rate = 24000, .voices = 2, .ctx = NULL,
    .voice_id = stub_voice_id, .voice_label = stub_voice_label,
    .preview = "A test voice reads this.",
    .open = stub_open, .close = stub_close, .say = stub_say,
};

/* One rendering's download, after whatever request frame asked for it. A message's
 * speech and a voice's audition (message 0) answer identically. Returns the total
 * bytes, or 0 if the daemon refused (with the reason in *code). */
static uint64_t read_audio(client *c, uint64_t message_id, uint32_t *duration_ms, uint16_t *code);

/* Ask for a message's speech and consume the whole stream. */
static uint64_t fetch_audio(client *c, uint64_t message_id, uint32_t *duration_ms, uint16_t *code) {
    uint8_t buf[64];
    ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_audio_get ag = { message_id };
    CHECK(ocw_encode_audio_get(&w, OCW_PROTOCOL_VERSION, &ag) == OCW_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
    return read_audio(c, message_id, duration_ms, code);
}

/* Hear voice `voice_id` say the audition sentence (REQ-292). */
static uint64_t fetch_preview(client *c, const char *voice_id, uint32_t *duration_ms, uint16_t *code) {
    uint8_t buf[128];
    ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_voice_preview_get vp = { ocw_slice_str(voice_id), 0 };
    CHECK(ocw_encode_voice_preview_get(&w, OCW_PROTOCOL_VERSION, &vp) == OCW_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
    return read_audio(c, 0, duration_ms, code);
}

static uint64_t read_audio(client *c, uint64_t message_id, uint32_t *duration_ms, uint16_t *code) {

    ocw_header hdr;
    ocw_rbuf p;
    *code = 0;
    if (duration_ms) *duration_ms = 0;
    /* A listener is an ordinary connection: a message posted to a channel it is
     * in arrives while it waits for speech, and is not part of this answer. */
    do {
        if (read_frame(c, &hdr, &p) != 0) return 0;
    } while (hdr.msg_type == OCW_MSG_BROADCAST);
    if (hdr.msg_type == OCW_MSG_ERROR) {
        ocw_error e;
        CHECK(ocw_decode_error(&p, &e) == OCW_OK);
        *code = e.code;
        return 0;
    }
    CHECK(hdr.msg_type == OCW_MSG_AUDIO_INFO);
    ocw_audio_info ai;
    CHECK(ocw_decode_audio_info(&p, &ai) == OCW_OK);
    CHECK(ai.message_id == message_id);
    if (duration_ms) *duration_ms = ai.duration_ms;
    uint64_t got = 0;
    uint32_t expect_seq = 0;
    for (;;) {
        CHECK(read_frame(c, &hdr, &p) == 0);
        if (hdr.msg_type == OCW_MSG_AUDIO_END) {
            ocw_audio_end ae;
            CHECK(ocw_decode_audio_end(&p, &ae) == OCW_OK && ae.message_id == message_id);
            break;
        }
        CHECK(hdr.msg_type == OCW_MSG_AUDIO_CHUNK);
        ocw_audio_chunk ac;
        CHECK(ocw_decode_audio_chunk(&p, &ac) == OCW_OK);
        CHECK(ac.message_id == message_id && ac.seq == expect_seq++);
        got += ac.data.len;
    }
    CHECK(got == ai.total_size);
    return got;
}

/* Send one message and return its id. */
static uint64_t say_something(client *c, uint64_t channel_id, const char *body, uint8_t tag) {
    uint8_t buf[512];
    ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s = {0};
    s.channel_id = channel_id;
    memset(s.idem, tag, OCW_IDEM_SIZE);
    s.body = ocw_slice_str(body);
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
    uint64_t id = 0;
    for (int i = 0; i < 2; i++) {
        ocw_header hdr;
        ocw_rbuf p;
        CHECK(read_frame(c, &hdr, &p) == 0);
        if (hdr.msg_type == OCW_MSG_SEND_ACK) {
            ocw_send_ack ack;
            CHECK(ocw_decode_send_ack(&p, &ack) == OCW_OK);
            id = ack.message_id;
        }
    }
    return id;
}

/* A rendering is served between its render and its row (ARCH-111): with the
 * writer held, every row waits, so each rendering lives only in the net thread's
 * keeping -- and is served from it, for as many renderings as are waiting, not
 * the last few. Seventeen are rendered, more than a sixteen-place ring keeps; the
 * first asked for again renders nothing. Released, the rows are written and it
 * is served from its row, still without rendering. */
static void test_read_aloud_store_window(void) {
    ocd_dbwriter *dbw = g_d->dbw;
    client a;
    uint64_t ua = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    enum { N = 17 };
    uint64_t mids[N];
    for (int i = 0; i < N; i++) {
        char text[64]; snprintf(text, sizeof text, "Status line %d is ready for review.", i);
        mids[i] = say_something(&a, OCD_DEFAULT_CHANNEL, text, (uint8_t)(0xC0 + i));
        CHECK(mids[i] != 0);
    }
    ocd_dbwriter_hold(dbw, OCD_DBW_HOLD_WRITER);
    uint16_t code = 0;
    uint64_t first_bytes = 0;
    for (int i = 0; i < N; i++) {
        int before = g_stub_says;
        uint64_t bytes = fetch_audio(&a, mids[i], NULL, &code);
        CHECK(code == 0 && bytes > 0 && g_stub_says == before + 1);    /* each rendered once */
        if (i == 0) first_bytes = bytes;
    }
    CHECK(ocd_dbwriter_jobs_waiting(dbw, OCD_JOB_TTS_STORE) == N);      /* not one row written */
    int rendered = g_stub_says;
    CHECK(fetch_audio(&a, mids[0], NULL, &code) == first_bytes && code == 0);
    CHECK(g_stub_says == rendered);                                   /* kept, though the oldest */
    ocd_dbwriter_hold(dbw, 0);
    ocd_netloop_seam_pump(g_d->t);                                    /* the rows, written */
    CHECK(ocd_dbwriter_jobs_waiting(dbw, OCD_JOB_TTS_STORE) == 0);
    CHECK(fetch_audio(&a, mids[0], NULL, &code) == first_bytes && code == 0);
    CHECK(fetch_audio(&a, mids[N - 1], NULL, &code) > 0 && code == 0);
    CHECK(g_stub_says == rendered);                                   /* and from its row after */
    client_close(&a);
}

/* A self-hosted daemon's name adopted from central (TLS.md, the `central`
 * source) is where the workspace is now: sent at sign-in right after the
 * settings, changed and dropped while serving, each seen by the next sign-in. */
static void test_adopted_address(void) {
    static const char *const NAMES[] = { "acme.example.net", "acme-new.example.net", NULL };
    for (int i = 0; i < 3; i++) {
        ocd_netloop_set_adopted_address(NAMES[i]);
        client a;
        CHECK(seam_open(&a) == 0);
        CHECK(do_handshake(&a) == 0);
        uint64_t ua = 0;
        CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
        CHECK(!strcmp(g_auth_address, NAMES[i] ? NAMES[i] : ""));
        client_close(&a);
    }
}

static void test_read_aloud_vertical(void) {
    client a, b;
    CHECK(seam_open(&a) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    /* The workspace's settings came right after WORKSPACE_INFO (do_auth reads
     * them there), read-only, with the configured values: the name, and the
     * default channels, empty here. */
    {
        int name = 0, chans = 0, prefixes = 0;
        for (int k = 0; k < g_auth_settings_n; k++) {
            if (!strcmp(g_auth_settings[k][0], "workspace_name")) name = 1;
            if (!strcmp(g_auth_settings[k][0], "default_channels")) chans = g_auth_settings[k][1][0] == '\0';
            /* The name prefixes clients suggest, the default set. */
            if (!strcmp(g_auth_settings[k][0], "channel_prefixes"))
                prefixes = !strcmp(g_auth_settings[k][1], "help-:Questions and support,proj-:A project,team-:A team's own channel,ann-:Announcements,social-:Off-topic");
        }
        CHECK(name && chans && prefixes);
    }

    /* The capability is told at auth, with the stub's voices. */
    {
        client cap;
        CHECK(seam_open(&cap) == 0);
        CHECK(do_handshake(&cap) == 0);
        char tok[OC_TEST_TOKEN_CAP], ver[OC_TEST_VERIFIER_CAP];
        CHECK(local_token(g_d, "bob", tok, sizeof tok, ver, sizeof ver) == 0);
        uint8_t buf[8192];
        ocw_wbuf w;
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_auth au = { OCW_AUTH_OIDC, ocw_slice_str("local"), ocw_slice_str(tok), ocw_slice_str(ver), { NULL, 0 } };
        CHECK(ocw_encode_auth(&w, OCW_PROTOCOL_VERSION, &au) == OCW_OK);
        CHECK(send_frame(&cap, buf, w.len) == 0);
        ocw_header hdr;
        ocw_rbuf p;
        int saw = 0, saw_caps = 0;
        for (int i = 0; i < 8 && !saw; i++) {   /* AUTH_OK's followers, TTS_INFO among them */
            CHECK(read_frame_raw(&cap, &hdr, &p) == 0);
            if (hdr.msg_type == OCW_MSG_CAPABILITIES) {
                /* Read-aloud and voice input are both running (stub engines),
                 * so both are offered. */
                ocw_capabilities cp;
                CHECK(ocw_decode_capabilities(&p, &cp) == OCW_OK);
                int tts = 0, stt = 0;
                for (uint8_t k = 0; k < cp.count; k++) {
                    if (cp.names[k].len == 3 && memcmp(cp.names[k].ptr, "tts", 3) == 0) tts = 1;
                    if (cp.names[k].len == 3 && memcmp(cp.names[k].ptr, "stt", 3) == 0) stt = 1;
                }
                CHECK(tts == 1 && stt == 1);
                saw_caps = 1;
                continue;
            }
            if (hdr.msg_type != OCW_MSG_TTS_INFO) continue;
            CHECK(saw_caps);                      /* the capability comes first */
            ocw_tts_info ti;
            CHECK(ocw_decode_tts_info(&p, &ti) == OCW_OK);
            CHECK(ti.count == 2);
            CHECK(ti.model_version.len == strlen(STUB_TTS.version));
            CHECK(ti.voices[0].id.len == 12 && memcmp(ti.voices[0].id.ptr, "test-voice-m", 12) == 0);
            CHECK(ti.voices[1].label.len == 9 && memcmp(ti.voices[1].label.ptr, "Test High", 9) == 0);   /* contract: the test's own input, echoed */
            /* Every voice says what it speaks. Asserted because a stub engine
             * with no language compiles clean and sends empty strings, and
             * every other assertion here would still pass. */
            CHECK(ti.voices[0].lang.len == 5 && memcmp(ti.voices[0].lang.ptr, "en-US", 5) == 0);
            CHECK(ti.voices[1].lang.len == 5 && memcmp(ti.voices[1].lang.ptr, "en-US", 5) == 0);
            saw = 1;
        }
        CHECK(saw);
        client_close(&cap);
    }

    /* The daemon warms one audition per voice when its loop starts, through
     * this same stub, once its worker is stepped. Everything below counts
     * renders, so the warming is done first: between a "before" and an "after"
     * it would read as a cache that does not cache. */
    ocd_netloop_seam_work(g_d->t);
    CHECK(g_stub_says >= STUB_TTS.voices);

    uint64_t mid = say_something(&a, OCD_DEFAULT_CHANNEL, "Deploy finished. Logs are clean.", 0xB1);
    CHECK(mid != 0);

    /* First ask renders; the stream is a real audio-only MP4. */
    int before = g_stub_says;
    uint32_t dur = 0;
    uint16_t code = 0;
    uint64_t bytes = fetch_audio(&a, mid, &dur, &code);
    CHECK(code == 0 && bytes > 0 && dur > 0);
    CHECK(g_stub_says > before);

    /* Second ask is served from the cache: the same bytes, no new render. */
    int after_first = g_stub_says;
    uint32_t dur2 = 0;
    uint64_t bytes2 = fetch_audio(&a, mid, &dur2, &code);
    CHECK(code == 0 && bytes2 == bytes && dur2 == dur);
    CHECK(g_stub_says == after_first);

    /* Another listener gets the same rendering, again without rendering. */
    CHECK(seam_open(&b) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ub = 0;
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    uint64_t bytes3 = fetch_audio(&b, mid, NULL, &code);
    CHECK(code == 0 && bytes3 == bytes && g_stub_says == after_first);

    /* Nothing to say: emoji alone is not renderable (REQ-294). */
    uint64_t emoji_id = say_something(&a, OCD_DEFAULT_CHANNEL, "\xF0\x9F\x9A\x80", 0xB2);
    CHECK(emoji_id != 0);
    CHECK(fetch_audio(&a, emoji_id, NULL, &code) == 0 && code == OCW_ERR_NOT_RENDERABLE);

    /* Hearing a voice before choosing it (REQ-292): the audition sentence in that
     * voice, downloaded as message 0. It is ALREADY RENDERED -- the daemon warms
     * one audition per voice at startup, because all of them say the same
     * sentence and waiting two seconds to hear a voice you are choosing is the
     * whole cost of the feature. So the ask costs a cache read and no render. */
    int before_preview = g_stub_says;
    uint32_t pdur = 0;
    uint64_t pbytes = fetch_preview(&a, "test-voice-f", &pdur, &code);
    CHECK(code == 0 && pbytes > 0 && pdur > 0);
    CHECK(g_stub_says == before_preview);
    /* The warming rendered every voice, once: two voices, two renders, and they
     * happened before anybody asked. */
    CHECK(before_preview >= 2);
    /* Another listener gets the same bytes, still without rendering. */
    int after_preview = g_stub_says;
    uint64_t pbytes2 = fetch_preview(&b, "test-voice-f", NULL, &code);
    CHECK(code == 0 && pbytes2 == pbytes && g_stub_says == after_preview);
    /* A different voice is a different rendering -- also already warmed. */
    CHECK(fetch_preview(&a, "test-voice-m", NULL, &code) > 0 && code == 0);
    CHECK(g_stub_says == after_preview);
    /* A voice this daemon does not have is refused, not guessed at. */
    CHECK(fetch_preview(&a, "no-such-voice", NULL, &code) == 0 && code == OCW_ERR_TTS_UNAVAILABLE);
    /* A preview asked for while a message's speech is on its way is refused, and
     * the speech still arrives whole: auditioning a voice must not abort a listen.
     * The speech is of a message not yet rendered, and its render is held (the
     * workers not stepped), so it is on its way -- whatever order the daemon
     * reads the two requests in -- until the refusal has come back. */
    {
        uint64_t mid2 = say_something(&a, OCD_DEFAULT_CHANNEL, "Rollback finished. All green.", 0xB4);
        CHECK(mid2 != 0);
        g_workers_held = 1;                    /* the render waits, as a slow model's does */
        uint8_t two[256];
        ocw_wbuf w2;
        ocw_wbuf_init(&w2, two, sizeof two);
        ocw_audio_get ag = { mid2 };
        ocw_voice_preview_get vp = { ocw_slice_str("test-voice-f"), 0 };
        CHECK(ocw_encode_audio_get(&w2, OCW_PROTOCOL_VERSION, &ag) == OCW_OK);
        CHECK(ocw_encode_voice_preview_get(&w2, OCW_PROTOCOL_VERSION, &vp) == OCW_OK);
        CHECK(send_frame(&b, two, w2.len) == 0);
        CHECK(read_audio(&b, 0, NULL, &code) == 0 && code == OCW_ERR_TRANSFER_PROTOCOL);
        g_workers_held = 0;
        CHECK(read_audio(&b, mid2, NULL, &code) > 0 && code == 0);
    }

    /* An unknown message is unknown, not a render. */
    CHECK(fetch_audio(&a, mid + 100000, NULL, &code) == 0 && code == OCW_ERR_UNKNOWN_MESSAGE);

    /* A private channel alice is in and bob is not: speech obeys the same gate
     * as reading, because it IS the message (REQ-291). */
    uint8_t buf[256];
    ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_channel cc = { ocw_slice_str("whisper"), 0, {0}, {0} };
    CHECK(ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &cc) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    ocw_header hdr;
    ocw_rbuf p;
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_CHANNEL_INFO);
    ocw_channel_info ci;
    CHECK(ocw_decode_channel_info(&p, &ci) == OCW_OK);
    uint64_t priv_id = say_something(&a, ci.channel_id, "Only for the room.", 0xB3);
    CHECK(priv_id != 0);
    CHECK(fetch_audio(&b, priv_id, NULL, &code) == 0 && code == OCW_ERR_FORBIDDEN);
    /* ...and alice, who is in it, is served. */
    CHECK(fetch_audio(&a, priv_id, NULL, &code) > 0 && code == 0);

    client_close(&a);
    client_close(&b);
}


/* Voice input over the wire (REQ-296-300, ARCH-112), with a stub recognizer in
 * place of the model. The stub reads a code from the first sample and a marker
 * from the second: 1 says "segment <marker> at bob", 2 hears nothing, 3 fails. */
static void *stt_stub_open(void *ctx, char *err, size_t cap) { (void)ctx; (void)err; (void)cap; static int t; return &t; }
static void stt_stub_close(void *e) { (void)e; }
/* Code 4's speaker leaves while it is heard: the stub says it has begun (in),
 * then the connection the test named (g_stt_leaver) is closed, as its peer
 * going away mid-segment, and the stub notes whether the loop had seen the
 * close by the time the words were heard -- so "still being heard" is a fact,
 * not a sleep that is probably long enough. */
static int g_stt_slow_in, g_stt_closed_while_heard;
static client *g_stt_leaver;
static int stt_stub_hear(void *e, const int16_t *pcm, size_t n, char **text, char *err, size_t cap) {
    (void)e;
    int code = n > 0 ? pcm[0] : 0, marker = n > 1 ? pcm[1] : 0;
    if (code == 3) { snprintf(err, cap, "stub failure"); return -1; }
    char buf[64] = "";
    if (code == 1) snprintf(buf, sizeof buf, "segment %d at bob", marker);
    if (code == 4) {                          /* slow: still being heard when its speaker leaves */
        g_stt_slow_in = 1;
        if (g_stt_leaver && g_stt_leaver->d) {
            ocd_netloop_test *t = g_stt_leaver->d->t;
            uint64_t id = g_stt_leaver->id;
            client_close(g_stt_leaver);
            g_stt_closed_while_heard = !ocd_netloop_seam_is_open(t, id);
        }
        snprintf(buf, sizeof buf, "late words %d", marker);
    }
    *text = strdup(buf);
    return *text ? 0 : -1;
}
static const ocd_stt_engine STUB_STT = {
    .version = "itest-stt-1", .lang = "en-US", .ctx = NULL,
    .open = stt_stub_open, .close = stt_stub_close, .hear = stt_stub_hear,
};

/* Send one whole segment: BEGIN, the samples in chunks, END. */
static void stt_send(client *c, uint32_t id, uint8_t mode, uint64_t channel, uint64_t root, uint8_t tag,
                     uint32_t samples, int16_t code, int16_t marker) {
    uint8_t *buf = malloc(OCW_MAX_FRAME_SIZE);
    CHECK(buf != NULL);
    ocw_wbuf w;
    ocw_wbuf_init(&w, buf, OCW_MAX_FRAME_SIZE);
    ocw_stt_begin sb = { id, mode, channel, root, {0}, samples };
    memset(sb.idem, tag, OCW_IDEM_SIZE);
    CHECK(ocw_encode_stt_begin(&w, OCW_PROTOCOL_VERSION, &sb) == OCW_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
    uint8_t *pcm = calloc((size_t)samples ? samples : 1, 2);
    CHECK(pcm != NULL);
    if (samples > 0) { pcm[0] = (uint8_t)code; pcm[1] = (uint8_t)(code >> 8); }
    if (samples > 1) { pcm[2] = (uint8_t)marker; pcm[3] = (uint8_t)(marker >> 8); }
    uint32_t seq = 0;
    for (size_t off = 0; off < (size_t)samples * 2; off += 60000) {
        size_t len = (size_t)samples * 2 - off < 60000 ? (size_t)samples * 2 - off : 60000;
        ocw_wbuf_init(&w, buf, OCW_MAX_FRAME_SIZE);
        ocw_stt_chunk ch = { id, seq++, { pcm + off, len } };
        CHECK(ocw_encode_stt_chunk(&w, OCW_PROTOCOL_VERSION, &ch) == OCW_OK);
        CHECK(send_frame(c, buf, w.len) == 0);
    }
    ocw_wbuf_init(&w, buf, OCW_MAX_FRAME_SIZE);
    ocw_stt_end se = { id };
    CHECK(ocw_encode_stt_end(&w, OCW_PROTOCOL_VERSION, &se) == OCW_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
    free(pcm);
    free(buf);
}

/* Read until segment `id` is answered: its STT_TEXT (1, text and message id
 * out) or an ERROR naming it (0, the code out). BROADCAST bodies seen on the
 * way are appended to `bodies` (newline-separated) when it is given. */
static int stt_await(client *c, uint32_t id, char *text, size_t tcap, uint64_t *mid, uint16_t *code,
                     char *bodies, size_t bcap) {
    for (int i = 0; i < 40; i++) {
        ocw_header hdr;
        ocw_rbuf p;
        if (read_frame(c, &hdr, &p) != 0) return -1;
        if (hdr.msg_type == OCW_MSG_STT_TEXT) {
            ocw_stt_text t;
            CHECK(ocw_decode_stt_text(&p, &t) == OCW_OK);
            if (t.segment_id != id) continue;
            if (text) snprintf(text, tcap, "%.*s", (int)t.text.len, (const char *)t.text.ptr);
            if (mid) *mid = t.message_id;
            return 1;
        }
        if (hdr.msg_type == OCW_MSG_ERROR) {
            ocw_error e;
            CHECK(ocw_decode_error(&p, &e) == OCW_OK);
            if (e.context.len == 4) {
                uint32_t sid = (uint32_t)e.context.ptr[0] << 24 | (uint32_t)e.context.ptr[1] << 16 |
                               (uint32_t)e.context.ptr[2] << 8 | e.context.ptr[3];
                if (sid == id) { if (code) *code = e.code; return 0; }
            }
            continue;
        }
        if (hdr.msg_type == OCW_MSG_BROADCAST && bodies) {
            ocw_broadcast b;
            if (ocw_decode_broadcast(&p, &b) == OCW_OK) {
                size_t n = strlen(bodies);
                snprintf(bodies + n, bcap - n, "%.*s\n", (int)b.body.len, (const char *)b.body.ptr);
            }
        }
    }
    return -1;
}

/* Read `c` until `want` BROADCAST bodies have arrived, appending them. */
static void read_broadcasts(client *c, int want, char *bodies, size_t cap) {
    for (int i = 0, got = 0; i < 40 && got < want; i++) {
        ocw_header hdr;
        ocw_rbuf p;
        CHECK(read_frame(c, &hdr, &p) == 0);
        if (hdr.msg_type != OCW_MSG_BROADCAST) continue;
        ocw_broadcast b;
        CHECK(ocw_decode_broadcast(&p, &b) == OCW_OK);
        size_t n = strlen(bodies);
        snprintf(bodies + n, cap - n, "%.*s\n", (int)b.body.len, (const char *)b.body.ptr);
        got++;
    }
}

static void test_voice_input_vertical(void) {
    client a, b;
    CHECK(seam_open(&a) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(seam_open(&b) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ub = 0;
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);

    char text[256];
    uint64_t mid = 99;
    uint16_t code = 0;

    /* Offered at auth, with the cap a client cuts speech inside. */
    CHECK(g_auth_stt == 1 && g_auth_stt_max_ms == 30000);

    /* Push to talk: the words come back to the speaker only, with a spoken
     * "at bob" turned into a mention, and nothing is posted. */
    stt_send(&a, 1, OCW_STT_MODE_PTT, OCD_DEFAULT_CHANNEL, 0, 0x61, 16000, 1, 5);
    CHECK(stt_await(&a, 1, text, sizeof text, &mid, &code, NULL, 0) == 1);
    CHECK(strcmp(text, "segment 5 @bob") == 0 && mid == 0);   /* contract: the test's own input, echoed */

    /* Free talk: two segments sent back to back are posted by the daemon, as
     * alice, in order; everyone gets them as ordinary BROADCASTs and alice's
     * segments close with the message ids. No SEND came from the client. */
    char a_bodies[512] = "", b_bodies[512] = "";
    uint64_t m1 = 0, m2 = 0;
    stt_send(&a, 2, OCW_STT_MODE_FREE, OCD_DEFAULT_CHANNEL, 0, 0x62, 8000, 1, 7);
    stt_send(&a, 3, OCW_STT_MODE_FREE, OCD_DEFAULT_CHANNEL, 0, 0x63, 8000, 1, 8);
    CHECK(stt_await(&a, 2, text, sizeof text, &m1, &code, a_bodies, sizeof a_bodies) == 1);
    CHECK(strcmp(text, "segment 7 @bob") == 0 && m1 != 0);   /* contract: the test's own input, echoed */
    CHECK(stt_await(&a, 3, text, sizeof text, &m2, &code, a_bodies, sizeof a_bodies) == 1);
    CHECK(strcmp(text, "segment 8 @bob") == 0 && m2 > m1);   /* contract: the test's own input, echoed */
    read_broadcasts(&b, 2, b_bodies, sizeof b_bodies);
    CHECK(strcmp(b_bodies, "segment 7 @bob\nsegment 8 @bob\n") == 0);   /* contract: the test's own input, echoed */

    /* The same token again is the same message, not a second one: a retried
     * segment posts once, exactly as a retried SEND does. */
    uint64_t m3 = 0;
    stt_send(&a, 4, OCW_STT_MODE_FREE, OCD_DEFAULT_CHANNEL, 0, 0x62, 8000, 1, 7);
    CHECK(stt_await(&a, 4, text, sizeof text, &m3, &code, NULL, 0) == 1);
    CHECK(m3 == m1);

    /* Nothing heard: answered with no text and no message. */
    stt_send(&a, 5, OCW_STT_MODE_FREE, OCD_DEFAULT_CHANNEL, 0, 0x65, 4000, 2, 0);
    CHECK(stt_await(&a, 5, text, sizeof text, &mid, &code, NULL, 0) == 1);
    CHECK(text[0] == 0 && mid == 0);

    /* Recognition failing is a refusal of that segment, not of the connection. */
    stt_send(&a, 6, OCW_STT_MODE_PTT, OCD_DEFAULT_CHANNEL, 0, 0x66, 4000, 3, 0);
    CHECK(stt_await(&a, 6, NULL, 0, NULL, &code, NULL, 0) == 0 && code == OCW_ERR_STT_UNAVAILABLE);

    /* Over the cap: refused at BEGIN, before any audio. */
    {
        uint8_t buf[128];
        ocw_wbuf w;
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_stt_begin sb = { 7, OCW_STT_MODE_PTT, OCD_DEFAULT_CHANNEL, 0, {0}, 31u * OCW_STT_RATE };
        CHECK(ocw_encode_stt_begin(&w, OCW_PROTOCOL_VERSION, &sb) == OCW_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
        CHECK(stt_await(&a, 7, NULL, 0, NULL, &code, NULL, 0) == 0 && code == OCW_ERR_SEGMENT_TOO_LONG);
    }

    /* A chunk out of order voids the segment. */
    {
        uint8_t buf[128];
        ocw_wbuf w;
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_stt_begin sb = { 8, OCW_STT_MODE_PTT, OCD_DEFAULT_CHANNEL, 0, {0}, 100 };
        CHECK(ocw_encode_stt_begin(&w, OCW_PROTOCOL_VERSION, &sb) == OCW_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
        uint8_t two[4] = {0};
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_stt_chunk ch = { 8, 1, { two, sizeof two } };
        CHECK(ocw_encode_stt_chunk(&w, OCW_PROTOCOL_VERSION, &ch) == OCW_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
        CHECK(stt_await(&a, 8, NULL, 0, NULL, &code, NULL, 0) == 0 && code == OCW_ERR_TRANSFER_PROTOCOL);
    }

    /* Free talk into a private channel bob is not in: refused before it is
     * recognized, as a SEND there would be. */
    {
        uint8_t buf[256];
        ocw_wbuf w;
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_create_channel cc = { ocw_slice_str("hushed"), 0, {0}, {0} };
        CHECK(ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &cc) == OCW_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
        ocw_header hdr;
        ocw_rbuf p;
        CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_CHANNEL_INFO);
        ocw_channel_info ci;
        CHECK(ocw_decode_channel_info(&p, &ci) == OCW_OK);
        stt_send(&b, 9, OCW_STT_MODE_FREE, ci.channel_id, 0, 0x69, 4000, 1, 1);
        CHECK(stt_await(&b, 9, NULL, 0, NULL, &code, NULL, 0) == 0 && code == OCW_ERR_NOT_A_MEMBER);
    }

    /* Free talk into an archived channel: refused as a SEND there is (REQ-035). */
    {
        uint8_t buf[256];
        ocw_wbuf w;
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_create_channel cc = { ocw_slice_str("stilled"), 1, {0}, {0} };
        CHECK(ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &cc) == OCW_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
        ocw_header hdr;
        ocw_rbuf p;
        CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_CHANNEL_INFO);
        ocw_channel_info ci;
        CHECK(ocw_decode_channel_info(&p, &ci) == OCW_OK);
        uint64_t stilled = ci.channel_id;
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_update_channel uc = { stilled, OCW_CHUP_ARCHIVE, ocw_slice_str("") };
        CHECK(ocw_encode_update_channel(&w, OCW_PROTOCOL_VERSION, &uc) == OCW_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
        int archived = 0;                      /* committed before anything is spoken there */
        for (int i = 0; i < 20 && !archived; i++) {
            CHECK(read_frame(&a, &hdr, &p) == 0);
            if (hdr.msg_type != OCW_MSG_CHANNEL_INFO) continue;
            CHECK(ocw_decode_channel_info(&p, &ci) == OCW_OK);
            archived = ci.channel_id == stilled && ci.archived;
        }
        CHECK(archived);
        stt_send(&a, 10, OCW_STT_MODE_FREE, stilled, 0, 0x6A, 4000, 1, 1);
        CHECK(stt_await(&a, 10, NULL, 0, NULL, &code, NULL, 0) == 0 && code == OCW_ERR_CHANNEL_ARCHIVED);
    }

    /* A speaker who leaves takes what they said with them: a segment still being
     * heard when its connection closes is never posted. The worker hears in
     * order, so had it been posted it would reach bob before the next one. */
    {
        client c;
        CHECK(seam_open(&c) == 0);
        CHECK(do_handshake(&c) == 0);
        uint64_t uc = 0;
        CHECK(do_auth(&c, "alice", "pw-alice", &uc) == 0);
        g_stt_slow_in = 0;
        g_stt_closed_while_heard = 0;
        g_stt_leaver = &c;                     /* closed while its segment is heard */
        stt_send(&c, 11, OCW_STT_MODE_FREE, OCD_DEFAULT_CHANNEL, 0, 0x6B, 4000, 4, 1);
        ocd_netloop_seam_work(g_d->t);
        g_stt_leaver = NULL;
        CHECK(g_stt_slow_in);                  /* being heard */
        CHECK(g_stt_closed_while_heard);       /* the close is seen while it is heard */
        char bodies[256] = "";
        stt_send(&a, 12, OCW_STT_MODE_FREE, OCD_DEFAULT_CHANNEL, 0, 0x6C, 4000, 1, 12);
        CHECK(stt_await(&a, 12, text, sizeof text, &mid, &code, NULL, 0) == 1 && mid != 0);
        read_broadcasts(&b, 1, bodies, sizeof bodies);
        CHECK(strcmp(bodies, "segment 12 @bob\n") == 0);   /* contract: the stub's words, its mention rendered */
    }

    client_close(&a);
    client_close(&b);
}

/* Four segments may wait at once (REQ-300): with the recognizer not yet run, a
 * fifth is refused, and the four are answered. */
static void test_voice_input_waiting(void) {
    client a;
    uint64_t ua = 0;
    char text[256];
    uint16_t code = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0);
    CHECK(do_auth(&a, "carol", "pw", &ua) == 0);
    for (uint32_t i = 1; i <= 5; i++) stt_send(&a, 200 + i, OCW_STT_MODE_PTT, 0, 0, (uint8_t)(0x80 + i), 1600, 1, (int16_t)i);
    CHECK(stt_await(&a, 205, NULL, 0, NULL, &code, NULL, 0) == 0 && code == OCW_ERR_STT_UNAVAILABLE);
    for (uint32_t i = 1; i <= 4; i++) CHECK(stt_await(&a, 200 + i, text, sizeof text, NULL, &code, NULL, 0) == 1);
    client_close(&a);
}

/* OCD_STT_SEGS_PER_MIN: segments one connection may send a minute. The window
 * opens at a connection's first segment, so a fresh one sending one more than
 * the limit meets it within the minute whatever the clock says. */
static void test_voice_input_rate(void) {
    client a;
    CHECK(seam_open(&a) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "carol", "pw", &ua) == 0);
    uint16_t code = 0;
    char text[64];
    for (uint32_t i = 0; i < 60; i++) {
        stt_send(&a, 100 + i, OCW_STT_MODE_PTT, OCD_DEFAULT_CHANNEL, 0, 0x70, 1, 2, 0);
        CHECK(stt_await(&a, 100 + i, text, sizeof text, NULL, &code, NULL, 0) == 1);
    }
    stt_send(&a, 160, OCW_STT_MODE_PTT, OCD_DEFAULT_CHANNEL, 0, 0x70, 1, 2, 0);
    CHECK(stt_await(&a, 160, NULL, 0, NULL, &code, NULL, 0) == 0 && code == OCW_ERR_STT_UNAVAILABLE);
    client_close(&a);
}

/* --- the sign-in pages (AUTH.md §8.10) ---------------------------------------- */


/* The token a sign-in's 303 carries to the callback, into `tok`. 1 if there. */
static int token_of(const char *resp, char *tok, size_t cap) {
    const char *l = strstr(resp, "\r\nLocation: http://127.0.0.1:5/cb?token=");   /* contract: HTTP */
    if (!l) return 0;
    l += strlen("\r\nLocation: http://127.0.0.1:5/cb?token=");
    size_t n = strcspn(l, "\r\n");
    if (n == 0 || n >= cap) return 0;
    memcpy(tok, l, n); tok[n] = '\0';
    return 1;
}

/* That the daemon closes `c`: 1 once its stream ends, frames on the way
 * skipped. That a connection stays open is peer_open's. */
static int peer_closed(client *c) {
    if (!c->d || !c->d->t) return -1;
    ocd_netloop_seam_pump(c->d->t);
    return ocd_netloop_seam_is_open(c->d->t, c->id) ? 0 : 1;
}

/* A person deactivates their own account (REQ-033): every connection of
 * theirs is dropped, this one among them, as a removal drops them, and signing
 * in again is refused. On a daemon of its own, so the suite's accounts stay. */
static void test_deactivate_self_wire(void) {
    daemon_t own;
    CHECK(own_begin(&own, "itest_deactivate.db") == 0);
    ocd_dbwriter *dbw = own.dbw;
    if (!dbw) { own_end(&own); return; }
    CHECK(ocd_dbwriter_register_local(dbw, "olive", "pw-olive", OCW_ROLE_OWNER, PW_KIB) != 0);
    CHECK(ocd_dbwriter_register_local(dbw, "dana", "pw-dana", OCW_ROLE_MEMBER, PW_KIB) != 0);
    client a, b;
    uint64_t ua = 0, ub = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "dana", "pw-dana", &ua) == 0);
    CHECK(seam_open(&b) == 0 && do_handshake(&b) == 0 && do_auth(&b, "dana", "pw-dana", &ub) == 0);
    uint8_t buf[16]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_deactivate_self(&w, OCW_PROTOCOL_VERSION) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(peer_closed(&a) == 1);
    CHECK(peer_closed(&b) == 1);   /* her other device too */
    client_close(&a);
    client_close(&b);
    client c2;
    uint64_t uc = 0;
    CHECK(seam_open(&c2) == 0 && do_handshake(&c2) == 0);
    CHECK(do_auth_page(&c2, "dana", "pw-dana", &uc) != 0);   /* refused, by the page that checks her password */
    client_close(&c2);
    db_unlink("itest_deactivate.db");
    own_end(&own);
}

/* How many sessions the signed-in `c` sees, or -1; `current` how many of them
 * it is told are its own. */
static int session_count_of(client *c, int *current) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    if (ocw_encode_list_sessions(&w, OCW_PROTOCOL_VERSION) != OCW_OK || send_frame(c, buf, w.len) != 0)
        return -1;
    ocw_header hdr; ocw_rbuf p;
    for (int i = 0; i < 16; i++) {
        if (read_frame(c, &hdr, &p) != 0) return -1;
        if (hdr.msg_type != OCW_MSG_SESSION_LIST) continue;
        ocw_session_entry e[OCW_MAX_SESSIONS]; uint16_t n = 0;
        if (ocw_decode_session_list(&p, e, OCW_MAX_SESSIONS, &n) != OCW_OK) return -1;
        if (current) { *current = 0; for (uint16_t k = 0; k < n; k++) *current += e[k].current; }
        return (int)n;
    }
    return -1;
}

/* Whether the daemon kept the signed-in `c`: it answers a request on it. The
 * daemon handles a connection's frames in order, after whatever closed or kept
 * it, so the answer is proof without waiting out a timeout. */
static int peer_open(client *c) { return session_count_of(c, NULL) >= 0; }

/* Opened through the seam and signed in as `user`: 0, or -1. */
static int seam_signed_in(client *c, const char *user, const char *pw) {
    uint64_t uid = 0;
    return seam_open(c) == 0 && do_handshake(c) == 0 && do_auth(c, user, pw, &uid) == 0 ? 0 : -1;
}
/* The same through the page, the password checked (do_auth_page). */
static int signed_in_page(client *c, const char *user, const char *pw) {
    uint64_t uid = 0;
    return seam_open(c) == 0 && do_handshake(c) == 0 && do_auth_page(c, user, pw, &uid) == 0 ? 0 : -1;
}

/* An administrator's reset over the wire (AUTH.md §2): an owner gets the link's
 * token for a member's account; a member gets no link for anybody. */
static void test_reset_frame(void) {
    daemon_t own;
    CHECK(own_fresh(&own, "itest_reset.db") == 0);
    uint64_t ned = own.dbw ? ocd_dbwriter_register_local(own.dbw, "ned", "pw-ned", OCW_ROLE_MEMBER, PW_KIB) : 0;
    CHECK(ned != 0);
    client a, b;
    uint64_t alice = 0, carol = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &alice) == 0);
    CHECK(seam_open(&b) == 0 && do_handshake(&b) == 0 && do_auth(&b, "carol", "pw", &carol) == 0);
    for (int k = 0; k < 2; k++) {
        client *c = k ? &b : &a;
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_reset_credential rc = { k ? alice : carol, 0 };
        CHECK(ocw_encode_reset_credential(&w, OCW_PROTOCOL_VERSION, &rc) == OCW_OK && send_frame(c, buf, w.len) == 0);
        ocw_header hdr; ocw_rbuf p; int got = 0;
        for (int i = 0; i < 16 && !got; i++) {
            if (read_frame(c, &hdr, &p) != 0) break;
            if (!k && hdr.msg_type == OCW_MSG_CREDENTIAL_RESET) {
                ocw_credential_reset cr;
                CHECK(ocw_decode_credential_reset(&p, &cr) == OCW_OK && cr.user_id == carol && cr.token.len == 64);
                got = 1;
            } else if (k && hdr.msg_type == OCW_MSG_ERROR) {
                ocw_error e;
                CHECK(ocw_decode_error(&p, &e) == OCW_OK && e.code == OCW_ERR_FORBIDDEN);
                got = 1;
            }
        }
        CHECK(got);
    }
    /* Removed, then brought back (REQ-033): the roster says so, and the owner
     * gets the link that gives them a password again. */
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_remove_user ru = { ned };
    CHECK(ocw_encode_remove_user(&w, OCW_PROTOCOL_VERSION, &ru) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_enable_user eu = { ned };
    CHECK(ocw_encode_enable_user(&w, OCW_PROTOCOL_VERSION, &eu) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    int removed = 0, back = 0, link = 0;
    ocw_header hdr; ocw_rbuf p;
    for (int i = 0; i < 24 && !link; i++) {
        if (read_frame(&a, &hdr, &p) != 0) break;
        if (hdr.msg_type == OCW_MSG_USER_UPDATED) {
            ocw_user_updated u;
            if (ocw_decode_user_updated(&p, &u) == OCW_OK && u.user_id == ned) { if (u.disabled) removed = 1; else back = 1; }
        } else if (hdr.msg_type == OCW_MSG_CREDENTIAL_RESET) {
            ocw_credential_reset cr;
            link = ocw_decode_credential_reset(&p, &cr) == OCW_OK && cr.user_id == ned && cr.token.len == 64;
        }
    }
    CHECK(removed && back && link);
    client_close(&a); client_close(&b);
    own_end(&own);
}

/* The ids of the sessions the signed-in `c` sees, and which is its own. */
static int session_list_read(client *c, uint64_t *ids, int cap, int *mine) {
    ocw_header hdr; ocw_rbuf p;
    for (int i = 0; i < 16; i++) {
        if (read_frame(c, &hdr, &p) != 0) return -1;
        if (hdr.msg_type != OCW_MSG_SESSION_LIST) continue;
        ocw_session_entry e[OCW_MAX_SESSIONS]; uint16_t n = 0;
        if (ocw_decode_session_list(&p, e, OCW_MAX_SESSIONS, &n) != OCW_OK) return -1;
        for (uint16_t k = 0; k < n && k < cap; k++) { ids[k] = e[k].session_id; if (e[k].current) *mine = k; }
        return n;
    }
    return -1;
}

static int session_ids(client *c, uint64_t *ids, int cap, int *mine) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    if (ocw_encode_list_sessions(&w, OCW_PROTOCOL_VERSION) != OCW_OK || send_frame(c, buf, w.len) != 0) return -1;
    return session_list_read(c, ids, cap, mine);
}

/* How many of sid's sessions have a last_seen_ms written since it was set to 1. */
static int sid_sessions_seen(sqlite3 *db) {
    int n = 0;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM sessions WHERE last_seen_ms > 1 AND "
                           "user_id=(SELECT id FROM users WHERE subject='local:sid');", -1, &st, NULL);
    if (st && sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    return n;
}

/* GET_PROFILE over the wire: my own, asked as 0, comes back whole, the phone
 * with it; someone else asking for mine gets the same. Answered to
 * the asking connection only. */
static void main_db_exec(const char *sql);         /* below */

/* What keeps the daemon busy (activity.h), from the loop's side: a signed-in
 * client while it is connected, and not before it signs in; a request on the
 * TLS port for a minute, and not a probe of the health port; and a scheduled
 * message, which is not busy but is when it next wakes. */
static void test_activity_counts(void) {
    ocd_activity_snap s;
    ocd_activity_start(OCD_DEPLOY_MANAGED);
    client a;
    uint64_t ua = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0);
    ocd_activity_snapshot(&s);
    CHECK(s.idle && s.busy[OCD_BUSY_SESSIONS] == 0);                 /* connected, not signed in */
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    ocd_activity_snapshot(&s);
    CHECK(!s.idle && s.busy[OCD_BUSY_SESSIONS] == 1 && s.idle_since_ms == 0);
    client_close(&a);
    ocd_netloop_seam_pump(g_d->t);
    ocd_activity_snapshot(&s);
    CHECK(s.idle && s.busy[OCD_BUSY_SESSIONS] == 0);

    /* The health port's probe: no use of the workspace. */
    uint64_t hid = ocd_netloop_seam_open_http(g_d->t, "127.0.0.1", 1);
    static const char PROBE[] = "GET /healthz HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    CHECK(hid != 0 && ocd_netloop_seam_feed_to(g_d->t, hid, (const uint8_t *)PROBE, sizeof PROBE - 1) == 0);
    ocd_netloop_seam_pump(g_d->t);
    ocd_netloop_seam_hangup(g_d->t, hid);
    ocd_activity_snapshot(&s);
    CHECK(s.idle && s.busy[OCD_BUSY_REQUESTS] == 0);
    /* A request on the TLS port: busy for the next minute. */
    client h;
    char resp[512];
    static const char REQ[] = "POST /webhook/nope HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
                              "Content-Length: 2\r\nConnection: close\r\n\r\n{}";
    CHECK(http_seam_open(&h) == 0 && send_frame(&h, (const uint8_t *)REQ, sizeof REQ - 1) == 0);
    seam_work(g_d);
    http_read_response(&h, resp, sizeof resp);
    client_close(&h);
    ocd_activity_snapshot(&s);
    CHECK(!s.idle && s.busy[OCD_BUSY_REQUESTS] == 1);
    ocs_clock_advance(OCD_ACTIVITY_REQUEST_WINDOW_MS);
    ocd_activity_snapshot(&s);
    CHECK(s.idle && s.busy[OCD_BUSY_REQUESTS] == 0);

    /* A message scheduled for an hour on: the next wake, not busy. */
    uint64_t at = ocs_clock_wall_ms() + 3600000ull;
    char sql[256];
    snprintf(sql, sizeof sql, "INSERT INTO scheduled_messages(user_id, body, send_at_ms, created_ms) "
                              "VALUES(%llu, 'activity', %llu, %llu);", (unsigned long long)ua,
             (unsigned long long)at, (unsigned long long)ocs_clock_wall_ms());
    main_db_exec(sql);
    pass_ms(ocd_config_get()->sched_tick_ms + 1);
    seam_work(g_d);
    ocd_activity_snapshot(&s);
    CHECK(s.idle && s.next_wake_ms == at);
    main_db_exec("DELETE FROM scheduled_messages WHERE body='activity';");
    pass_ms(ocd_config_get()->sched_tick_ms + 1);
    seam_work(g_d);
    ocd_activity_snapshot(&s);
    CHECK(s.next_wake_ms != at);
    ocd_activity_start(OCD_DEPLOY_SELF_HOSTED);
}

static void test_get_profile(void) {
    client a, s;
    uint64_t ua = 0, us = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 &&
          do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(seam_open(&s) == 0 && do_handshake(&s) == 0 &&
          do_auth(&s, "sid", "pw-sid", &us) == 0);
    uint8_t buf[512]; ocw_wbuf w; ocw_header h; ocw_rbuf p;
    ocw_set_profile sp;
    memset(&sp, 0, sizeof sp);
    sp.full_name = ocw_slice_str("Alice Liddell");
    sp.phone = ocw_slice_str("+1 555 0100");
    sp.timezone = ocw_slice_str("Europe/London");
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_set_profile(&w, OCW_PROTOCOL_VERSION, &sp) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_PROFILE_INFO, &h, &p) == 0);          /* the save's own answer */

    ocw_get_profile gp = { 0 };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_get_profile(&w, OCW_PROTOCOL_VERSION, &gp) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    ocw_profile_info pi;
    CHECK(read_type(&a, OCW_MSG_PROFILE_INFO, &h, &p) == 0 && ocw_decode_profile_info(&p, &pi) == OCW_OK);
    CHECK(pi.user_id == ua && pi.phone.len == 11 && memcmp(pi.phone.ptr, "+1 555 0100", 11) == 0);
    CHECK(pi.timezone.len == 13 && memcmp(pi.timezone.ptr, "Europe/London", 13) == 0);

    gp.user_id = ua;
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_get_profile(&w, OCW_PROTOCOL_VERSION, &gp) == OCW_OK && send_frame(&s, buf, w.len) == 0);
    CHECK(read_type(&s, OCW_MSG_PROFILE_INFO, &h, &p) == 0 && ocw_decode_profile_info(&p, &pi) == OCW_OK);
    CHECK(pi.user_id == ua && pi.phone.len == 11 && memcmp(pi.phone.ptr, "+1 555 0100", 11) == 0);
    CHECK(pi.full_name.len == 13 && memcmp(pi.full_name.ptr, "Alice Liddell", 13) == 0);
    client_close(&s);
    client_close(&a);
}

/* A message folded away (SET_COLLAPSED) is told to every connection of the
 * person who folded it -- the one that asked and their other device -- and to
 * nobody else; opening it is told the same way. */
static void test_collapsed_sync(void) {
    client a1, a2, other;
    uint64_t ua = 0, uo = 0;
    CHECK(seam_open(&a1) == 0 && do_handshake(&a1) == 0 && do_auth(&a1, "sid", "pw-sid", &ua) == 0);
    CHECK(seam_open(&a2) == 0 && do_handshake(&a2) == 0 && do_auth(&a2, "sid", "pw-sid", &ua) == 0);
    CHECK(seam_open(&other) == 0 && do_handshake(&other) == 0 &&
          do_auth(&other, "alice", "pw-alice", &uo) == 0);
    uint8_t idem[OCW_IDEM_SIZE]; memset(idem, 0x6D, sizeof idem);
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send sd = {0}; sd.channel_id = 1; memcpy(sd.idem, idem, OCW_IDEM_SIZE);
    sd.body = ocw_slice_str("a long log to fold");
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &sd) == OCW_OK && send_frame(&a1, buf, w.len) == 0);
    ocw_header h; ocw_rbuf p;
    CHECK(read_type(&a1, OCW_MSG_SEND_ACK, &h, &p) == 0);
    ocw_send_ack ack; CHECK(ocw_decode_send_ack(&p, &ack) == OCW_OK);

    for (int on = 1; on >= 0; on--) {
        ocw_set_collapsed sc = { ack.message_id, (uint8_t)on }, got;
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_set_collapsed(&w, OCW_PROTOCOL_VERSION, &sc) == OCW_OK && send_frame(&a1, buf, w.len) == 0);
        CHECK(read_type(&a1, OCW_MSG_COLLAPSED_UPDATED, &h, &p) == 0 && ocw_decode_set_collapsed(&p, &got) == OCW_OK);
        CHECK(got.message_id == ack.message_id && got.on == on);
        CHECK(read_type(&a2, OCW_MSG_COLLAPSED_UPDATED, &h, &p) == 0 && ocw_decode_set_collapsed(&p, &got) == OCW_OK);
        CHECK(got.message_id == ack.message_id && got.on == on);
    }
    /* alice heard the message, and nothing of its folding: her next frame,
     * asked for now, is the answer to her own question. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_list_saved(&w, OCW_PROTOCOL_VERSION) == OCW_OK && send_frame(&other, buf, w.len) == 0);
    int heard = 0;
    for (;;) {
        if (read_frame(&other, &h, &p) != 0) break;
        if (h.msg_type == OCW_MSG_COLLAPSED_UPDATED) heard = 1;
        if (h.msg_type == OCW_MSG_SAVED) break;
    }
    CHECK(!heard);
    client_close(&other); client_close(&a2); client_close(&a1);
}

/* A message moved (REQ-053) is told to the readers of both channels, each of
 * them once: here Sid's message goes from the open channel to a private one of
 * Alice's, so Sid hears it leave and Alice, in both, hears it one time. */
static void test_move_message_live(void) {
    daemon_t own;
    CHECK(own_fresh(&own, "itest_move.db") == 0);
    if (own.dbw) CHECK(ocd_dbwriter_register_local(own.dbw, "sid", "pw-sid", OCW_ROLE_MEMBER, PW_KIB) != 0);
    client a, b;
    uint64_t ua = 0, ub = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(seam_open(&b) == 0 && do_handshake(&b) == 0 && do_auth(&b, "sid", "pw-sid", &ub) == 0);
    uint8_t buf[256]; ocw_wbuf w; ocw_header h; ocw_rbuf p;

    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_channel cch = { ocw_slice_str("move-room"), 0, {0}, {0} };
    CHECK(ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &cch) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &h, &p) == 0);
    ocw_channel_info info; CHECK(ocw_decode_channel_info(&p, &info) == OCW_OK);
    uint64_t room = info.channel_id;

    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send sd = {0}; sd.channel_id = 1; memset(sd.idem, 0x7A, OCW_IDEM_SIZE);
    sd.body = ocw_slice_str("this belongs in move-room");
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &sd) == OCW_OK && send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_SEND_ACK, &h, &p) == 0);
    ocw_send_ack ack; CHECK(ocw_decode_send_ack(&p, &ack) == OCW_OK);

    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_move_message mm = { ack.message_id, room, 0, 1 };
    CHECK(ocw_encode_move_message(&w, OCW_PROTOCOL_VERSION, &mm) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    ocw_message_moved got;
    CHECK(read_type(&a, OCW_MSG_MESSAGE_MOVED, &h, &p) == 0 && ocw_decode_message_moved(&p, &got) == OCW_OK);
    CHECK(got.message_id == ack.message_id && got.from_channel == 1 && got.to_channel == room &&
          got.to_parent == 0 && got.count == 1);
    CHECK(read_type(&b, OCW_MSG_MESSAGE_MOVED, &h, &p) == 0 && ocw_decode_message_moved(&p, &got) == OCW_OK);
    CHECK(got.message_id == ack.message_id && got.to_channel == room);
    /* Alice heard it once: her next frames, up to the answer to a question
     * asked now, hold no second one. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_list_saved(&w, OCW_PROTOCOL_VERSION) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    int again = 0;
    for (;;) {
        if (read_frame(&a, &h, &p) != 0) break;
        if (h.msg_type == OCW_MSG_MESSAGE_MOVED) again = 1;
        if (h.msg_type == OCW_MSG_SAVED) break;
    }
    CHECK(!again);
    /* Sid may not move it back: it is in a channel he cannot post in. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_move_message back = { ack.message_id, 1, 0, 0 };
    CHECK(ocw_encode_move_message(&w, OCW_PROTOCOL_VERSION, &back) == OCW_OK && send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_ERROR, &h, &p) == 0);
    ocw_error er; CHECK(ocw_decode_error(&p, &er) == OCW_OK && er.code == OCW_ERR_UNKNOWN_MESSAGE);
    client_close(&b); client_close(&a);
    own_end(&own);
}

/* One device signed out on its own (REQ-182): its connection closes, the list
 * comes back without it, the asker's own goes on, and a session id that is not
 * the asker's does nothing. Sessions in use have last_seen_ms written in
 * batches; one not in use is left alone (REQ-181). */
static void test_revoke_one_session(void) {
    client a, b;
    CHECK(seam_signed_in(&a, "sid", "pw-sid") == 0);
    CHECK(seam_signed_in(&b, "sid", "pw-sid") == 0);
    uint64_t ids[8]; int mine = -1;
    CHECK(session_ids(&a, ids, 8, &mine) == 2 && mine >= 0);
    uint64_t other = ids[mine == 0 ? 1 : 0];
    /* Another user's real session, named by its id: untouched. */
    client al;
    uint64_t alids[8]; int almine = -1;
    CHECK(seam_signed_in(&al, "alice", "pw-alice") == 0);
    CHECK(session_ids(&al, alids, 8, &almine) >= 1 && almine >= 0);
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_revoke_session rs = { alids[almine] };   /* alice's, not sid's */
    CHECK(ocw_encode_revoke_session(&w, OCW_PROTOCOL_VERSION, &rs) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(session_list_read(&a, ids, 8, &mine) == 2);     /* the answer: the list, both still there */
    CHECK(peer_open(&b));
    CHECK(peer_open(&al));
    int almine2 = -1;
    CHECK(session_ids(&al, alids, 8, &almine2) >= 1 && almine2 >= 0);   /* her row is still there */
    client_close(&al);
    ocw_wbuf_init(&w, buf, sizeof buf);
    rs.session_id = other;
    CHECK(ocw_encode_revoke_session(&w, OCW_PROTOCOL_VERSION, &rs) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(peer_closed(&b) == 1);
    CHECK(session_list_read(&a, ids, 8, &mine) == 1 && mine == 0);
    client_close(&b);

    /* In use: last_seen_ms moves once the interval is up; idle: it stays. The
     * interval passes on the held clock, advanced past it and past the loop's
     * once-a-second look, which the next turn's sweeps then make. */
    ocd_netloop_set_seen_ms(300);
    client idle;
    CHECK(seam_signed_in(&idle, "sid", "pw-sid") == 0);
    sqlite3 *db = NULL;
    CHECK(sqlite3_open(tpath("itest_netloop.db"), &db) == SQLITE_OK);
    sqlite3_busy_timeout(db, 5000);
    CHECK(sqlite3_exec(db, "UPDATE sessions SET last_seen_ms=1 WHERE user_id=(SELECT id FROM users WHERE subject='local:sid');",
                       NULL, NULL, NULL) == SQLITE_OK);
    ocs_clock_advance(1000);                            /* the 300 ms interval is up */
    CHECK(session_ids(&a, ids, 8, &mine) == 2);         /* a frame: a is in use */
    tick();
    CHECK(sid_sessions_seen(db) >= 1);
    CHECK(sid_sessions_seen(db) == 1);                   /* a's, and not the idle one's */
    sqlite3_close(db);
    ocd_netloop_set_seen_ms(0);
    client_close(&a); client_close(&idle);
}

/* A device token is checked on the wire: one no device issues -- too long, with
 * a quote or a NUL -- is refused rather than cut short or stored (ARCH-85). */
static void test_device_token_wire(void) {
    client a;
    CHECK(seam_signed_in(&a, "carol", "pw") == 0);
    static char big[OCW_DEVICE_TOKEN_MAX + 64];
    memset(big, 'a', sizeof big - 1);
    big[sizeof big - 1] = '\0';
    /* A NUL inside would otherwise store the token cut short at it. */
    ocw_slice toks[4] = { ocw_slice_str(big), ocw_slice_str("tok\"carol"), { (const uint8_t *)"tok\0carol", 9 },
                         ocw_slice_str("tok-carol") };
    for (int i = 0; i < 4; i++) {
        uint8_t buf[OCW_DEVICE_TOKEN_MAX + 256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_register_device_token rd = { OCW_PUSH_FCM, toks[i] };
        CHECK(ocw_encode_register_device_token(&w, OCW_PROTOCOL_VERSION, &rd) == OCW_OK &&
              send_frame(&a, buf, w.len) == 0);
        ocw_header hdr; ocw_rbuf p; int got = -1;
        for (int k = 0; k < 16 && got < 0; k++) {
            if (read_frame(&a, &hdr, &p) != 0) break;
            if (hdr.msg_type != OCW_MSG_DEVICE_TOKEN_ACK) continue;
            ocw_device_token_ack ack;
            got = ocw_decode_device_token_ack(&p, &ack) == OCW_OK ? ack.ok : -1;
        }
        CHECK(got == (i == 3));
    }
    client_close(&a);
}

/* A connection that has not signed in is let go (REQ-191): a failed AUTH ends
 * it, and one that never signs in -- or never says HELLO -- is closed once its
 * time is up, while a signed-in one is kept. */
static void test_unauthed_closed(void) {
    client a;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0);
    {   /* a token the daemon's page never issued */
        uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_auth au = { OCW_AUTH_OIDC, ocw_slice_str("local"), ocw_slice_str("eyJ.not.issued"), ocw_slice_str("v"), { NULL, 0 } };
        CHECK(ocw_encode_auth(&w, OCW_PROTOCOL_VERSION, &au) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    }
    CHECK(peer_closed(&a) == 1);
    client_close(&a);

    /* One that never signs in, or never says HELLO, is closed once its time has
     * passed on the held clock and the loop's sweep has looked. */
    const int unauthed_ms = 4000;
    ocd_netloop_set_unauthed_ms(unauthed_ms);
    client idle, quiet, in;
    CHECK(seam_open(&idle) == 0 && do_handshake(&idle) == 0);
    CHECK(seam_open(&quiet) == 0);                 /* through its handshake, then nothing */
    int in_ok = seam_signed_in(&in, "carol", "pw") == 0;
    CHECK(in_ok);
    pass_ms(unauthed_ms);
    CHECK(peer_closed(&idle) == 1);
    CHECK(peer_closed(&quiet) == 1);
    CHECK(in_ok && peer_open(&in));
    ocd_netloop_set_unauthed_ms(0);
    client_close(&idle); client_close(&quiet);
    if (in_ok) client_close(&in);
}

/* Revoking a user's sessions closes their other live connections, which are
 * authenticated in memory and would otherwise carry on (REQ-182): a password
 * change on the page signs every device out (the page is no session, so none
 * is the changer's), signing out everywhere keeps none, and signing out this
 * device leaves the others alone. */
static void test_revoke_other_devices(void) {
    client a, b, c;
    CHECK(seam_signed_in(&a, "roy", "pw-roy") == 0);
    CHECK(seam_signed_in(&b, "roy", "pw-roy") == 0);
    CHECK(seam_signed_in(&c, "roy", "pw-roy") == 0);
    int cur = 0;
    CHECK(session_count_of(&a, &cur) == 3 && cur == 1);   /* a fresh sign-in knows its own */
    CHECK(change_password("roy", "pw-roy", "saffron-glacier-ember") == 0);
    CHECK(peer_closed(&a) == 1);
    CHECK(peer_closed(&b) == 1);
    CHECK(peer_closed(&c) == 1);
    client_close(&a); client_close(&b); client_close(&c);
    /* The old password is spent, the new one works. */
    CHECK(change_password("roy", "pw-roy", "pw-x") != 0);
    CHECK(signed_in_page(&a, "roy", "saffron-glacier-ember") == 0);   /* the page takes it */

    /* Signing out this device leaves the user's others signed in. */
    client d, e;
    uint8_t buf[256]; ocw_wbuf w;
    CHECK(seam_signed_in(&d, "roy", "saffron-glacier-ember") == 0);
    CHECK(seam_signed_in(&e, "roy", "saffron-glacier-ember") == 0);
    ocw_wbuf_init(&w, buf, sizeof buf);
    uint8_t none[OCW_SESSION_TOKEN_LEN] = {0};
    ocw_logout lo = { OCW_LOGOUT_THIS, { none, sizeof none } };
    CHECK(ocw_encode_logout(&w, OCW_PROTOCOL_VERSION, &lo) == OCW_OK && send_frame(&e, buf, w.len) == 0);
    CHECK(peer_closed(&e) == 1);
    CHECK(peer_open(&d) && peer_open(&a));
    client_close(&e);

    /* Signing out everywhere closes every connection the user has. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    lo.scope = OCW_LOGOUT_ALL;
    CHECK(ocw_encode_logout(&w, OCW_PROTOCOL_VERSION, &lo) == OCW_OK && send_frame(&d, buf, w.len) == 0);
    CHECK(peer_closed(&d) == 1);
    CHECK(peer_closed(&a) == 1);
    client_close(&a); client_close(&d);
}

/* Present a token on the AUTH path, as the client does after the browser: 0 and
 * the user on AUTH_OK, else the ERROR's code. */
static int token_auth(const char *tok, const char *verifier, uint64_t *uid) {
    client a;
    if (seam_open(&a) != 0 || do_handshake(&a) != 0) return -1;
    uint8_t buf[4096]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_auth au = { OCW_AUTH_OIDC, ocw_slice_str("local"), ocw_slice_str(tok), ocw_slice_str(verifier), { NULL, 0 } };
    int rc = -1;
    ocw_header hdr; ocw_rbuf p;
    if (ocw_encode_auth(&w, OCW_PROTOCOL_VERSION, &au) == OCW_OK && send_frame(&a, buf, w.len) == 0 &&
        read_frame_raw(&a, &hdr, &p) == 0) {
        if (hdr.msg_type == OCW_MSG_AUTH_OK) {
            ocw_auth_ok ok;
            if (ocw_decode_auth_ok(&p, &ok) == OCW_OK) { *uid = ok.user_id; rc = 0; }
        } else if (hdr.msg_type == OCW_MSG_ERROR) {
            ocw_error e;
            if (ocw_decode_error(&p, &e) == OCW_OK) rc = e.code;
        }
    }
    client_close(&a);
    return rc;
}

/* A sign-in on the pages, for `user`: the status, and the token if one came. */
static int web_signin(const char *user, const char *pw, const char *challenge,
                      char *tok, size_t cap, char *resp, size_t rcap) {
    char body[512];
    snprintf(body, sizeof body, "redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s&username=%s&password=%s",
             challenge, user, pw);
    int st = web_call("POST", "/signin", GOOD_ORIGIN, FORM, body, resp, rcap);
    if (tok) { tok[0] = '\0'; token_of(resp, tok, cap); }
    return st;
}

/* The text between `after` and the next `until` in `page`, or 0. */
/* The rule for a new password as a page carries it: its constant, escaped as
 * the page escapes it -- the words are checked through the constant, never
 * spelled out here. */
static const char *pw_rule_html(void) {
    static char out[512];
    size_t o = 0;
    if (!out[0]) ocd_html_escape(out, sizeof out, &o, OCD_PW_RULE_TEXT, strlen(OCD_PW_RULE_TEXT));
    return out;
}

static int between(const char *page, const char *after, const char *until, char *out, size_t cap) {
    const char *k = strstr(page, after);
    if (!k) return 0;
    k += strlen(after);
    const char *e = strstr(k, until);
    if (!e || (size_t)(e - k) >= cap) return 0;
    memcpy(out, k, (size_t)(e - k)); out[e - k] = '\0';
    return 1;
}

/* `src`, as a page at `path` names it, resolved to the path a browser asks for:
 * absolute as it is, else beside the page, each "../" one level up. */
static int page_ref(const char *path, const char *src, char *out, size_t cap) {
    if (src[0] == '/') return snprintf(out, cap, "%s", src) < (int)cap ? 0 : -1;
    char dir[256];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (!slash) return -1;
    slash[1] = '\0';
    while (strncmp(src, "../", 3) == 0) {
        src += 3;
        size_t n = strlen(dir);
        if (n > 1) { dir[n - 1] = '\0'; slash = strrchr(dir, '/'); slash[1] = '\0'; }
    }
    return snprintf(out, cap, "%s%s", dir, src) < (int)cap ? 0 : -1;
}

/* RFC 4648 base32 back to bytes, as an authenticator reads a typed key. */
static size_t base32_bytes(const char *in, uint8_t *out, size_t cap) {
    uint32_t buf = 0; int bits = 0; size_t n = 0;
    for (; *in; in++) {
        const char *A = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567", *p = strchr(A, *in);
        if (!p) return 0;
        buf = (buf << 5) | (uint32_t)(p - A); bits += 5;
        if (bits >= 8) { if (n == cap) return 0; out[n++] = (uint8_t)(buf >> (bits - 8)); bits -= 8; }
    }
    return n;
}

/* The ticket a step page carries, from its hidden field. */
static int ticket_of(const char *page, char *out, size_t cap) {
    const char *k = strstr(page, "name=\"ticket\" value=\"");   /* contract: the page's markup */
    if (!k) return 0;
    k += 21;
    const char *e = strchr(k, '"');
    if (!e || (size_t)(e - k) >= cap) return 0;
    memcpy(out, k, (size_t)(e - k)); out[e - k] = '\0';
    return 1;
}

/* The step's post: the status, and a sign-in's token if one came. */
static int web_verify(const char *ticket, const char *code,
                      char *tok, size_t cap, char *resp, size_t rcap) {
    char body[256];
    snprintf(body, sizeof body, "ticket=%s&code=%s", ticket, code);
    int st = web_call("POST", "/signin/verify", GOOD_ORIGIN, FORM, body, resp, rcap);
    if (tok) { tok[0] = '\0'; token_of(resp, tok, cap); }
    return st;
}

/* --- a fake OpenID provider, for direct connections (AUTH.md §8.5) -------- */

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/rsa.h>

/* The fake provider's address: plain HTTP to loopback, which the daemon's
 * client allows a test, and which the hook answers in place. */
#define IDP_BASE "http://127.0.0.1:7"

typedef struct {
    int      up;
    mbedtls_pk_context key;
    mbedtls_entropy_context ent;
    mbedtls_ctr_drbg_context rng;
    char     jwks[1024];
    /* The one sign-in under way: what /authorize would have recorded. */
    char     code[32], nonce[64], challenge[64], sub[64], email[96], seen_verifier[96];
    int      tokens;   /* token requests received, good or not */
    fake_http seen;    /* every request, recorded (fakehttp.h) */
} fake_idp;

static void idp_b64u(const uint8_t *in, size_t n, char *out) { ocd_base64url_encode(in, n, out); }

/* An RS256 ID token for the sign-in under way. */
static void idp_token(fake_idp *f, char *out, size_t cap) {
    char hdr[] = "{\"alg\":\"RS256\",\"kid\":\"k1\"}", pl[600], hb[80], pb[900], in[1000], sb[400];
    unsigned long long now = (unsigned long long)ocs_clock_wall_s();
    snprintf(pl, sizeof pl, "{\"iss\":\"%s\",\"aud\":\"oc-client\",\"sub\":\"%s\",\"nonce\":\"%s\",\"exp\":%llu,"
             "\"iat\":%llu,\"email\":\"%s\",\"email_verified\":true}", IDP_BASE, f->sub, f->nonce, now + 300, now, f->email);
    idp_b64u((const uint8_t *)hdr, strlen(hdr), hb);
    idp_b64u((const uint8_t *)pl, strlen(pl), pb);
    snprintf(in, sizeof in, "%s.%s", hb, pb);
    uint8_t h[32], sig[256]; size_t sl = 0;
    mbedtls_sha256((const unsigned char *)in, strlen(in), h, 0);
    mbedtls_pk_sign(&f->key, MBEDTLS_MD_SHA256, h, 32, sig, sizeof sig, &sl, mbedtls_ctr_drbg_random, &f->rng);
    idp_b64u(sig, sl, sb);
    snprintf(out, cap, "%s.%s", in, sb);
}

/* The provider, as the outgoing-request hook (https_client.h): each request
 * recorded, then answered as a provider answers it -- its discovery document,
 * its key set, and a code exchanged once, and only with the verifier its
 * challenge hashed. Down, it answers 503 to everything. */
static int idp_hook(void *ctx, const ocd_https_req *rq, ocd_https_resp *r, char *err, size_t errcap) {
    fake_idp *f = ctx;
    (void)err; (void)errcap;
    fake_http_record(&f->seen, rq);
    static const char JSON[] = "Content-Type: application/json\r\n";
    if (!f->up) return ocd_https_resp_set(r, 503, "Content-Type: text/plain\r\n", "down", 4);
    if (!strcmp(rq->url, IDP_BASE "/.well-known/openid-configuration")) {
        char doc[600];
        int n = snprintf(doc, sizeof doc, "{\"issuer\":\"%s\",\"authorization_endpoint\":\"%s/authorize\","
                         "\"token_endpoint\":\"%s/token\",\"jwks_uri\":\"%s/jwks\"}", IDP_BASE, IDP_BASE, IDP_BASE, IDP_BASE);
        return ocd_https_resp_set(r, 200, JSON, doc, (size_t)n);
    }
    if (!strcmp(rq->url, IDP_BASE "/jwks")) return ocd_https_resp_set(r, 200, JSON, f->jwks, strlen(f->jwks));
    if (!strcmp(rq->method, "POST") && !strcmp(rq->url, IDP_BASE "/token")) {
        f->tokens++;
        char body[4096] = "", code[64] = "", ver[80] = "";
        size_t bl = rq->body && rq->body_len < sizeof body ? rq->body_len : 0;
        if (bl) memcpy(body, rq->body, bl);
        body[bl] = '\0';
        oct_query_get(body, "code", code, sizeof code);
        oct_query_get(body, "code_verifier", ver, sizeof ver);
        snprintf(f->seen_verifier, sizeof f->seen_verifier, "%s", ver);
        /* The code is good once, and only with the verifier its challenge hashed. */
        int ok = code[0] && !strcmp(code, f->code) && ocd_jwt_nonce_matches(f->challenge, (const uint8_t *)ver, strlen(ver));
        f->code[0] = '\0';
        static const char BAD[] = "{\"error\":\"invalid_grant\"}";
        if (!ok) return ocd_https_resp_set(r, 400, JSON, BAD, sizeof BAD - 1);
        char tok[1500], resp[1700];
        idp_token(f, tok, sizeof tok);
        int n = snprintf(resp, sizeof resp, "{\"access_token\":\"x\",\"token_type\":\"Bearer\",\"id_token\":\"%s\"}", tok);
        return ocd_https_resp_set(r, 200, JSON, resp, (size_t)n);
    }
    return ocd_https_resp_set(r, 404, "Content-Type: text/plain\r\n", "no", 2);
}

/* The fake provider's signing key: a fixed RSA key, so no test run spends its
 * time making one. */
static const char IDP_KEY[] =
    "-----BEGIN RSA PRIVATE KEY-----\n"
    "MIIEpAIBAAKCAQEAnJfk22EgDyg8rx5t+xv7UYECSADZ3r5X/rsA3ziXZ0MFOter\n"
    "MRsJKzZ3hbycSda2UXEoYYfpR26aCunScqztYzavLz1z/AVptmWvgsLZ3pXml93J\n"
    "RUgOQBm6gVwAyqCoq5pOt2d23M/hJrsG+LelVS3TEoYuZ/HFXB9Xd7F5BIL7Weoq\n"
    "8fI1KpVhZkw4+OujFpIeY9CFSWchjnODadI0PPrSu4y+cszJGfyPPa5lqdt28rrY\n"
    "GtaP4+f3cV6M9wSgTBUWqaMbUf3QwA5+37+KPkAtw34rxU4vzsLLirEcmWW8XwoQ\n"
    "LlBR2SBaJHrUYdNEThBsnU0VMid397gv93gnVQIDAQABAoIBAA6XjOjwfQdMjZMX\n"
    "99GtgtbOecLx6Vt7S0HedS9X26vwr90S2c4CofEX6z1YHQw4aNbf/45PFurkIJCh\n"
    "x02OVbSoFN0HEfbLHlWz1g4OUDUQrOM79JRzKXjJrPp+80fufqk3ANzQVGAxMt7k\n"
    "ELs+ibaNRZz1Sf+/pM930DPEIu3LjWiX6gkJCrZ/n3prDemI42dqTED3fuXLuwE2\n"
    "W95XrWdNnbFW+yI0MoaaUXLoPcKH8SG5IbA4Vy65vL3MmYrqHF69ygRG36HgNK5E\n"
    "AH8m5YquPIAXmLW6PMD9LiPw0Nwwazr6iD7cjYVHQJfGnxcfbYjBNVYLUNmOpTV8\n"
    "Fd87sUUCgYEA2IZLRKJzkA1nR4Pq1YSQzb6gcixGDjXkuqtdwpysh6ywSCZqd5m2\n"
    "sJPWWyrtCToWUEoIcXq71smlm013DAb5M9fuz7OzNLLagdbTS9/vyE1vE5w+R9Is\n"
    "P/pFW/O4F8BZFaCkvj2eQ3wr8gPzPDJn6ynB+t38DAL6VSOMYSA+eiMCgYEAuSR4\n"
    "GR5cvjNs0CWYqnuSwYuEXI8/BDSkHPxuSGwU4AqGx34tB7XGy9IHhDaRNcE7QFPX\n"
    "cKvXLKu4zcKt+e/EBgJ1TgrRQwWYUrS4S7mfWpX8xjethGcKhpqExC1sGGHHIcJ4\n"
    "zZXIDDC9VJdx+EZJEqBQXml7Fc6oY1Y72Rj5BCcCgYBah2Om8akRnJkG7J/d4AxP\n"
    "CZm5wssTm/LjHU0ZVjpIi6o0sGMpWEpq75TbD0qF5hR4Q0vebmtk9XBZS30vuSau\n"
    "R2Ug0EhoCzOSv8geXCW8AKwlbdkYXEaGBVTEilT5EUHt6fmXVNn760nQaVhkXcrX\n"
    "JuFkyzVbrE8QE8nYvguBMwKBgQCHLqWyUYUOK6ZL5Oevs0LYpvIiU0WD4Jvjvj0Y\n"
    "DDLB023Nw8dFVeitcdGjK+SjB1AoDA/GaPJX35q0Qm2djP/oE2trbGKXOUKbQPE/\n"
    "+WztS46hfI3pmwMIfVJrm27N7rbjY4epNLA4lm3nkhzZVxiLzRphlUsWBSrWPWS9\n"
    "g4pvCQKBgQCPOLsZV3doINqB3vmKlGVXkrzg7gGQ11H/RPaZ4bDYQevRKmnFFYQ9\n"
    "OZMmEYonnc4t6drnl8pSnc8eL3QyYx6Jx7LFV6juZYyO7bdaWK4KRht+fpskHUVu\n"
    "6j/dV+rTP4DIpOFBuNSCyV7y0ssRLJXWtSuVut3Oqz4iyuYiuJv0KQ==\n"
    "-----END RSA PRIVATE KEY-----\n"
    ;

/* The provider up, its key loaded and its key set made, and installed as the
 * hook. 0, or -1. */
static int idp_start(fake_idp *f) {
    memset(f, 0, sizeof *f);
    mbedtls_pk_init(&f->key); mbedtls_entropy_init(&f->ent); mbedtls_ctr_drbg_init(&f->rng);
    if (mbedtls_ctr_drbg_seed(&f->rng, mbedtls_entropy_func, &f->ent, (const unsigned char *)"idp", 3) ||
        mbedtls_pk_parse_key(&f->key, (const unsigned char *)IDP_KEY, sizeof IDP_KEY, NULL, 0,
                             mbedtls_ctr_drbg_random, &f->rng) != 0) return -1;
    uint8_t n[256], e[3] = { 1, 0, 1 };
    mbedtls_rsa_export_raw(mbedtls_pk_rsa(f->key), n, sizeof n, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    char nb[400], eb[8];
    idp_b64u(n, sizeof n, nb); idp_b64u(e, 3, eb);
    snprintf(f->jwks, sizeof f->jwks, "{\"keys\":[{\"kty\":\"RSA\",\"kid\":\"k1\",\"use\":\"sig\",\"n\":\"%s\",\"e\":\"%s\"}]}", nb, eb);
    f->up = 1;
    ocd_https_seam_set_hook(idp_hook, f);
    return 0;
}

static void idp_stop(fake_idp *f) {
    fake_http_remove();
    mbedtls_pk_free(&f->key); mbedtls_ctr_drbg_free(&f->rng); mbedtls_entropy_free(&f->ent);
}

/* AUTH_BEGIN for `source`: the authorize URL, or the ERROR's code. */
static int direct_begin(client *c, const char *source, const char *challenge, char *url, size_t cap) {
    uint8_t buf[600]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_auth_begin b = { ocw_slice_str(source), ocw_slice_str("http://127.0.0.1:5/cb"), ocw_slice_str(challenge) };
    if (ocw_encode_auth_begin(&w, OCW_PROTOCOL_VERSION, &b) != OCW_OK || send_frame(c, buf, w.len) != 0) return -1;
    ocw_header hdr; ocw_rbuf p;
    if (read_frame_raw(c, &hdr, &p) != 0) return -1;
    if (hdr.msg_type == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(&p, &e) == OCW_OK ? e.code : -1; }
    ocw_auth_redirect ar;
    if (hdr.msg_type != OCW_MSG_AUTH_REDIRECT || ocw_decode_auth_redirect(&p, &ar) != OCW_OK) return -1;
    snprintf(url, cap, "%.*s", (int)ar.authorize_url.len, (const char *)ar.authorize_url.ptr);
    return 0;
}

/* AUTH with a code: 0 and the user on AUTH_OK, else the ERROR's code. */
static int direct_auth(client *c, const char *source, const char *code, const char *verifier, const char *state,
                       uint64_t *uid) {
    uint8_t buf[2000]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_auth a = { OCW_AUTH_OIDC, ocw_slice_str(source), ocw_slice_str(code), ocw_slice_str(verifier), ocw_slice_str(state) };
    if (ocw_encode_auth(&w, OCW_PROTOCOL_VERSION, &a) != OCW_OK || send_frame(c, buf, w.len) != 0) return -1;
    ocw_header hdr; ocw_rbuf p;
    if (read_frame_raw(c, &hdr, &p) != 0) return -1;
    if (hdr.msg_type == OCW_MSG_AUTH_OK) { ocw_auth_ok ok; if (ocw_decode_auth_ok(&p, &ok) != OCW_OK) return -1; *uid = ok.user_id; return 0; }
    if (hdr.msg_type == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(&p, &e) == OCW_OK ? e.code : -1; }
    return -1;
}

/* A direct connection end to end (AUTH.md §8.5): the challenge offers it by its
 * label; AUTH_BEGIN builds the provider's authorize URL with the daemon's own
 * PKCE, state and nonce; the code comes back with the state and the client's
 * verifier, and the daemon exchanges it -- proving its verifier to the provider
 * -- checks the ID token, and the join rules admit the person. A wrong state,
 * a wrong verifier, a provider that is down: refused. */
static void test_direct_signin(void) {
    fake_idp f;
    CHECK(idp_start(&f) == 0);
    daemon_t own;
    CHECK(own_begin(&own, "itest_direct.db") == 0);
    ocd_dbwriter *dbw = own.dbw;
    CHECK(dbw != NULL);
    if (!dbw) { own_end(&own); idp_stop(&f); return; }
    char why[128];
    CHECK(ocd_dbwriter_configure_join_rules(dbw, "domain:acme.example", why, sizeof why) == 0);
    ocd_oidc_connect k;
    memset(&k, 0, sizeof k);
    snprintf(k.label, sizeof k.label, "Acme SSO");
    snprintf(k.issuer, sizeof k.issuer, "%s", IDP_BASE);
    snprintf(k.client_id, sizeof k.client_id, "oc-client");
    snprintf(k.secret, sizeof k.secret, "s3cret");
    const char *iss[1] = { k.issuer };
    ocd_dbwriter_set_direct_issuers(dbw, iss, 1);
    ocd_oidcrp *rp = ocd_oidcrp_new(&k, 1, dbw);
    CHECK(rp != NULL);
    (void)ocd_oidcrp_step(rp);                 /* the discovery document and the key set, fetched */
    CHECK(ocd_oidcrp_ready(rp, 0, NULL, 0));
    ocd_netloop_set_direct(rp, &k, 1);
    g_rp = rp;                                 /* a code is exchanged when a read finds nothing */

    /* Offered, by its label. */
    client c;
    CHECK(seam_open(&c) == 0 && send_hello(&c, OCW_PROTOCOL_VERSION, OCW_PROTOCOL_VERSION) == 0);
    ocw_header hdr; ocw_rbuf p;
    CHECK(read_frame(&c, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_WELCOME);
    CHECK(read_frame(&c, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_AUTH_CHALLENGE);
    ocw_auth_challenge ach;
    int offered = 0;
    if (ocw_decode_auth_challenge(&p, &ach) == OCW_OK)
        for (uint8_t i = 0; i < ach.n_sources; i++)
            if (ach.sources[i].kind == OCW_SOURCE_OIDC && ach.sources[i].id.len == 6 &&
                !memcmp(ach.sources[i].id.ptr, "oidc-1", 6) && ach.sources[i].label.len == 8 &&
                !memcmp(ach.sources[i].label.ptr, "Acme SSO", 8)) offered = 1;   /* contract: the test's own input, echoed */
    CHECK(offered);

    char ver[OCA_SIGNIN_VERIFIER_LEN + 1], ch[OCA_SIGNIN_CHALLENGE_LEN + 1], url[2600], state[64] = "", nonce[64] = "",
         cc[64] = "", ru[200] = "";
    CHECK(oca_signin_verifier(ver, ch) == 0);
    CHECK(direct_begin(&c, "oidc-1", ch, url, sizeof url) == 0);
    char authz[80];
    snprintf(authz, sizeof authz, "%s/authorize?", IDP_BASE);
    CHECK(strncmp(url, authz, strlen(authz)) == 0);
    const char *q = strchr(url, '?') + 1;
    CHECK(oct_query_get(q, "state", state, sizeof state) == 1 && oct_query_get(q, "nonce", nonce, sizeof nonce) == 1 &&
          oct_query_get(q, "code_challenge", cc, sizeof cc) == 1 && oct_query_get(q, "redirect_uri", ru, sizeof ru) == 1);
    CHECK(strstr(url, "client_id=oc-client") && strstr(url, "code_challenge_method=S256") && strcmp(cc, ch) != 0);
    /* The provider issues a code for that sign-in. */
    snprintf(f.code, sizeof f.code, "code-1"); snprintf(f.nonce, sizeof f.nonce, "%s", nonce);
    snprintf(f.challenge, sizeof f.challenge, "%s", cc);
    snprintf(f.sub, sizeof f.sub, "kim-1"); snprintf(f.email, sizeof f.email, "kim@acme.example");
    uint64_t uid = 0;
    CHECK(direct_auth(&c, "oidc-1", "code-1", ver, state, &uid) == 0 && uid != 0);
    client_close(&c);
    int before = f.tokens;
    CHECK(before == 1);

    /* The same sign-in again, with a code the provider would honour: a state is
     * good once, so it never reaches the provider. */
    {
        client d;
        CHECK(seam_open(&d) == 0 && do_handshake(&d) == 0);
        snprintf(f.code, sizeof f.code, "code-1b");
        CHECK(direct_auth(&d, "oidc-1", "code-1b", ver, state, &uid) == OCW_ERR_AUTH_INVALID_TOKEN);
        client_close(&d);
    }

    /* A wrong state, or someone else's verifier: refused, and the code never
     * reaches the provider -- which is armed to honour it, so only the daemon's
     * own checks stand between. A second sign-in pending beside the real one
     * means a missing state check would find a sign-in to use. */
    for (int k2 = 0; k2 < 2; k2++) {
        client d;
        char other[OCA_SIGNIN_VERIFIER_LEN + 1], och[OCA_SIGNIN_CHALLENGE_LEN + 1], ourl[2600];
        CHECK(seam_open(&d) == 0 && do_handshake(&d) == 0);
        CHECK(oca_signin_verifier(other, och) == 0);
        CHECK(direct_begin(&d, "oidc-1", och, ourl, sizeof ourl) == 0);
        CHECK(oca_signin_verifier(ver, ch) == 0);
        CHECK(direct_begin(&d, "oidc-1", ch, url, sizeof url) == 0);
        q = strchr(url, '?') + 1;
        oct_query_get(q, "state", state, sizeof state); oct_query_get(q, "nonce", nonce, sizeof nonce);
        oct_query_get(q, "code_challenge", cc, sizeof cc);
        snprintf(f.code, sizeof f.code, "code-2"); snprintf(f.nonce, sizeof f.nonce, "%s", nonce);
        snprintf(f.challenge, sizeof f.challenge, "%s", cc);
        snprintf(f.sub, sizeof f.sub, "kim-1"); snprintf(f.email, sizeof f.email, "kim@acme.example");
        /* the unknown state comes with a verifier good for the other sign-in */
        CHECK(direct_auth(&d, "oidc-1", "code-2", other, k2 ? state : "not-the-state", &uid) ==
              OCW_ERR_AUTH_INVALID_TOKEN);
        CHECK(peer_closed(&d) == 1);
        client_close(&d);
    }
    CHECK(f.tokens == before);

    /* A person no rule admits is refused after the exchange. */
    {
        client d;
        CHECK(seam_open(&d) == 0 && do_handshake(&d) == 0);
        CHECK(oca_signin_verifier(ver, ch) == 0);
        CHECK(direct_begin(&d, "oidc-1", ch, url, sizeof url) == 0);
        q = strchr(url, '?') + 1;
        oct_query_get(q, "state", state, sizeof state); oct_query_get(q, "nonce", nonce, sizeof nonce);
        oct_query_get(q, "code_challenge", cc, sizeof cc);
        snprintf(f.code, sizeof f.code, "code-3"); snprintf(f.nonce, sizeof f.nonce, "%s", nonce);
        snprintf(f.challenge, sizeof f.challenge, "%s", cc);
        snprintf(f.sub, sizeof f.sub, "eve-1"); snprintf(f.email, sizeof f.email, "eve@elsewhere.example");
        CHECK(direct_auth(&d, "oidc-1", "code-3", ver, state, &uid) == OCW_ERR_AUTH_NOT_ALLOWED);
        client_close(&d);
    }

    g_rp = NULL;
    ocd_netloop_set_direct(NULL, NULL, 0);
    ocd_oidcrp_stop(rp);
    /* A provider that is down: the source is unavailable at AUTH_BEGIN. */
    f.up = 0;
    rp = ocd_oidcrp_new(&k, 1, dbw);
    (void)ocd_oidcrp_step(rp);                 /* its discovery document asked for, and not had */
    ocd_netloop_set_direct(rp, &k, 1);
    g_rp = rp;
    {
        client d;
        CHECK(seam_open(&d) == 0 && do_handshake(&d) == 0);
        CHECK(oca_signin_verifier(ver, ch) == 0);
        CHECK(direct_begin(&d, "oidc-1", ch, url, sizeof url) == OCW_ERR_AUTH_SOURCE_UNAVAILABLE);
        client_close(&d);
    }
    g_rp = NULL;
    ocd_netloop_set_direct(NULL, NULL, 0);
    ocd_oidcrp_stop(rp);
    idp_stop(&f);
    own_end(&own);
}

/* The pages end to end, on a daemon of their own: a password is taken only by
 * a page, which ends with an ID token the client presents on AUTH. */
static void test_web_signin(void) {
    daemon_t own;
    CHECK(own_begin(&own, "itest_web.db") == 0);
    ocd_dbwriter *dbw2 = own.dbw;
    if (!dbw2) { own_end(&own); return; }
    CHECK(ocd_dbwriter_local_browser(dbw2));
    uint8_t setup[OCW_INVITE_TOKEN_LEN];
    CHECK(ocd_dbwriter_setup_invite(dbw2, setup) == 1);
    /* The members, made before the loop runs: the helper takes the writer's
     * next result, which is the loop's once it does. */
    uint64_t mia = ocd_dbwriter_register_local(dbw2, "mia", "pw-mia", OCW_ROLE_MEMBER, PW_KIB);
    CHECK(mia != 0);
    CHECK(ocd_dbwriter_register_local(dbw2, "pat", "pw-old", OCW_ROLE_MEMBER, PW_KIB) != 0);
    CHECK(ocd_dbwriter_register_local(dbw2, "zed", "pw-zed", OCW_ROLE_MEMBER, PW_KIB) != 0);
    uint64_t sam = ocd_dbwriter_register_local(dbw2, "sam", "pw-sam", OCW_ROLE_MEMBER, PW_KIB);
    CHECK(ocd_dbwriter_register_local(dbw2, "kim", "pw-kim", OCW_ROLE_MEMBER, PW_KIB) != 0);
    uint64_t pia = ocd_dbwriter_register_local(dbw2, "pia", "pw-pia", OCW_ROLE_MEMBER, PW_KIB);
    CHECK(pia != 0);
    CHECK(sam != 0);
    uint8_t fkey[OCD_FACTOR_KEY_LEN];
    memset(fkey, 0x5a, sizeof fkey);
    ocd_dbwriter_set_factor_key(dbw2, fkey);
    char setup_hex[2 * OCW_INVITE_TOKEN_LEN + 1];
    for (size_t i = 0; i < sizeof setup; i++) snprintf(setup_hex + 2 * i, 3, "%02x", setup[i]);

    char resp[16384], tok[2048], body[1024], ver[OCA_SIGNIN_VERIFIER_LEN + 1], ch[OCA_SIGNIN_CHALLENGE_LEN + 1];
    CHECK(oca_signin_verifier(ver, ch) == 0);
    char path[512];

    /* The form, with the headers every page carries: nothing framed, cached or
     * run, and forms posted only to itself and the client's callback. */
    snprintf(path, sizeof path, "/signin?redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s", ch);
    CHECK(web_call("GET", path, NULL, NULL, NULL, resp, sizeof resp) == 200);
    CHECK(oc_test_page_is(resp, "signin") && !oc_test_page_any_error(resp));
    /* contract: the security headers, by their RFC names and values */
    CHECK(strstr(resp, "Content-Security-Policy: default-src 'none'") != NULL);
    CHECK(strstr(resp, "form-action 'self' http://127.0.0.1:5\r\n") != NULL);   /* contract: CSP */
    CHECK(strstr(resp, "X-Frame-Options: DENY") && strstr(resp, "Cache-Control: no-store") &&
          strstr(resp, "Referrer-Policy: same-origin\r\n"));   /* contract: HTTP */
    /* Not no-referrer: under it a browser posts the form with "Origin: null",
     * which the origin check below refuses. */
    CHECK(strstr(resp, "<meta name=\"referrer\" content=\"same-origin\">") != NULL);   /* contract: HTML */
    CHECK(strstr(resp, "autocomplete=\"current-password\"") != NULL);
    CHECK(strstr(resp, "action=\"signin\"") != NULL);                    /* relative: direct or tunnel */
    /* Not a sign-in's link: the redirect is not loopback, or there is no challenge. */
    CHECK(web_call("GET", "/signin?redirect_uri=https%3A%2F%2Fevil.example%2Fcb&nonce=x", NULL, NULL,
                   NULL, resp, sizeof resp) == 400);
    snprintf(path, sizeof path, "/signin?redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=short");
    CHECK(web_call("GET", path, NULL, NULL, NULL, resp, sizeof resp) == 400);
    /* What the page puts back is escaped. */
    snprintf(path, sizeof path, "/signin?redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s"
             "&username=%%22%%3E%%3Cscript%%3E", ch);
    CHECK(web_call("GET", path, NULL, NULL, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "<script>") == NULL && strstr(resp, "&quot;&gt;&lt;script&gt;") != NULL);

    /* A sign-in link carrying an invitation opens sign-up; the first owner signs
     * up with the setup token and goes on signed in. */
    snprintf(path, sizeof path, "/signin?redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s&invite=%s",
             ch, setup_hex);
    CHECK(web_call("GET", path, NULL, NULL, NULL, resp, sizeof resp) == 200);
    CHECK(oc_test_page_is(resp, "signup"));
    CHECK(strstr(resp, "name=\"confirm\"") != NULL && strstr(resp, setup_hex) != NULL);
    /* The link carries the invitation, so the form keeps it out of sight; the
     * rule for a password is said beside it, and the toggle's script is the
     * page's own. */
    CHECK(strstr(resp, "type=\"hidden\" name=\"invite\"") != NULL && strstr(resp, "id=\"invite\"") == NULL);   /* contract: the page's markup */
    CHECK(strstr(resp, pw_rule_html()) != NULL && strstr(resp, "src=\"showpw.js\"") != NULL);
    CHECK(strstr(resp, "\xE2\x80\x94") == NULL);
    CHECK(web_call("GET", "/showpw.js", NULL, NULL, NULL, resp, sizeof resp) == 200 &&
          strstr(resp, "showpw") != NULL);
    /* A password that is short, common, or built on the name is refused, saying why. */
    snprintf(body, sizeof body, "redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s&invite=%s"
             "&username=wes&password=pw-wes&confirm=pw-wes", ch, setup_hex);
    CHECK(web_call("POST", "/signup", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
    CHECK(oc_test_page_is(resp, "signup") && oc_test_page_error(resp, "pw-short"));
    snprintf(body, sizeof body, "redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s&invite=%s"
             "&username=wes&password=1qaz2wsx3edc4rfv&confirm=1qaz2wsx3edc4rfv", ch, setup_hex);
    CHECK(web_call("POST", "/signup", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
    CHECK(oc_test_page_error(resp, "pw-common"));
    snprintf(body, sizeof body, "redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s&invite=%s"
             "&username=wes&password=copper-lantern-meadow&confirm=pw-other", ch, setup_hex);
    CHECK(web_call("POST", "/signup", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
    CHECK(oc_test_page_error(resp, "pw-mismatch"));
    snprintf(body, sizeof body, "redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s&invite=%s"
             "&username=wes&password=copper-lantern-meadow&confirm=copper-lantern-meadow", ch, setup_hex);
    CHECK(web_call("POST", "/signup", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 303);
    CHECK(token_of(resp, tok, sizeof tok));
    uint64_t wes = 0;
    CHECK(token_auth(tok, ver, &wes) == 0 && wes != 0);
    /* Once only: the token, and the invitation. */
    uint64_t again = 0;
    CHECK(token_auth(tok, ver, &again) == OCW_ERR_AUTH_INVALID_TOKEN);
    CHECK(web_call("POST", "/signup", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
    CHECK(oc_test_page_error(resp, "signup-refused"));

    /* A sign-in: the token names the account by id, and is good only with the
     * verifier whose hash it was bound to. */
    CHECK(web_signin("mia", "wrong", ch, tok, sizeof tok, resp, sizeof resp) == 200);
    CHECK(!tok[0] && oc_test_page_is(resp, "signin") && oc_test_page_error(resp, "bad-credentials"));
    CHECK(web_signin("mia", "pw-mia", ch, tok, sizeof tok, resp, sizeof resp) == 303 && tok[0]);
    uint64_t got = 0;
    CHECK(token_auth(tok, "not-the-verifier-of-this-challenge-at-all", &got) ==
          OCW_ERR_AUTH_INVALID_TOKEN);
    CHECK(token_auth(tok, ver, &got) == 0 && got == mia);    /* not spent by the refusal */

    /* A token this daemon did not sign, and one past its time, are refused. */
    {
        char *k = NULL, *iss = NULL;
        CHECK(ocd_local_issuer_generate(&k, &iss) == 0);
        char real_iss[128] = "";
        const char *li = ocd_dbwriter_local_issuer_name(dbw2);
        if (li) snprintf(real_iss, sizeof real_iss, "%s", li);
        CHECK(real_iss[0] != '\0');
        ocd_local_issuer *other = ocd_local_issuer_open(k, real_iss);
        CHECK(other != NULL);
        char *forged = other ? ocd_local_issuer_mint(other, mia, ch, (uint64_t)ocs_clock_wall_s()) : NULL;
        CHECK(forged && token_auth(forged, ver, &got) == OCW_ERR_AUTH_INVALID_TOKEN);
        free(forged);
        ocd_local_issuer_close(other);
        free(k); free(iss);
    }

    /* Only a post from the page itself: no Origin, another site's, or not a form. */
    snprintf(body, sizeof body, "redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s&username=mia&password=pw-mia", ch);
    CHECK(web_call("POST", "/signin", NULL, FORM, body, resp, sizeof resp) == 403);
    CHECK(web_call("POST", "/signin", "https://evil.example", FORM, body, resp, sizeof resp) == 403);
    CHECK(web_call("POST", "/signin", "http://web.test", FORM, body, resp, sizeof resp) == 403);
    CHECK(web_call("POST", "/signin", GOOD_ORIGIN, "application/json", body, resp, sizeof resp) == 403);
    /* ...and only to a loopback callback. */
    snprintf(body, sizeof body, "redirect_uri=https%%3A%%2F%%2Fevil.example%%2Fcb&nonce=%s&username=mia&password=pw-mia", ch);
    CHECK(web_call("POST", "/signin", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 400);

    /* A password change on its page: the old one stops working, the new one works,
     * and a device signed in with the old one is signed out -- the page is no
     * session, so none is kept. */
    client held;
    CHECK(web_signin("pat", "pw-old", ch, tok, sizeof tok, resp, sizeof resp) == 303 && tok[0]);
    CHECK(seam_open(&held) == 0 && do_handshake(&held) == 0);
    {
        uint8_t ab[4096]; ocw_wbuf aw; ocw_wbuf_init(&aw, ab, sizeof ab);
        ocw_auth au = { OCW_AUTH_OIDC, ocw_slice_str("local"), ocw_slice_str(tok), ocw_slice_str(ver), { NULL, 0 } };
        ocw_header hdr; ocw_rbuf p;
        CHECK(ocw_encode_auth(&aw, OCW_PROTOCOL_VERSION, &au) == OCW_OK && send_frame(&held, ab, aw.len) == 0);
        CHECK(read_frame_raw(&held, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_AUTH_OK);
    }
    CHECK(peer_open(&held));
    CHECK(web_call("GET", "/account/password", NULL, NULL, NULL, resp, sizeof resp) == 200);
    CHECK(oc_test_page_is(resp, "password") && strstr(resp, "autocomplete=\"new-password\"") != NULL);
    CHECK(web_call("POST", "/account/password", GOOD_ORIGIN, FORM,
                   "username=pat&current=pw-bad&password=granite-harbor-violet&confirm=granite-harbor-violet", resp, sizeof resp) == 200);
    CHECK(oc_test_page_error(resp, "bad-current-password") && !oc_test_page_result(resp, "password-changed"));
    CHECK(web_call("POST", "/account/password", GOOD_ORIGIN, FORM,
                   "username=pat&current=pw-old&password=granite-harbor-violet&confirm=granite-harbor-violet", resp, sizeof resp) == 200);
    CHECK(oc_test_page_result(resp, "password-changed") && !oc_test_page_any_error(resp));
    CHECK(peer_closed(&held) == 1);
    client_close(&held);
    CHECK(web_signin("pat", "pw-old", ch, tok, sizeof tok, resp, sizeof resp) == 200 && !tok[0]);
    CHECK(web_signin("pat", "granite-harbor-violet", ch, tok, sizeof tok, resp, sizeof resp) == 303 && tok[0]);

    /* A removed member is refused, whatever they type. */
    {
        sqlite3 *db = NULL;
        CHECK(sqlite3_open(tpath("itest_web.db"), &db) == SQLITE_OK);
        sqlite3_busy_timeout(db, 5000);
        char sql[96];
        snprintf(sql, sizeof sql, "UPDATE users SET disabled=1 WHERE id=%llu;", (unsigned long long)mia);
        CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(db);
    }
    CHECK(web_signin("mia", "pw-mia", ch, tok, sizeof tok, resp, sizeof resp) == 200 && !tok[0]);

    /* A password in a frame is refused, whatever the build: AUTH with the
     * local method ends the connection with AUTH_SOURCE_UNAVAILABLE, and the
     * retired opcodes (REDEEM_INVITE 0x0047, CHANGE_PASSWORD 0x0049) are
     * unknown before and after AUTH. */
    {
        client a;
        CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0);
        uint8_t cbuf[256]; ocw_wbuf cw; ocw_wbuf_init(&cw, cbuf, sizeof cbuf);
        CHECK(ocw_encode_local_credential(&cw, ocw_slice_str("pat"), ocw_slice_str("granite-harbor-violet")) == OCW_OK);
        uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_auth au = { OCW_AUTH_LOCAL, ocw_slice_str("local"), { cbuf, cw.len }, { NULL, 0 }, { NULL, 0 } };
        CHECK(ocw_encode_auth(&w, OCW_PROTOCOL_VERSION, &au) == OCW_OK && send_frame(&a, buf, w.len) == 0);
        ocw_header hdr; ocw_rbuf p; ocw_error er;
        CHECK(read_frame_raw(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_ERROR &&
              ocw_decode_error(&p, &er) == OCW_OK && er.code == OCW_ERR_AUTH_SOURCE_UNAVAILABLE);
        CHECK(peer_closed(&a) == 1);
        client_close(&a);
        client b;
        CHECK(seam_open(&b) == 0 && do_handshake(&b) == 0);
        /* The frame by hand (PROTOCOL.md §2): length, version, the retired type, no payload. */
        uint8_t raw[8] = { 0, 0, 0, 4, (uint8_t)(OCW_PROTOCOL_VERSION >> 8), (uint8_t)OCW_PROTOCOL_VERSION, 0x00, 0x47 };
        CHECK(send_frame(&b, raw, sizeof raw) == 0);
        CHECK(read_frame_raw(&b, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_ERROR);
        client_close(&b);
    }

    /* A second step (AUTH.md §8.6). Sam has TOTP: the right password is answered
     * with the step page, not a token; a wrong code shows it again; the right
     * one ends the sign-in -- and never twice. Each code is computed as an
     * authenticator would from the secret, sealed under the factor key. */
    {
        uint8_t secret[OCD_TOTP_SECRET_LEN], sealed[OCD_TOTP_SEALED_LEN];
        memset(secret, 0x33, sizeof secret);
        CHECK(ocd_factor_seal(fkey, sam, secret, sealed) == 0);
        sqlite3 *db = NULL;
        CHECK(sqlite3_open(tpath("itest_web.db"), &db) == SQLITE_OK);
        sqlite3_busy_timeout(db, 5000);
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(db, "INSERT INTO local_totp(user_id, secret, confirmed_at_ms) VALUES(?, ?, 1);", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)sam);
        sqlite3_bind_blob(st, 2, sealed, sizeof sealed, SQLITE_STATIC);
        CHECK(sqlite3_step(st) == SQLITE_DONE);
        sqlite3_finalize(st);
        /* A recovery code: its salt and the SHA-256 of salt and code. */
        uint8_t row[16 + 32], buf[16 + 10];
        memset(row, 0x44, 16);
        memcpy(buf, row, 16); memcpy(buf + 16, "ABCDE12345", 10);
        mbedtls_sha256(buf, sizeof buf, row + 16, 0);
        for (int k = 0; k < 2; k++) {
            if (k) { memcpy(buf + 16, "FGHIJ67890", 10); mbedtls_sha256(buf, sizeof buf, row + 16, 0); }
            sqlite3_prepare_v2(db, "INSERT INTO local_recovery(user_id, code_hash) VALUES(?, ?);", -1, &st, NULL);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)sam);
            sqlite3_bind_blob(st, 2, row, sizeof row, SQLITE_STATIC);
            CHECK(sqlite3_step(st) == SQLITE_DONE);
            sqlite3_finalize(st);
        }
        sqlite3_close(db);

        uint64_t step = (uint64_t)ocs_clock_wall_s() / OCD_TOTP_STEP_S;
        char code[8], ticket[64], ticket2[64];
        CHECK(web_signin("sam", "pw-sam", ch, tok, sizeof tok, resp, sizeof resp) == 200 && !tok[0]);
        CHECK(oc_test_page_is(resp, "step") && ticket_of(resp, ticket, sizeof ticket));
        CHECK(strstr(resp, "action=\"signin/verify\"") != NULL);
        CHECK(web_verify(ticket, "000000", tok, sizeof tok, resp, sizeof resp) == 200 && !tok[0]);
        CHECK(oc_test_page_is(resp, "step") && oc_test_page_error(resp, "code-wrong") && strstr(resp, ticket) != NULL);
        CHECK(strstr(resp, "action=\"verify\"") != NULL);
        snprintf(code, sizeof code, "%06u", ocd_totp_code(secret, sizeof secret, step));
        CHECK(web_verify(ticket, code, tok, sizeof tok, resp, sizeof resp) == 303 && tok[0]);
        uint64_t got = 0;
        CHECK(token_auth(tok, ver, &got) == 0 && got == sam);
        /* Spent: the ticket, and the code. */
        CHECK(web_verify(ticket, code, tok, sizeof tok, resp, sizeof resp) == 400 && !tok[0]);
        CHECK(web_signin("sam", "pw-sam", ch, tok, sizeof tok, resp, sizeof resp) == 200);
        CHECK(ticket_of(resp, ticket, sizeof ticket));
        CHECK(web_verify(ticket, code, tok, sizeof tok, resp, sizeof resp) == 200 && !tok[0]);
        /* A recovery code, as typed, works once. */
        CHECK(web_verify(ticket, "abcde-12345", tok, sizeof tok, resp, sizeof resp) == 303 && tok[0]);
        CHECK(web_signin("sam", "pw-sam", ch, tok, sizeof tok, resp, sizeof resp) == 200);
        CHECK(ticket_of(resp, ticket, sizeof ticket));
        CHECK(web_verify(ticket, "ABCDE12345", tok, sizeof tok, resp, sizeof resp) == 200 && !tok[0]);

        /* Without the factor key no step is passed, whatever the code. */
        ocd_dbwriter_set_factor_key(dbw2, NULL);
        CHECK(web_signin("sam", "pw-sam", ch, tok, sizeof tok, resp, sizeof resp) == 200 &&
              ticket_of(resp, ticket, sizeof ticket));
        snprintf(code, sizeof code, "%06u", ocd_totp_code(secret, sizeof secret, step + 1));
        CHECK(web_verify(ticket, code, tok, sizeof tok, resp, sizeof resp) == 500 && !tok[0]);
        ocd_dbwriter_set_factor_key(dbw2, fkey);

        /* A sign-in waiting at its step when the password changes is no longer good. */
        char stale[64];
        CHECK(web_signin("sam", "pw-sam", ch, tok, sizeof tok, resp, sizeof resp) == 200 &&
              ticket_of(resp, stale, sizeof stale));

        /* The password page asks for the step too, and changes nothing until it
         * is passed: the next step's code finishes it. */
        CHECK(web_call("POST", "/account/password", GOOD_ORIGIN, FORM,
                       "username=sam&current=pw-sam&password=thunder-cobalt-orchard&confirm=thunder-cobalt-orchard", resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "step") && ticket_of(resp, ticket2, sizeof ticket2));
        CHECK(strstr(resp, "action=\"../signin/verify\"") != NULL);
        CHECK(web_signin("sam", "thunder-cobalt-orchard", ch, tok, sizeof tok, resp, sizeof resp) == 200 &&
              !ticket_of(resp, ticket, sizeof ticket));                   /* not changed yet */
        snprintf(code, sizeof code, "%06u", ocd_totp_code(secret, sizeof secret, step + 1));
        CHECK(web_verify(ticket2, code, NULL, 0, resp, sizeof resp) == 200);
        CHECK(oc_test_page_result(resp, "password-changed"));
        CHECK(web_verify(stale, "FGHIJ67890", tok, sizeof tok, resp, sizeof resp) == 200 && !tok[0]);
        CHECK(web_signin("sam", "thunder-cobalt-orchard", ch, tok, sizeof tok, resp, sizeof resp) == 200 &&
              ticket_of(resp, ticket, sizeof ticket));

        /* Five wrong codes and the ticket is gone (the step that changed the
         * password cleared the account's count of wrong ones). */
        for (int i = 0; i < 4; i++)
            CHECK(web_verify(ticket, "111111", tok, sizeof tok, resp, sizeof resp) == 200);
        CHECK(web_verify(ticket, "111111", tok, sizeof tok, resp, sizeof resp) == 400);
        CHECK(web_verify(ticket, "111111", tok, sizeof tok, resp, sizeof resp) == 400);
    }

    /* Setting the step up, and turning it off (AUTH.md §8.6): the password, then a
     * key and its QR code; the first code turns it on and hands out recovery
     * codes, once; from then on a sign-in asks for a code; a code turns it off. */
    {
        char ticket[64], key[64], code[8], codes[256], one[16];
        CHECK(web_call("GET", "/account/security", NULL, NULL, NULL, resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "security-signin") && strstr(resp, "name=\"password\"") != NULL);
        CHECK(strstr(resp, "Content-Security-Policy: ") && strstr(resp, "script-src") == NULL);   /* contract: CSP */
        CHECK(web_call("POST", "/account/security", GOOD_ORIGIN, FORM,
                       "username=kim&password=wrong", resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "security-signin") && oc_test_page_error(resp, "bad-credentials") &&
              !ticket_of(resp, ticket, sizeof ticket));
        CHECK(web_call("POST", "/account/security", GOOD_ORIGIN, FORM,
                       "username=kim&password=pw-kim", resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "security-setup") && ticket_of(resp, ticket, sizeof ticket) &&
              between(resp, "<code>", "</code>", key, sizeof key));
        CHECK(strstr(resp, "<svg class=\"qr\"") != NULL && strstr(resp, "<path fill=\"black\" d=\"M") != NULL);   /* contract: the QR code's markup */
        uint8_t secret[OCD_TOTP_SECRET_LEN];
        CHECK(base32_bytes(key, secret, sizeof secret) == sizeof secret);
        /* Not on until its first code: a sign-in is not asked for one yet. */
        CHECK(web_signin("kim", "pw-kim", ch, tok, sizeof tok, resp, sizeof resp) == 303 && tok[0]);
        char body[256];
        snprintf(body, sizeof body, "ticket=%s&action=confirm&code=000000", ticket);
        CHECK(web_call("POST", "/account/security", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "security-confirm") && oc_test_page_error(resp, "code-wrong") &&
              strstr(resp, "value=\"confirm\"") != NULL);
        uint64_t step = (uint64_t)ocs_clock_wall_s() / OCD_TOTP_STEP_S;
        snprintf(code, sizeof code, "%06u", ocd_totp_code(secret, sizeof secret, step));
        snprintf(body, sizeof body, "ticket=%s&action=confirm&code=%s", ticket, code);
        CHECK(web_call("POST", "/account/security", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(oc_test_page_result(resp, "step-on"));
        CHECK(between(resp, "<pre id=\"codes\">", "</pre>", codes, sizeof codes));
        int lines = 0;
        for (const char *q = codes; *q; q++) lines += *q == '\n';
        CHECK(lines == 10 && strlen(codes) == 10 * 12);
        {   /* Saved as a file the page holds -- the same codes -- or copied by
             * the one script it runs, named by its hash. */
            char href[1024], want[512], sri[80];
            size_t o = 0;
            for (const char *q = codes; *q && o + 4 < sizeof want; q++)
                o += (size_t)snprintf(want + o, sizeof want - o, *q == '\n' ? "%%0A" : "%c", *q);
            CHECK(between(resp, "<a href=\"data:text/plain;charset=utf-8,", "\" download=\"openchime-recovery-codes.txt\">",
                          href, sizeof href));
            /* The file names whose codes they are, and ends with the codes. */
            CHECK(strstr(href, "kim") != NULL);
            CHECK(strlen(href) > strlen(want) && strcmp(href + strlen(href) - strlen(want), want) == 0);
            CHECK(strstr(resp, "id=\"copy\" hidden") != NULL);   /* shown by its script, where it can copy */   /* contract: the page's markup */
            CHECK(strstr(resp, "script-src 'self'") != NULL);   /* contract: CSP */
            CHECK(between(resp, "<script src=\"../codes.js\" integrity=\"", "\"", sri, sizeof sri));
            CHECK(web_call("GET", "/codes.js", NULL, NULL, NULL, resp, sizeof resp) == 200);
            const char *js = strstr(resp, "\r\n\r\n");
            CHECK(js != NULL && strstr(js, "navigator.clipboard") != NULL);
            if (js) {
                uint8_t h[32]; char got[80]; size_t ol = 0;
                js += 4;
                mbedtls_sha256((const unsigned char *)js, strlen(js), h, 0);
                memcpy(got, "sha256-", 7);
                mbedtls_base64_encode((unsigned char *)got + 7, sizeof got - 7, &ol, h, sizeof h);
                got[7 + ol] = '\0';
                CHECK(strcmp(got, sri) == 0);
            }
        }
        snprintf(one, sizeof one, "%.11s", codes);
        CHECK(web_call("POST", "/account/security", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 400);
        /* Now a sign-in asks, and a recovery code it handed out works. */
        CHECK(web_signin("kim", "pw-kim", ch, tok, sizeof tok, resp, sizeof resp) == 200 &&
              ticket_of(resp, ticket, sizeof ticket));
        CHECK(web_verify(ticket, one, tok, sizeof tok, resp, sizeof resp) == 303 && tok[0]);
        /* On: the page offers to turn it off, with a code -- the next step's. */
        CHECK(web_call("POST", "/account/security", GOOD_ORIGIN, FORM,
                       "username=kim&password=pw-kim", resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "security-on") && strstr(resp, "value=\"remove\"") != NULL &&
              ticket_of(resp, ticket, sizeof ticket));
        snprintf(code, sizeof code, "%06u", ocd_totp_code(secret, sizeof secret, step + 1));
        snprintf(body, sizeof body, "ticket=%s&action=remove&code=%s", ticket, code);
        CHECK(web_call("POST", "/account/security", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(oc_test_page_result(resp, "step-off"));
        {   /* nothing of it is left: no secret, no recovery codes */
            sqlite3 *db = NULL;
            CHECK(sqlite3_open(tpath("itest_web.db"), &db) == SQLITE_OK);
            sqlite3_busy_timeout(db, 5000);
            sqlite3_stmt *st = NULL;
            sqlite3_prepare_v2(db, "SELECT (SELECT COUNT(*) FROM local_totp t JOIN users u ON u.id=t.user_id "
                                   "         WHERE u.subject='local:kim'),"
                                   "       (SELECT COUNT(*) FROM local_recovery r JOIN users u ON u.id=r.user_id "
                                   "         WHERE u.subject='local:kim');", -1, &st, NULL);
            CHECK(sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) == 0 && sqlite3_column_int(st, 1) == 0);
            sqlite3_finalize(st);
            sqlite3_close(db);
        }
        CHECK(web_signin("kim", "pw-kim", ch, tok, sizeof tok, resp, sizeof resp) == 303 && tok[0]);

        /* Required: an account with no step signs in only once it has one. Off:
         * no step is asked, and the page is closed. */
        ocd_dbwriter_set_local_mfa(dbw2, OCD_MFA_REQUIRED);
        CHECK(web_signin("kim", "pw-kim", ch, tok, sizeof tok, resp, sizeof resp) == 200 && !tok[0]);
        CHECK(oc_test_page_error(resp, "step-required"));
        ocd_dbwriter_set_local_mfa(dbw2, OCD_MFA_OFF);
        CHECK(web_call("GET", "/account/security", NULL, NULL, NULL, resp, sizeof resp) == 404);
        CHECK(web_signin("sam", "thunder-cobalt-orchard", ch, tok, sizeof tok, resp, sizeof resp) == 303 && tok[0]);
        ocd_dbwriter_set_local_mfa(dbw2, OCD_MFA_OPTIONAL);
    }

    /* Passkeys (AUTH.md §8.6), on the workspace's trusted name only: added on the
     * security page once a code allows it, then answering a sign-in's step --
     * once per signature, and never off that name. */
    {
        ocd_netloop_set_passkey_names("web.test");
        char ticket[64], challenge[64], body[16000], b64[2000], b64b[4000];
        {   /* Pia: TOTP on, with one recovery code */
            uint8_t secret[OCD_TOTP_SECRET_LEN], sealed[OCD_TOTP_SEALED_LEN], row[48], buf[26];
            memset(secret, 0x44, sizeof secret);
            CHECK(ocd_factor_seal(fkey, pia, secret, sealed) == 0);
            memset(row, 0x45, 16);
            memcpy(buf, row, 16); memcpy(buf + 16, "KLMNP23456", 10);
            mbedtls_sha256(buf, sizeof buf, row + 16, 0);
            sqlite3 *db = NULL;
            CHECK(sqlite3_open(tpath("itest_web.db"), &db) == SQLITE_OK);
            sqlite3_busy_timeout(db, 5000);
            sqlite3_stmt *st = NULL;
            sqlite3_prepare_v2(db, "INSERT INTO local_totp(user_id, secret, confirmed_at_ms) VALUES(?, ?, 1);", -1, &st, NULL);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)pia);
            sqlite3_bind_blob(st, 2, sealed, sizeof sealed, SQLITE_STATIC);
            CHECK(sqlite3_step(st) == SQLITE_DONE);
            sqlite3_finalize(st);
            sqlite3_prepare_v2(db, "INSERT INTO local_recovery(user_id, code_hash) VALUES(?, ?);", -1, &st, NULL);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)pia);
            sqlite3_bind_blob(st, 2, row, sizeof row, SQLITE_STATIC);
            CHECK(sqlite3_step(st) == SQLITE_DONE);
            sqlite3_finalize(st);
            sqlite3_close(db);
        }
        CHECK(web_call("POST", "/account/security", GOOD_ORIGIN, FORM,
                       "username=pia&password=pw-pia", resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "security-on") && strstr(resp, "value=\"passkey\"") != NULL &&
              ticket_of(resp, ticket, sizeof ticket));
        /* A wrong code allows nothing; nor does a ticket no code allowed. */
        snprintf(body, sizeof body, "ticket=%s&action=passkey&code=000000", ticket);
        CHECK(web_call("POST", "/account/security", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(!oc_test_page_is(resp, "security-passkey") && strstr(resp, "data-mode=\"create\"") == NULL &&
              oc_test_page_error(resp, "code-wrong"));
        snprintf(body, sizeof body, "ticket=%s&action=passkey_add&pk_cd=e30&pk_att=oA", ticket);
        CHECK(web_call("POST", "/account/security", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 400);
        snprintf(body, sizeof body, "ticket=%s&action=passkey&code=KLMNP23456", ticket);
        CHECK(web_call("POST", "/account/security", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(ticket_of(resp, ticket, sizeof ticket) && between(resp, "data-challenge=\"", "\"", challenge, sizeof challenge));
        CHECK(oc_test_page_is(resp, "security-passkey") && strstr(resp, "data-rp=\"web.test\"") &&
              strstr(resp, "data-mode=\"create\""));
        CHECK(strstr(resp, "script-src 'self'") != NULL);   /* contract: CSP */
        char sri[80];
        CHECK(between(resp, "integrity=\"", "\"", sri, sizeof sri));
        static char pkpage[32768];
        snprintf(pkpage, sizeof pkpage, "%s", resp);
        wa_key k;
        CHECK(wa_key_new(&k, 0x5a) == 0);
        uint8_t auth[512], att[800], sig[128];
        char cd[512];
        size_t al = wa_auth(&k, "web.test", 0x41, 1, auth);
        size_t atl = wa_attestation(auth, al, att);
        size_t cdl = wa_client(cd, sizeof cd, "webauthn.create", challenge, "https://web.test");
        ocd_base64url_encode((const uint8_t *)cd, cdl, b64);
        ocd_base64url_encode(att, atl, b64b);
        snprintf(body, sizeof body, "ticket=%s&action=passkey_add&pk_cd=%s&pk_att=%s", ticket, b64, b64b);
        CHECK(web_call("POST", "/account/security", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(oc_test_page_result(resp, "passkey-added"));

        /* The script the page named -- at the path it names, from where the page
         * is -- and the hash it named it by. */
        char src[128], url[192];
        CHECK(between(pkpage, "<script src=\"", "\"", src, sizeof src));
        CHECK(page_ref("/account/security", src, url, sizeof url) == 0);
        CHECK(web_call("GET", url, NULL, NULL, NULL, resp, sizeof resp) == 200);
        {
            const char *js = strstr(resp, "\r\n\r\n");
            uint8_t h[32]; char want[80]; size_t ol = 0;
            CHECK(js != NULL);
            if (js) {
                js += 4;
                mbedtls_sha256((const unsigned char *)js, strlen(js), h, 0);
                memcpy(want, "sha256-", 7);
                mbedtls_base64_encode((unsigned char *)want + 7, sizeof want - 7, &ol, h, sizeof h);
                CHECK(strcmp(want, sri) == 0);
            }
        }

        /* Sign in: the step offers the passkey -- its script found from /signin
         * and, after a wrong code, from /signin/verify -- and it answers. */
        CHECK(web_signin("pia", "pw-pia", ch, tok, sizeof tok, resp, sizeof resp) == 200);
        CHECK(between(resp, "<script src=\"", "\"", src, sizeof src) && page_ref("/signin", src, url, sizeof url) == 0);
        CHECK(ticket_of(resp, ticket, sizeof ticket));
        CHECK(web_verify(ticket, "000000", tok, sizeof tok, resp, sizeof resp) == 200);
        CHECK(between(resp, "<script src=\"", "\"", src, sizeof src) && page_ref("/signin/verify", src, url, sizeof url) == 0);
        CHECK(web_call("GET", url, NULL, NULL, NULL, pkpage, sizeof pkpage) == 200);
        CHECK(ticket_of(resp, ticket, sizeof ticket) && strstr(resp, "id=\"passkey\"") != NULL &&
              between(resp, "data-challenge=\"", "\"", challenge, sizeof challenge));
        k.count = 1;
        al = wa_auth(&k, "web.test", 0x05, 0, auth);
        cdl = wa_client(cd, sizeof cd, "webauthn.get", challenge, "https://web.test");
        size_t sl = wa_sign(&k, auth, al, cd, cdl, sig, sizeof sig);
        char cid[64], ecd[800], ead[200], esig[200];
        ocd_base64url_encode(k.id, sizeof k.id, cid);
        ocd_base64url_encode((const uint8_t *)cd, cdl, ecd);
        ocd_base64url_encode(auth, al, ead);
        ocd_base64url_encode(sig, sl, esig);
        snprintf(body, sizeof body, "ticket=%s&code=&pk_cred=%s&pk_cd=%s&pk_ad=%s&pk_sig=%s", ticket, cid, ecd, ead, esig);
        CHECK(web_call("POST", "/signin/verify", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 303);
        CHECK(token_of(resp, tok, sizeof tok) && tok[0]);
        /* The same answer again, against a new ceremony: refused (its challenge,
         * and its counter, are spent). */
        CHECK(web_signin("pia", "pw-pia", ch, tok, sizeof tok, resp, sizeof resp) == 200);
        CHECK(ticket_of(resp, ticket, sizeof ticket));
        snprintf(body, sizeof body, "ticket=%s&code=&pk_cred=%s&pk_cd=%s&pk_ad=%s&pk_sig=%s", ticket, cid, ecd, ead, esig);
        CHECK(web_call("POST", "/signin/verify", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "step") && oc_test_page_error(resp, "code-wrong"));

        /* A passkey stored for another name does not answer here, even within a
         * ceremony this name's passkey opened. */
        {
            wa_key o;
            CHECK(wa_key_new(&o, 0x6c) == 0);
            uint8_t ocose[200];
            size_t ocl = wa_cose(&o, ocose);
            sqlite3 *db = NULL;
            CHECK(sqlite3_open(tpath("itest_web.db"), &db) == SQLITE_OK);
            sqlite3_busy_timeout(db, 5000);
            sqlite3_stmt *st = NULL;
            sqlite3_prepare_v2(db, "INSERT INTO webauthn_credentials(user_id, cred_id, cose_key, rp_id, created_at_ms) "
                                   "VALUES(?, ?, ?, 'other.test', 1);", -1, &st, NULL);
            sqlite3_bind_int64(st, 1, (sqlite3_int64)pia);
            sqlite3_bind_blob(st, 2, o.id, sizeof o.id, SQLITE_STATIC);
            sqlite3_bind_blob(st, 3, ocose, (int)ocl, SQLITE_STATIC);
            CHECK(sqlite3_step(st) == SQLITE_DONE);
            sqlite3_finalize(st);
            CHECK(web_signin("pia", "pw-pia", ch, tok, sizeof tok, resp, sizeof resp) == 200);
            CHECK(ticket_of(resp, ticket, sizeof ticket) && between(resp, "data-challenge=\"", "\"", challenge, sizeof challenge));
            CHECK(strstr(resp, "data-creds=\"") != NULL);
            o.count = 3;
            al = wa_auth(&o, "web.test", 0x05, 0, auth);
            cdl = wa_client(cd, sizeof cd, "webauthn.get", challenge, "https://web.test");
            sl = wa_sign(&o, auth, al, cd, cdl, sig, sizeof sig);
            char ocid[64];
            ocd_base64url_encode(o.id, sizeof o.id, ocid);
            ocd_base64url_encode((const uint8_t *)cd, cdl, ecd);
            ocd_base64url_encode(auth, al, ead);
            ocd_base64url_encode(sig, sl, esig);
            snprintf(body, sizeof body, "ticket=%s&code=&pk_cred=%s&pk_cd=%s&pk_ad=%s&pk_sig=%s", ticket, ocid, ecd, ead, esig);
            CHECK(web_call("POST", "/signin/verify", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
            CHECK(sqlite3_exec(db, "DELETE FROM webauthn_credentials WHERE rp_id='other.test';", NULL, NULL, NULL) == SQLITE_OK);
            wa_key_free(&o);
            CHECK(sqlite3_exec(db, "UPDATE webauthn_credentials SET rp_id='other.test';", NULL, NULL, NULL) == SQLITE_OK);
            CHECK(web_signin("pia", "pw-pia", ch, tok, sizeof tok, resp, sizeof resp) == 200);
            CHECK(ticket_of(resp, ticket, sizeof ticket) && strstr(resp, "id=\"passkey\"") == NULL);
            k.count = 9;
            al = wa_auth(&k, "web.test", 0x05, 0, auth);
            cdl = wa_client(cd, sizeof cd, "webauthn.get", challenge, "https://web.test");
            sl = wa_sign(&k, auth, al, cd, cdl, sig, sizeof sig);
            ocd_base64url_encode((const uint8_t *)cd, cdl, ecd);
            ocd_base64url_encode(auth, al, ead);
            ocd_base64url_encode(sig, sl, esig);
            snprintf(body, sizeof body, "ticket=%s&code=&pk_cred=%s&pk_cd=%s&pk_ad=%s&pk_sig=%s", ticket, cid, ecd, ead, esig);
            CHECK(web_call("POST", "/signin/verify", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
            CHECK(sqlite3_exec(db, "UPDATE webauthn_credentials SET rp_id='web.test';", NULL, NULL, NULL) == SQLITE_OK);
            sqlite3_close(db);
        }
        /* Changed while serving, the names are read whole: with an adopted name
         * listed first, the one asked at still offers its passkey. */
        ocd_netloop_set_passkey_names("acme.example.net,web.test");
        CHECK(web_signin("pia", "pw-pia", ch, tok, sizeof tok, resp, sizeof resp) == 200);
        CHECK(ticket_of(resp, ticket, sizeof ticket) && strstr(resp, "id=\"passkey\"") != NULL);
        /* Another trusted name than the one asked at: none is offered. */
        ocd_netloop_set_passkey_names("other.test");
        CHECK(web_signin("pia", "pw-pia", ch, tok, sizeof tok, resp, sizeof resp) == 200);
        CHECK(ticket_of(resp, ticket, sizeof ticket) && strstr(resp, "id=\"passkey\"") == NULL);
        /* Off the trusted name -- the tunnel's, a self-signed daemon's -- none is offered. */
        ocd_netloop_set_passkey_names("");
        CHECK(web_signin("pia", "pw-pia", ch, tok, sizeof tok, resp, sizeof resp) == 200);
        CHECK(ticket_of(resp, ticket, sizeof ticket) && oc_test_page_is(resp, "step") &&
              strstr(resp, "id=\"passkey\"") == NULL);
        CHECK(strstr(resp, "Content-Security-Policy: ") && strstr(resp, "script-src") == NULL);   /* contract: CSP */
        /* Turning the step off takes the passkeys with it. */
        {
            uint8_t psecret[OCD_TOTP_SECRET_LEN];
            memset(psecret, 0x44, sizeof psecret);
            char pcode[8];
            snprintf(pcode, sizeof pcode, "%06u", ocd_totp_code(psecret, sizeof psecret, (uint64_t)ocs_clock_wall_s() / OCD_TOTP_STEP_S));
            CHECK(web_call("POST", "/account/security", GOOD_ORIGIN, FORM,
                           "username=pia&password=pw-pia", resp, sizeof resp) == 200 && ticket_of(resp, ticket, sizeof ticket));
            snprintf(body, sizeof body, "ticket=%s&action=remove&code=%s", ticket, pcode);
            CHECK(web_call("POST", "/account/security", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
            CHECK(oc_test_page_result(resp, "step-off"));
            sqlite3 *db = NULL;
            CHECK(sqlite3_open(tpath("itest_web.db"), &db) == SQLITE_OK);
            sqlite3_busy_timeout(db, 5000);
            sqlite3_stmt *st = NULL;
            sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM webauthn_credentials;", -1, &st, NULL);
            CHECK(sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) == 0);
            sqlite3_finalize(st);
            sqlite3_close(db);
        }
        wa_key_free(&k);
    }

    /* The reset page (AUTH.md §2): the link's form; the new password, set once. */
    {
        uint8_t raw[32], hash[32];
        char hex[65], body[256], path[128];
        for (int i = 0; i < 32; i++) raw[i] = (uint8_t)(0x90 + i);
        for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", raw[i]);
        mbedtls_sha256(raw, sizeof raw, hash, 0);
        sqlite3 *db = NULL;
        CHECK(sqlite3_open(tpath("itest_web.db"), &db) == SQLITE_OK);
        sqlite3_busy_timeout(db, 5000);
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(db, "INSERT INTO credential_resets(token_hash, user_id, created_by, created_at_ms, "
                               "expires_at_ms) SELECT ?, id, id, 1, 9000000000000 FROM users WHERE subject='local:pat';",
                           -1, &st, NULL);
        sqlite3_bind_blob(st, 1, hash, sizeof hash, SQLITE_STATIC);
        CHECK(sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1);
        sqlite3_finalize(st);
        sqlite3_close(db);
        snprintf(path, sizeof path, "/account/reset?t=%s", hex);
        CHECK(web_call("GET", path, NULL, NULL, NULL, resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "reset") && strstr(resp, hex) != NULL);
        CHECK(web_call("GET", "/account/reset?t=short", NULL, NULL, NULL, resp, sizeof resp) == 400);
        snprintf(body, sizeof body, "t=%s&password=ember-glacier-saffron&confirm=pw-other", hex);
        CHECK(web_call("POST", "/account/reset", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "reset") && oc_test_page_error(resp, "pw-mismatch"));
        snprintf(body, sizeof body, "t=%s&password=ember-glacier-saffron&confirm=ember-glacier-saffron", hex);
        CHECK(web_call("POST", "/account/reset", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "reset-done") && oc_test_page_result(resp, "password-set"));
        CHECK(web_signin("pat", "ember-glacier-saffron", ch, tok, sizeof tok, resp, sizeof resp) == 303 && tok[0]);
        CHECK(web_call("POST", "/account/reset", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        /* Spent: said of the reset, which was a link here and is a code typed on
         * the sign-in card elsewhere -- so its sentence (the one place it is
         * checked, by its constant) must be true of both. */
        CHECK(oc_test_page_is(resp, "reset") && oc_test_page_error(resp, "reset-spent"));
        CHECK(strstr(ocd_page_err_text(OCD_PERR_RESET_SPENT), "link") == NULL);
    }

    /* A reset's new password may not be built on the account's username, as at
     * sign-up and on a change (AUTH.md §2). Only the writer knows whose reset it
     * is; refused, the token is not spent. A name of four or more characters,
     * since shorter ones are not checked. */
    {
        uint8_t raw[32], hash[32];
        char hex[65], body[256];
        for (int i = 0; i < 32; i++) raw[i] = (uint8_t)(0xD0 + i);
        for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", raw[i]);
        mbedtls_sha256(raw, sizeof raw, hash, 0);
        sqlite3 *db = NULL;
        CHECK(sqlite3_open(tpath("itest_web.db"), &db) == SQLITE_OK);
        sqlite3_busy_timeout(db, 5000);
        CHECK(sqlite3_exec(db, "INSERT INTO users(subject, display_name, created_at_ms) "
                               "VALUES('local:petra', 'petra', 1);", NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(db, "INSERT INTO credential_resets(token_hash, user_id, created_by, created_at_ms, "
                               "expires_at_ms) SELECT ?, id, id, 1, 9000000000000 FROM users WHERE subject='local:petra';",
                           -1, &st, NULL);
        sqlite3_bind_blob(st, 1, hash, sizeof hash, SQLITE_STATIC);
        CHECK(sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1);
        sqlite3_finalize(st);
        sqlite3_close(db);
        snprintf(body, sizeof body, "t=%s&password=petra-ember-glacier&confirm=petra-ember-glacier", hex);
        CHECK(web_call("POST", "/account/reset", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "reset") && oc_test_page_error(resp, "pw-personal") && strstr(resp, hex) != NULL);
        /* Not spent: the same token takes a good password. */
        snprintf(body, sizeof body, "t=%s&password=quartz-meadow-lantern&confirm=quartz-meadow-lantern", hex);
        CHECK(web_call("POST", "/account/reset", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "reset-done") && oc_test_page_result(resp, "password-set"));
    }

    /* Opened by the person's own client, the reset page carries its sign-in and,
     * the password set, goes on to it; a redirect not a sign-in's is no link. */
    {
        uint8_t raw[32], hash[32];
        char hex[65], body[512], path[400], loc[400];
        for (int i = 0; i < 32; i++) raw[i] = (uint8_t)(0xb0 + i);
        for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", raw[i]);
        mbedtls_sha256(raw, sizeof raw, hash, 0);
        sqlite3 *db = NULL;
        CHECK(sqlite3_open(tpath("itest_web.db"), &db) == SQLITE_OK);
        sqlite3_busy_timeout(db, 5000);
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(db, "INSERT INTO credential_resets(token_hash, user_id, created_by, created_at_ms, "
                               "expires_at_ms) SELECT ?, id, id, 1, 9000000000000 FROM users WHERE subject='local:pat';",
                           -1, &st, NULL);
        sqlite3_bind_blob(st, 1, hash, sizeof hash, SQLITE_STATIC);
        CHECK(sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1);
        sqlite3_finalize(st);
        sqlite3_close(db);
        snprintf(path, sizeof path, "/account/reset?t=%s&redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s",
                 hex, ch);
        CHECK(web_call("GET", path, NULL, NULL, NULL, resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "reset") && strstr(resp, "name=\"redirect_uri\" value=\"http://127.0.0.1:5/cb\"") != NULL &&   /* contract: the page's markup */
              strstr(resp, "name=\"nonce\"") != NULL);
        snprintf(path, sizeof path, "/account/reset?t=%s&redirect_uri=https%%3A%%2F%%2Fevil.example%%2Fcb&nonce=%s",
                 hex, ch);
        CHECK(web_call("GET", path, NULL, NULL, NULL, resp, sizeof resp) == 400);
        snprintf(path, sizeof path, "/account/reset?t=%s&redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb", hex);
        CHECK(web_call("GET", path, NULL, NULL, NULL, resp, sizeof resp) == 400);
        snprintf(body, sizeof body, "t=%s&redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s"
                 "&password=orbit-pebble-canyon&confirm=orbit-pebble-canyon", hex, ch);
        CHECK(web_call("POST", "/account/reset", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 303);
        snprintf(loc, sizeof loc, "Location: ../signin?redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s&set=1\r\n",
                 ch);
        CHECK(strstr(resp, loc) != NULL);
        snprintf(path, sizeof path, "/signin?redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s&set=1", ch);
        CHECK(web_call("GET", path, NULL, NULL, NULL, resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "signin") && oc_test_page_result(resp, "password-set"));
        CHECK(web_signin("pat", "orbit-pebble-canyon", ch, tok, sizeof tok, resp, sizeof resp) == 303 && tok[0]);
        /* The code again, as a client sends it: spent, and said so without
         * calling it a link. */
        CHECK(web_call("POST", "/account/reset", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(oc_test_page_error(resp, "reset-spent"));
    }

    /* The per-account limiter stands in front of the page as of the frame. */
    for (int i = 0; i < 5; i++)
        CHECK(web_signin("zed", "wrong", ch, tok, sizeof tok, resp, sizeof resp) == 200);
    CHECK(web_signin("zed", "pw-zed", ch, tok, sizeof tok, resp, sizeof resp) == 429 && !tok[0]);
    CHECK(oc_test_page_error(resp, "rate-limited"));

    db_unlink("itest_web.db");
    own_end(&own);
}

/* --- device codes (AUTH.md §8.11) -------------------------------------------- */

/* AUTH_DEVICE_BEGIN on `a`: 0 with the codes, else the ERROR's code. */
static int device_begin(client *a, const char *challenge, char *dcode, size_t dcap, char *ucode, size_t ucap,
                        unsigned *interval, unsigned *expires, char *path, size_t pcap) {
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_auth_device_begin b = { ocw_slice_str("local"), ocw_slice_str(challenge) };
    if (ocw_encode_auth_device_begin(&w, OCW_PROTOCOL_VERSION, &b) != OCW_OK || send_frame(a, buf, w.len) != 0) return -1;
    ocw_header hdr; ocw_rbuf p;
    if (read_frame_raw(a, &hdr, &p) != 0) return -1;
    if (hdr.msg_type == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(&p, &e) == OCW_OK ? e.code : -1; }
    ocw_auth_device d;
    if (hdr.msg_type != OCW_MSG_AUTH_DEVICE || ocw_decode_auth_device(&p, &d) != OCW_OK) return -1;
    snprintf(dcode, dcap, "%.*s", (int)d.device_code.len, (const char *)d.device_code.ptr);
    snprintf(ucode, ucap, "%.*s", (int)d.user_code.len, (const char *)d.user_code.ptr);
    snprintf(path, pcap, "%.*s", (int)d.verification_path.len, (const char *)d.verification_path.ptr);
    *interval = d.interval_s; *expires = d.expires_in_s;
    return 0;
}

/* AUTH_DEVICE_POLL: 0 with the token, else the ERROR's code (its message in `why`). */
static int device_poll(client *a, const char *dcode, char *tok, size_t cap, char *why, size_t wcap) {
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_auth_device_poll dp = { ocw_slice_str(dcode) };
    if (ocw_encode_auth_device_poll(&w, OCW_PROTOCOL_VERSION, &dp) != OCW_OK || send_frame(a, buf, w.len) != 0) return -1;
    ocw_header hdr; ocw_rbuf p;
    if (read_frame_raw(a, &hdr, &p) != 0) return -1;
    if (hdr.msg_type == OCW_MSG_ERROR) {
        ocw_error e;
        if (ocw_decode_error(&p, &e) != OCW_OK) return -1;
        if (why) snprintf(why, wcap, "%.*s", (int)e.message.len, (const char *)e.message.ptr);
        return e.code;
    }
    ocw_auth_device_token t;
    if (hdr.msg_type != OCW_MSG_AUTH_DEVICE_TOKEN || ocw_decode_auth_device_token(&p, &t) != OCW_OK) return -1;
    snprintf(tok, cap, "%.*s", (int)t.token.len, (const char *)t.token.ptr);
    return 0;
}

/* The interval a SLOW_DOWN names, in seconds: the number in its message (the
 * code is the contract; the number is the one fact the message carries).
 * -1 if it names none. */
static int slow_interval(const char *why) {
    const char *d = why;
    while (*d && (*d < '0' || *d > '9')) d++;
    return *d ? atoi(d) : -1;
}

/* A poll before the terminal is let in: still waiting, or told to slow down
 * to `slower` seconds. */
static int poll_waiting(int rc, const char *why, int slower) {
    return rc == OCW_ERR_AUTH_PENDING || (rc == OCW_ERR_AUTH_SLOW_DOWN && slow_interval(why) == slower);
}

static int user_code_shape(const char *u) {
    if (strlen(u) != 9 || u[4] != '-') return 0;
    for (int i = 0; i < 9; i++) if (i != 4 && !strchr("BCDFGHJKLMNPQRSTVWXZ", u[i])) return 0;
    return 1;
}

/* A daemon of its own for device codes, knob off; `ttl` the codes' life (0 the
 * default). */
struct dev_daemon { daemon_t d; uint64_t dee; };
static int dev_daemon_start(struct dev_daemon *d, uint64_t ttl) {
    memset(d, 0, sizeof *d);
    ocd_netloop_set_device_ttl_ms(ttl);   /* read when the loop starts */
    if (own_begin(&d->d, "itest_dev.db") != 0) return -1;
    d->dee = ocd_dbwriter_register_local(d->d.dbw, "dee", "pw-dee", OCW_ROLE_MEMBER, PW_KIB);
    return d->dee ? 0 : -1;
}
static void dev_daemon_stop(struct dev_daemon *d) {
    ocd_netloop_set_device_ttl_ms(0);
    own_end(&d->d);
}


/* A demo workspace's sign-up (AUTH.md §8.12): central's invite opens a page
 * that asks for a name and nothing else, says what the demo is and links its
 * terms; the name is checked; and the visitor goes on signed in, to an account
 * no password opens. */
static void test_demo_signup(void) {
    /* The run's own values, put back at the end: the suites after this one in
     * the same process run in development mode (tests/test/main.c). */
    static const char *const ENV[] = { "OPENCHIME_MODE", "OPENCHIME_AUTH", "OPENCHIME_ENROLL_URL",
                                       "OPENCHIME_DEV_TEST_HOOKS", "OPENCHIME_DEV_CALL_MAX" };
    char saved[5][256];
    int had[5];
    for (int i = 0; i < 5; i++) {
        const char *v = getenv(ENV[i]);
        had[i] = v != NULL;
        snprintf(saved[i], sizeof saved[i], "%s", v ? v : "");
    }
    setenv("OPENCHIME_MODE", "demo", 1);
    setenv("OPENCHIME_AUTH", "local,relay", 1);
    setenv("OPENCHIME_ENROLL_URL", "https://central.example", 1);
    unsetenv("OPENCHIME_DEV_TEST_HOOKS");   /* development mode's alone */
    unsetenv("OPENCHIME_DEV_CALL_MAX");
    daemon_t own;
    CHECK(own_begin(&own, "itest_demo.db") == 0);
    ocd_dbwriter *dbw2 = own.dbw;
    if (!dbw2) { own_end(&own); return; }
    ocd_dbwriter_set_demo(dbw2, 1);
    oc_issuer is;
    CHECK(oc_issuer_init(&is, "oc-itest-demo") == 0);
    const char *ISS = "https://central.example", *AUD = "ws_demo";
    CHECK(ocd_dbwriter_configure_oidc(dbw2, ISS, AUD, is.pem, ISS) == 0);
    CHECK(ocd_dbwriter_register_local(dbw2, "dana", "pw-dana", OCW_ROLE_OWNER, PW_KIB) != 0);
    char kid[OCD_JWT_THUMBPRINT_LEN + 1], hdr[200], pay[512], inv[2048];
    CHECK(ocd_jwt_key_thumbprint(is.pem, strlen(is.pem) + 1, kid) == 0);
    snprintf(hdr, sizeof hdr, "{\"alg\":\"ES256\",\"typ\":\"" OCD_JWT_DEMO_INVITE_TYP "\",\"kid\":\"%s\"}", kid);
    unsigned long long now = (unsigned long long)ocs_clock_wall_s();
    snprintf(pay, sizeof pay, "{\"iss\":\"%s\",\"aud\":\"%s\",\"iat\":%llu,\"exp\":%llu,\"jti\":\"it-1\",\"role\":\"member\"}",
             ISS, AUD, now - 5, now + 895);
    CHECK(oc_issuer_mint(&is, hdr, pay, inv) > 0);
    ocd_netloop_set_demo_terms("https://openchime.example/demo/terms");

    char resp[16384], tok[2048], body[4096], path[2560];
    char ver[OCA_SIGNIN_VERIFIER_LEN + 1], ch[OCA_SIGNIN_CHALLENGE_LEN + 1];
    CHECK(oca_signin_verifier(ver, ch) == 0);
    snprintf(path, sizeof path, "/signin?redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s&invite=%s", ch, inv);
    CHECK(web_call("GET", path, NULL, NULL, NULL, resp, sizeof resp) == 200);
    CHECK(oc_test_page_is(resp, "signup") && !oc_test_page_any_error(resp));
    /* contract: the page's markup -- one field, no password, the terms and the time left */
    CHECK(strstr(resp, "name=\"name\"") != NULL && strstr(resp, "type=\"password\"") == NULL);
    CHECK(strstr(resp, "name=\"username\"") == NULL);
    CHECK(strstr(resp, "href=\"https://openchime.example/demo/terms\"") != NULL);   /* OPENCHIME_DEMO_TERMS_URL, not central's origin */
    /* With no OPENCHIME_DEMO_TERMS_URL, the terms are named without a link. */
    ocd_netloop_set_demo_terms(NULL);
    {
        static char r2[16384];
        CHECK(web_call("GET", path, NULL, NULL, NULL, r2, sizeof r2) == 200);
        CHECK(strstr(r2, "data-oc-demo-terms") != NULL && strstr(r2, "/demo/terms") == NULL);
    }
    CHECK(strstr(resp, "data-oc-demo-terms") != NULL);
    CHECK(strstr(resp, "00:00 UTC (in ") != NULL);   /* contract: the time left, which the page computes */
    CHECK(strstr(resp, "rel=\"prefetch\" href=\"/app/openchime.wasm\"") != NULL);   /* contract: HTML */
    /* contract: CSP -- the prefetch from this origin, and still no script */
    CHECK(strstr(resp, "Content-Security-Policy: default-src 'self'") != NULL);   /* contract: CSP */
    CHECK(strstr(resp, "script-src 'none'") != NULL);   /* contract: CSP */
    CHECK(strstr(resp, "form-action 'self' http://127.0.0.1:5") != NULL);   /* contract: CSP */

    /* The name: given, not too long, printable, and not one of those who run it. */
    static const struct { const char *name, *err; } BAD[] = {
        { "%20%20", "name-empty" },
        { "Aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "name-long" },
        { "Ada%01", "name-chars" },
        { "openchime%20demo", "name-reserved" },
        { "%20DANA", "name-reserved" },
    };
    for (size_t i = 0; i < sizeof BAD / sizeof *BAD; i++) {
        snprintf(body, sizeof body, "redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s&invite=%s&name=%s",
                 ch, inv, BAD[i].name);
        CHECK(web_call("POST", "/signup", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "signup") && oc_test_page_error(resp, BAD[i].err));
    }
    /* Refused names spent nothing: the same invite goes on, signed in. */
    snprintf(body, sizeof body, "redirect_uri=http%%3A%%2F%%2F127.0.0.1%%3A5%%2Fcb&nonce=%s&invite=%s"
             "&name=Ada%%20Lovelace", ch, inv);
    CHECK(web_call("POST", "/signup", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 303);
    CHECK(token_of(resp, tok, sizeof tok));
    uint64_t ada = 0;
    CHECK(token_auth(tok, ver, &ada) == 0 && ada != 0);

    /* Named as given, with a username made from the name; no password opens it. */
    char user[128] = "";
    {
        sqlite3 *db = NULL; sqlite3_stmt *st = NULL;
        CHECK(sqlite3_open(tpath("itest_demo.db"), &db) == SQLITE_OK);
        sqlite3_prepare_v2(db, "SELECT substr(subject, 7) FROM users WHERE display_name='Ada Lovelace';", -1, &st, NULL);
        if (sqlite3_step(st) == SQLITE_ROW) snprintf(user, sizeof user, "%s", (const char *)sqlite3_column_text(st, 0));
        sqlite3_finalize(st);
        sqlite3_close(db);
    }
    CHECK(strncmp(user, "adalovelace-", 12) == 0 && strlen(user) == 16);
    CHECK(web_signin(user, "", ch, tok, sizeof tok, resp, sizeof resp) == 200 && !tok[0]);
    CHECK(web_signin(user, "Ada%20Lovelace", ch, tok, sizeof tok, resp, sizeof resp) == 200 && !tok[0]);

    oc_issuer_free(&is);
    db_unlink("itest_demo.db");
    for (int i = 0; i < 5; i++) {
        if (had[i]) setenv(ENV[i], saved[i], 1);
        else unsetenv(ENV[i]);
    }
    char cfgerr[128];
    ocd_config_load(cfgerr, sizeof cfgerr);
    own_end(&own);
}

/* A terminal signs in with a code: asked for on the protocol, entered and
 * approved on the /device page, collected by a poll, presented on AUTH. */
static void test_device_signin(void) {
    struct dev_daemon d;
    CHECK(dev_daemon_start(&d, 0) == 0);
    char ver[OCA_SIGNIN_VERIFIER_LEN + 1], ch[OCA_SIGNIN_CHALLENGE_LEN + 1];
    CHECK(oca_signin_verifier(ver, ch) == 0);
    char dcode[64], ucode[16], vpath[32], tok[2048], why[64], resp[16384], body[512], path[160];
    unsigned interval = 0, expires = 0;

    client a;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0);
    CHECK(device_begin(&a, ch, dcode, sizeof dcode, ucode, sizeof ucode, &interval, &expires, vpath, sizeof vpath) == 0);
    CHECK(strlen(dcode) == OCD_DEVICE_CODE_LEN && user_code_shape(ucode) && strcmp(vpath, "/device") == 0);
    CHECK(interval == 5 && expires == 600);
    /* Not yet; and a poll sooner than the interval makes it longer. */
    CHECK(device_poll(&a, dcode, tok, sizeof tok, why, sizeof why) == OCW_ERR_AUTH_PENDING);
    CHECK(device_poll(&a, dcode, tok, sizeof tok, why, sizeof why) == OCW_ERR_AUTH_SLOW_DOWN);
    CHECK(slow_interval(why) == 10);
    /* The code a person sees does not collect the token. */
    CHECK(device_poll(&a, ucode, tok, sizeof tok, why, sizeof why) == OCW_ERR_AUTH_EXPIRED);

    /* The page: a form for the code; then, for the code -- typed in lower case,
     * without its dash -- who is asking and from where. */
    CHECK(web_call("GET", "/device", NULL, NULL, NULL, resp, sizeof resp) == 200);
    CHECK(oc_test_page_is(resp, "device-code") && strstr(resp, "name=\"code\""));
    CHECK(strstr(resp, "Content-Security-Policy: default-src 'none'"));   /* contract: CSP */
    char typed[16];
    snprintf(typed, sizeof typed, "%.4s%.4s", ucode, ucode + 5);
    for (char *t = typed; *t; t++) *t = (char)(*t - 'A' + 'a');
    snprintf(path, sizeof path, "/device?code=%s", typed);
    CHECK(web_call("GET", path, NULL, NULL, NULL, resp, sizeof resp) == 200);
    CHECK(oc_test_page_is(resp, "device-confirm") && strstr(resp, ucode) && strstr(resp, "127.0.0.1"));
    /* Approve: a wrong password shows the form again; the right one signs the
     * terminal in, and its next poll collects the token. */
    snprintf(body, sizeof body, "code=%s&username=dee&password=wrong&action=approve", ucode);
    CHECK(web_call("POST", "/device", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
    CHECK(oc_test_page_is(resp, "device-confirm") && oc_test_page_error(resp, "bad-credentials") &&
          strstr(resp, "127.0.0.1"));
    CHECK(poll_waiting(device_poll(&a, dcode, tok, sizeof tok, why, sizeof why), why, 15));
    snprintf(body, sizeof body, "code=%s&username=dee&password=pw-dee&action=approve", ucode);
    CHECK(web_call("POST", "/device", NULL, FORM, body, resp, sizeof resp) == 403);   /* Origin */
    CHECK(web_call("POST", "/device", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
    CHECK(oc_test_page_is(resp, "device-done") && oc_test_page_result(resp, "approved"));
    CHECK(device_poll(&a, dcode, tok, sizeof tok, why, sizeof why) == 0 && tok[0]);
    CHECK(device_poll(&a, dcode, tok + 1024, sizeof tok - 1024, why, sizeof why) == OCW_ERR_AUTH_EXPIRED);   /* once */
    client_close(&a);
    uint64_t uid = 0;
    CHECK(token_auth(tok, "not-the-verifier-of-this-challenge-at-all", &uid) == OCW_ERR_AUTH_INVALID_TOKEN);
    CHECK(token_auth(tok, ver, &uid) == 0 && uid == d.dee);

    /* With a second step, approving takes the code as well (AUTH.md §8.6): the
     * right password shows the step page, and the terminal is signed in only
     * once its code is in. */
    {
        uint8_t fkey[OCD_FACTOR_KEY_LEN], secret[OCD_TOTP_SECRET_LEN], sealed[OCD_TOTP_SEALED_LEN];
        memset(fkey, 0x6b, sizeof fkey);
        memset(secret, 0x21, sizeof secret);
        ocd_dbwriter_set_factor_key(d.d.dbw, fkey);
        CHECK(ocd_factor_seal(fkey, d.dee, secret, sealed) == 0);
        sqlite3 *db = NULL;
        CHECK(sqlite3_open(tpath("itest_dev.db"), &db) == SQLITE_OK);
        sqlite3_busy_timeout(db, 5000);
        sqlite3_stmt *st = NULL;
        sqlite3_prepare_v2(db, "INSERT INTO local_totp(user_id, secret, confirmed_at_ms) VALUES(?, ?, 1);", -1, &st, NULL);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)d.dee);
        sqlite3_bind_blob(st, 2, sealed, sizeof sealed, SQLITE_STATIC);
        CHECK(sqlite3_step(st) == SQLITE_DONE);
        sqlite3_finalize(st);
        sqlite3_close(db);
        client s2;
        CHECK(seam_open(&s2) == 0 && do_handshake(&s2) == 0);
        CHECK(device_begin(&s2, ch, dcode, sizeof dcode, ucode, sizeof ucode, &interval, &expires, vpath, sizeof vpath) == 0);
        snprintf(body, sizeof body, "code=%s&username=dee&password=pw-dee&action=approve", ucode);
        CHECK(web_call("POST", "/device", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
        char ticket[64], code[8];
        CHECK(oc_test_page_is(resp, "step") && ticket_of(resp, ticket, sizeof ticket));
        CHECK(strstr(resp, "action=\"signin/verify\"") != NULL);
        CHECK(poll_waiting(device_poll(&s2, dcode, tok, sizeof tok, why, sizeof why), why, 15));
        snprintf(code, sizeof code, "%06u", ocd_totp_code(secret, sizeof secret, (uint64_t)ocs_clock_wall_s() / OCD_TOTP_STEP_S));
        CHECK(web_verify(ticket, code, NULL, 0, resp, sizeof resp) == 200);
        CHECK(oc_test_page_is(resp, "device-done") && oc_test_page_result(resp, "approved"));
        /* Approved: the next poll collects it, however soon (devicecodes.c). */
        CHECK(device_poll(&s2, dcode, tok, sizeof tok, why, sizeof why) == 0 && tok[0]);
        CHECK(token_auth(tok, ver, &uid) == 0 && uid == d.dee);
        client_close(&s2);
        sqlite3_open(tpath("itest_dev.db"), &db);
        sqlite3_busy_timeout(db, 5000);
        sqlite3_exec(db, "DELETE FROM local_totp;", NULL, NULL, NULL);
        sqlite3_close(db);
    }

    /* "That wasn't me": the terminal is told, once. */
    client b;
    CHECK(seam_open(&b) == 0 && do_handshake(&b) == 0);
    CHECK(device_begin(&b, ch, dcode, sizeof dcode, ucode, sizeof ucode, &interval, &expires, vpath, sizeof vpath) == 0);
    snprintf(body, sizeof body, "code=%s&action=deny", ucode);
    CHECK(web_call("POST", "/device", GOOD_ORIGIN, FORM, body, resp, sizeof resp) == 200);
    CHECK(oc_test_page_is(resp, "device-done") && oc_test_page_result(resp, "denied"));
    CHECK(device_poll(&b, dcode, tok, sizeof tok, why, sizeof why) == OCW_ERR_AUTH_DENIED);
    CHECK(device_poll(&b, dcode, tok, sizeof tok, why, sizeof why) == OCW_ERR_AUTH_EXPIRED);
    /* One source keeps at most five waiting. */
    for (int i = 0; i < 5; i++)
        CHECK(device_begin(&b, ch, dcode, sizeof dcode, ucode, sizeof ucode, &interval, &expires, vpath, sizeof vpath) == 0);
    CHECK(device_begin(&b, ch, dcode, sizeof dcode, ucode, sizeof ucode, &interval, &expires, vpath, sizeof vpath) ==
          OCW_ERR_AUTH_RATE_LIMITED);
    client_close(&b);
    /* Codes cannot be walked: ten wrong lookups a minute, then refused. */
    for (int i = 0; i < 10; i++)
        CHECK(web_call("GET", "/device?code=BBBB-BBBB", NULL, NULL, NULL, resp, sizeof resp) == 200 &&
              oc_test_page_is(resp, "device-code") && oc_test_page_error(resp, "device-unknown"));
    CHECK(web_call("GET", "/device?code=BBBB-BBBB", NULL, NULL, NULL, resp, sizeof resp) == 429);
    CHECK(oc_test_page_error(resp, "device-limited"));
    dev_daemon_stop(&d);

    /* A code's life runs out: alive inside it, then the loop's clock is
     * advanced past it. */
    const uint64_t life = 3000;
    CHECK(dev_daemon_start(&d, life) == 0);
    client e;
    CHECK(seam_open(&e) == 0 && do_handshake(&e) == 0);
    CHECK(device_begin(&e, ch, dcode, sizeof dcode, ucode, sizeof ucode, &interval, &expires, vpath, sizeof vpath) == 0);
    snprintf(path, sizeof path, "/device?code=%s", ucode);
    CHECK(web_call("GET", path, NULL, NULL, NULL, resp, sizeof resp) == 200 &&
          oc_test_page_is(resp, "device-confirm"));                       /* alive, inside its life */
    ocs_clock_advance(life + 200);                                        /* its life passes */
    CHECK(device_poll(&e, dcode, tok, sizeof tok, why, sizeof why) == OCW_ERR_AUTH_EXPIRED);
    CHECK(web_call("GET", path, NULL, NULL, NULL, resp, sizeof resp) == 200 &&
          oc_test_page_error(resp, "device-unknown"));
    client_close(&e);
    dev_daemon_stop(&d);
}
/* Voice input absent (REQ-300): it is not offered, a segment is refused, and the
 * rest of the daemon serves on -- the chunks and end of the refused segment are
 * not an error of their own. */
static void voice_input_refused(client *a, uint8_t tag) {
    CHECK(g_auth_stt == 0 && g_auth_stt_max_ms == 0);
    uint16_t code = 0;
    stt_send(a, 1, OCW_STT_MODE_PTT, OCD_DEFAULT_CHANNEL, 0, tag, 1600, 1, 1);
    CHECK(stt_await(a, 1, NULL, 0, NULL, &code, NULL, 0) == 0 && code == OCW_ERR_STT_UNAVAILABLE);
    uint8_t buf[128];
    ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s = {0};
    s.channel_id = OCD_DEFAULT_CHANNEL;
    memset(s.idem, tag + 1, OCW_IDEM_SIZE);
    s.body = ocw_slice_str("typed instead");
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK);
    CHECK(send_frame(a, buf, w.len) == 0);
    int acked = 0;
    for (int i = 0; i < 20 && !acked; i++) {
        ocw_header hdr;
        ocw_rbuf p;
        CHECK(read_frame(a, &hdr, &p) == 0);
        acked = hdr.msg_type == OCW_MSG_SEND_ACK;
    }
    CHECK(acked);
}

/* Voice input and read-aloud absent, on a daemon of their own. Voice input
 * turned off by the operator, or with no engine -- which is how a daemon whose
 * recognizer data is missing or does not match runs (main.c hands the loop
 * none); each is the configuration the loop is started with. Read-aloud not
 * running (READ-ALOUD.md §6): with no engine set -- the way the test build
 * stands in for a daemon built without it, which refuses through the same code
 * -- a message's speech and a voice's preview are each refused TTS_UNAVAILABLE,
 * naming the message asked about (0 for the preview), and the connection stays
 * open: the next request on it is answered. */
static void test_voice_input_absent(void) {
    setenv("OPENCHIME_STT", "0", 1);
    ocd_netloop_set_tts(NULL);
    daemon_t own;
    CHECK(own_begin(&own, "itest_absent.db") == 0);
    if (own.dbw) CHECK(ocd_dbwriter_register_local(own.dbw, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB) != 0);

    client a;
    CHECK(seam_open(&a) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    voice_input_refused(&a, 0x71);   /* turned off by the operator */
    client_close(&a);

    /* Read-aloud, on a connection of its own. */
    CHECK(seam_open(&a) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    uint64_t mid = say_something(&a, OCD_DEFAULT_CHANNEL, "Nobody will hear this.", 0x73);
    CHECK(mid != 0);
    /* Each refusal names what was asked for. */
    for (int k = 0; k < 2; k++) {
        uint8_t buf[128];
        ocw_wbuf w;
        ocw_wbuf_init(&w, buf, sizeof buf);
        if (k == 0) {
            ocw_audio_get ag = { mid };
            CHECK(ocw_encode_audio_get(&w, OCW_PROTOCOL_VERSION, &ag) == OCW_OK);
        } else {
            ocw_voice_preview_get vp = { ocw_slice_str("test-voice-f"), 0 };
            CHECK(ocw_encode_voice_preview_get(&w, OCW_PROTOCOL_VERSION, &vp) == OCW_OK);
        }
        CHECK(send_frame(&a, buf, w.len) == 0);
        ocw_header hdr;
        ocw_rbuf p;
        CHECK(read_frame(&a, &hdr, &p) == 0);
        CHECK(hdr.msg_type == OCW_MSG_ERROR);
        ocw_error e;
        CHECK(ocw_decode_error(&p, &e) == OCW_OK);
        CHECK(e.code == OCW_ERR_TTS_UNAVAILABLE && !e.fatal && e.context.len == 8);
        uint64_t named = 0;
        for (size_t i = 0; e.context.len == 8 && i < 8; i++) named = named << 8 | e.context.ptr[i];
        CHECK(named == (k == 0 ? mid : 0));
    }
    /* And by the helpers a listener uses, asked again on the same connection. */
    uint16_t code = 0;
    CHECK(fetch_audio(&a, mid, NULL, &code) == 0 && code == OCW_ERR_TTS_UNAVAILABLE);
    CHECK(fetch_preview(&a, "test-voice-f", NULL, &code) == 0 && code == OCW_ERR_TTS_UNAVAILABLE);
    /* Still open: the next request is answered. */
    CHECK(say_something(&a, OCD_DEFAULT_CHANNEL, "Typed instead.", 0x74) != 0);
    client_close(&a);

    /* No engine, the setting on: the loop started again with that. */
    unsetenv("OPENCHIME_STT");
    ocd_netloop_set_stt(NULL);
    char cfgerr[128];
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    ocd_netloop_seam_stop(own.t);
    own.t = own.dbw ? ocd_netloop_seam_start(own.dbw) : NULL;
    CHECK(own.t != NULL);
    client b;
    CHECK(seam_open(&b) == 0);
    CHECK(do_handshake(&b) == 0);
    CHECK(do_auth(&b, "alice", "pw-alice", &ua) == 0);
    voice_input_refused(&b, 0x75);
    client_close(&b);

    ocd_netloop_set_stt(&STUB_STT);
    ocd_netloop_set_tts(&STUB_TTS);
    own_end(&own);
}

/* The export of a video message over the wire (ARCH-135). Off -- the setting
 * off, or on in a daemon without the codecs, which is how the test build stands
 * in for one built without EXPORT=1 -- it is not offered and EXPORT_GET is
 * refused EXPORT_UNAVAILABLE, naming the attachment, with the connection kept.
 * On, with the stub codecs: EXPORT_INFO, EXPORT_CHUNKs and EXPORT_END carry
 * exactly the copy the worker stored, and asked again it is served from the
 * cache. Its own daemon and database each time. */
static uint64_t read_export(client *c, uint64_t aid, uint8_t **bytes, uint16_t *code) {
    ocw_header hdr;
    ocw_rbuf p;
    *code = 0;
    if (bytes) *bytes = NULL;
    do {
        if (read_frame(c, &hdr, &p) != 0) return 0;
    } while (hdr.msg_type == OCW_MSG_BROADCAST);
    if (hdr.msg_type == OCW_MSG_ERROR) {
        ocw_error e;
        CHECK(ocw_decode_error(&p, &e) == OCW_OK);
        CHECK(!e.fatal && e.context.len == 8);
        uint64_t named = 0;
        for (size_t i = 0; e.context.len == 8 && i < 8; i++) named = named << 8 | e.context.ptr[i];
        CHECK(named == aid);
        *code = e.code;
        return 0;
    }
    CHECK(hdr.msg_type == OCW_MSG_EXPORT_INFO);
    ocw_export_info ei;
    CHECK(ocw_decode_export_info(&p, &ei) == OCW_OK && ei.attachment_id == aid);
    uint8_t *all = malloc(ei.total_size ? ei.total_size : 1);
    uint64_t got = 0;
    uint32_t seq = 0;
    for (;;) {
        CHECK(read_frame(c, &hdr, &p) == 0);
        if (hdr.msg_type == OCW_MSG_EXPORT_END) {
            ocw_export_end ee;
            CHECK(ocw_decode_export_end(&p, &ee) == OCW_OK && ee.attachment_id == aid);
            break;
        }
        CHECK(hdr.msg_type == OCW_MSG_EXPORT_CHUNK);
        ocw_export_chunk ec;
        CHECK(ocw_decode_export_chunk(&p, &ec) == OCW_OK && ec.attachment_id == aid && ec.seq == seq++);
        if (all && got + ec.data.len <= ei.total_size) memcpy(all + got, ec.data.ptr, ec.data.len);
        got += ec.data.len;
    }
    CHECK(got == ei.total_size);
    if (bytes) *bytes = all; else free(all);
    return got;
}

/* The copies the daemon has recorded. */
static int export_rows(sqlite3 *db) {
    sqlite3_stmt *st = NULL;
    int rows = -1;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM exported_video;", -1, &st, NULL) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW) rows = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    return rows;
}

static uint64_t fetch_export(client *c, uint64_t aid, uint8_t **bytes, uint16_t *code) {
    uint8_t buf[64];
    ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_export_get eg = { aid };
    CHECK(ocw_encode_export_get(&w, OCW_PROTOCOL_VERSION, &eg) == OCW_OK);
    CHECK(send_frame(c, buf, w.len) == 0);
    return read_export(c, aid, bytes, code);
}

/* mode 0: setting off; 1: setting on, no codecs; 2: on, the stub codecs. */
static void export_wire(int mode) {
    setenv("OPENCHIME_H264_EXPORT", mode ? "on" : "off", 1);
    ocd_netloop_set_export(mode == 2 ? &ocd_export_stub_codecs : NULL);
    char cfgerr[128];
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);   /* the setting, as the daemon reads it at start */
    daemon_t own;
    CHECK(daemon_start(&own, "itest_export.db") == 0);
    ocd_dbwriter *dbw2 = own.dbw;
    CHECK(dbw2 != NULL);
    if (!dbw2) { ocd_netloop_set_export(NULL); unsetenv("OPENCHIME_H264_EXPORT"); return; }
    g_d = &own;
    uint64_t alice_id = ocd_dbwriter_register_local(dbw2, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB);
    CHECK(alice_id != 0);

    client a;
    CHECK(seam_open(&a) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(g_auth_export == (mode == 2));
    uint64_t mid = say_something(&a, OCD_DEFAULT_CHANNEL, "A clip.", 0x75);
    CHECK(mid != 0);

    /* A video message: its row, its media row and its bytes, put in place. */
    const uint64_t aid = 0x5150;
    size_t len = 0;
    uint8_t *src = NULL;
    {
        ocm_mp4_writer *mw = ocm_mp4_writer_open(320, 240);
        uint8_t v[64], au[24];
        memset(v, 0x5A, sizeof v);
        memset(au, 0x6B, sizeof au);
        for (int i = 0; i < 12; i++) {
            ocm_mp4_write_video(mw, v, sizeof v, (int64_t)i * 33333, i == 0);
            ocm_mp4_write_audio(mw, au, sizeof au, 960);
        }
        uint32_t ms;
        CHECK(ocm_mp4_writer_finish(mw, &src, &len, &ms) == 0);
    }
    char blobs[700];
    snprintf(blobs, sizeof blobs, "%s/blobs", tpath("data"));
    ocd_blobstore *bs = ocd_blobstore_open(blobs, NULL);
    CHECK(bs != NULL);
    if (bs && src) {
        ocd_blob_writer *bw = ocd_blob_put_begin(bs, "0000000000005150", len);
        CHECK(bw && ocd_blob_put_chunk(bw, src, len) == 0 && ocd_blob_put_commit(bw) == 0);
    }
    free(src);
    sqlite3 *db = NULL;
    CHECK(sqlite3_open(tpath("itest_export.db"), &db) == SQLITE_OK);
    sqlite3_busy_timeout(db, 5000);
    char sql[600];
    snprintf(sql, sizeof sql,
             "INSERT INTO attachments(id, channel_id, message_id, uploader_id, storage_key, filename, mime, size,"
             " sha256, created_at_ms) VALUES(%llu, %d, %llu, %llu, '0000000000005150', 'v.mp4', 'video/mp4', %zu, x'00', 1);"
             "INSERT INTO attachment_media(attachment_id, kind, duration_ms, width, height, poster_id, created_at_ms)"
             " VALUES(%llu, 1, 400, 320, 240, NULL, 1);",
             (unsigned long long)aid, OCD_DEFAULT_CHANNEL, (unsigned long long)mid, (unsigned long long)alice_id, len,
             (unsigned long long)aid);
    CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);

    uint16_t code = 0;
    if (mode != 2) {
        /* Refused by name, and the connection kept: the next request is answered. */
        CHECK(fetch_export(&a, aid, NULL, &code) == 0 && code == OCW_ERR_EXPORT_UNAVAILABLE);
        CHECK(say_something(&a, OCD_DEFAULT_CHANNEL, "Still here.", 0x76) != 0);
    } else {
        uint8_t *got = NULL;
        uint64_t n = fetch_export(&a, aid, &got, &code);
        CHECK(n > 0 && code == 0);
        /* The bytes are the copy the worker stored, under its key. */
        char key[OCD_EXPORT_KEY_MAX];
        ocd_export_copy_key(&ocd_export_stub_codecs, aid, key, sizeof key);
        uint64_t stored = 0;
        ocd_blob_reader *rd = bs ? ocd_blob_get_begin(bs, key, &stored) : NULL;
        CHECK(rd && stored == n);
        uint8_t *want = malloc(n ? n : 1);
        uint64_t at = 0;
        long k;
        while (rd && want && at < n && (k = ocd_blob_get_chunk(rd, want + at, n - at)) > 0) at += (uint64_t)k;
        if (rd) ocd_blob_get_close(rd);
        CHECK(got && want && at == n && memcmp(got, want, n) == 0);
        free(want);
        /* Asked again, the same copy, from the cache once its row is written. */
        ocd_netloop_seam_pump(own.t);          /* the row, written */
        CHECK(export_rows(db) == 1);
        uint8_t *again = NULL;
        CHECK(fetch_export(&a, aid, &again, &code) == n && code == 0 && again && memcmp(again, got, n) == 0);
        free(again);
        free(got);
        /* A message that is not a video, and one that does not exist. */
        CHECK(fetch_export(&a, 0x9999, NULL, &code) == 0 && code == OCW_ERR_UNKNOWN_ATTACHMENT);
    }
    sqlite3_close(db);
    if (bs) ocd_blobstore_close(bs);
    client_close(&a);
    daemon_stop(&own);
    g_d = NULL;
    ocd_netloop_set_export(NULL);
    unsetenv("OPENCHIME_H264_EXPORT");
}
static void test_export_off(void)       { export_wire(0); }   /* the setting off */
static void test_export_no_codecs(void) { export_wire(1); }   /* on, no codecs */
static void test_export_stub(void)      { export_wire(2); }   /* on, the stub codecs */

/* The heavy work's memory budget over the wire (heavy_budget.h): with the
 * budget held, a read-aloud render and an export each wait, and whoever asked
 * is told HEAVY_QUEUED naming what they asked for; USAGE counts them; when the
 * memory frees, the render is granted first and the export waits on, and each
 * then arrives whole. */
static int read_until(client *c, uint16_t type, ocw_rbuf *out) {
    ocw_header hdr;
    /* A worker's word is delivered by the pump after the step that made it:
     * nothing yet, the loop runs again before giving up. */
    for (int i = 0, idle = 0; i < 64 && idle < 4; i++) {
        if (read_frame(c, &hdr, out) != 0) { idle++; seam_work(c->d); continue; }
        if (hdr.msg_type == type) return 0;
    }
    return -1;
}

static void test_heavy_budget_wire(void) {
    setenv("OPENCHIME_H264_EXPORT", "on", 1);
    ocd_netloop_set_export(&ocd_export_stub_codecs);
    char cfgerr[128];
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    daemon_t own;
    CHECK(daemon_start(&own, "itest_heavy.db") == 0);
    if (!own.dbw) { ocd_netloop_set_export(NULL); unsetenv("OPENCHIME_H264_EXPORT"); return; }
    g_d = &own;
    uint64_t alice_id = ocd_dbwriter_register_local(own.dbw, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB);
    client a, b, c;
    uint64_t ua = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(seam_open(&b) == 0 && do_handshake(&b) == 0 && do_auth(&b, "alice", "pw-alice", &ua) == 0);
    CHECK(seam_open(&c) == 0 && do_handshake(&c) == 0 && do_auth(&c, "alice", "pw-alice", &ua) == 0);
    uint64_t mid = say_something(&a, OCD_DEFAULT_CHANNEL, "Read this when there is room.", 0x91);
    /* A video message to export, 320 by 240. */
    const uint64_t aid = 0x5151;
    size_t len = 0;
    uint8_t *src = NULL;
    {
        ocm_mp4_writer *mw = ocm_mp4_writer_open(320, 240);
        uint8_t v[64], au[24];
        memset(v, 0x5A, sizeof v); memset(au, 0x6B, sizeof au);
        for (int i = 0; i < 12; i++) { ocm_mp4_write_video(mw, v, sizeof v, (int64_t)i * 33333, i == 0); ocm_mp4_write_audio(mw, au, sizeof au, 960); }
        uint32_t ms;
        CHECK(ocm_mp4_writer_finish(mw, &src, &len, &ms) == 0);
    }
    char blobs[700];
    snprintf(blobs, sizeof blobs, "%s/blobs", tpath("data"));
    ocd_blobstore *bs = ocd_blobstore_open(blobs, NULL);
    if (bs && src) {
        ocd_blob_writer *bw = ocd_blob_put_begin(bs, "0000000000005151", len);
        CHECK(bw && ocd_blob_put_chunk(bw, src, len) == 0 && ocd_blob_put_commit(bw) == 0);
    }
    free(src);
    sqlite3 *db = NULL;
    CHECK(sqlite3_open(tpath("itest_heavy.db"), &db) == SQLITE_OK);
    sqlite3_busy_timeout(db, 5000);
    char sql[600];
    snprintf(sql, sizeof sql,
             "INSERT INTO attachments(id, channel_id, message_id, uploader_id, storage_key, filename, mime, size,"
             " sha256, created_at_ms) VALUES(%llu, %d, %llu, %llu, '0000000000005151', 'v.mp4', 'video/mp4', %zu, x'00', 1);"
             "INSERT INTO attachment_media(attachment_id, kind, duration_ms, width, height, poster_id, created_at_ms)"
             " VALUES(%llu, 1, 400, 320, 240, NULL, 1);",
             (unsigned long long)aid, OCD_DEFAULT_CHANNEL, (unsigned long long)mid, (unsigned long long)alice_id, len,
             (unsigned long long)aid);
    CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);

    /* A budget each fits alone, the two not together, held whole meanwhile: a
     * render of any text up to 4 KB, and half an export beside it. */
    uint64_t need_exp = ocd_heavy_est_export(320, 240), budget = ocd_heavy_est_tts(4096) + need_exp / 2;
    CHECK(need_exp > need_exp / 2 + 4096u * 300u);
    ocd_heavy *hb = ocd_heavy_new(budget);
    ocd_heavy_set_global(hb);
    ocd_heavy_ask blocker;
    CHECK(ocd_heavy_ask_for(hb, &blocker, OCD_HEAVY_CALLREC, budget) == 1);
    uint8_t buf[64];
    ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_audio_get ag = { mid };
    CHECK(ocw_encode_audio_get(&w, OCW_PROTOCOL_VERSION, &ag) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_export_get eg = { aid };
    CHECK(ocw_encode_export_get(&w, OCW_PROTOCOL_VERSION, &eg) == OCW_OK && send_frame(&b, buf, w.len) == 0);
    /* Each is told it waits, naming what it asked for. */
    ocw_rbuf p;
    ocw_heavy_queued hq;
    CHECK(read_until(&a, OCW_MSG_HEAVY_QUEUED, &p) == 0 && ocw_decode_heavy_queued(&p, &hq) == OCW_OK &&
          hq.kind == OCW_HEAVY_KIND_TTS && hq.id == mid);
    CHECK(read_until(&b, OCW_MSG_HEAVY_QUEUED, &p) == 0 && ocw_decode_heavy_queued(&p, &hq) == OCW_OK &&
          hq.kind == OCW_HEAVY_KIND_EXPORT && hq.id == aid);
    /* USAGE says so: the budget, what is held, one waiting in each. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_usage_req ur = { 7 };
    CHECK(ocw_encode_usage_req(&w, OCW_PROTOCOL_VERSION, &ur) == OCW_OK && send_frame(&c, buf, w.len) == 0);
    {
        static ocw_usage_day od[OCW_USAGE_MAX_DAYS]; static ocw_usage_week ow[OCW_USAGE_MAX_WEEKS];
        static ocw_usage_channel oc[OCW_USAGE_TOP_CHANNELS];
        ocw_usage us;
        CHECK(read_until(&c, OCW_MSG_USAGE, &p) == 0 && ocw_decode_usage(&p, &us, od, ow, oc) == OCW_OK);
        CHECK(us.heavy_budget_mb == (uint32_t)(budget >> 20) && us.heavy_held_mb >= us.heavy_budget_mb &&
              us.heavy_waiting[OCD_HEAVY_TTS] == 1 && us.heavy_waiting[OCD_HEAVY_EXPORT] == 1);
    }
    /* Someone else asks for the same speech while it waits: told at once. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_audio_get(&w, OCW_PROTOCOL_VERSION, &ag) == OCW_OK && send_frame(&c, buf, w.len) == 0);
    CHECK(read_until(&c, OCW_MSG_HEAVY_QUEUED, &p) == 0 && ocw_decode_heavy_queued(&p, &hq) == OCW_OK &&
          hq.kind == OCW_HEAVY_KIND_TTS && hq.id == mid);
    /* Memory frees: the render is granted first; the export waits on. */
    ocd_heavy_release(hb, &blocker);
    ocd_heavy_status st;
    ocd_heavy_status_get(hb, &st);
    CHECK(st.waiting[OCD_HEAVY_TTS] == 0 && st.waiting[OCD_HEAVY_EXPORT] == 1);
    uint16_t code = 0;
    CHECK(read_audio(&a, mid, NULL, &code) > 0 && code == 0);
    CHECK(read_audio(&c, mid, NULL, &code) > 0 && code == 0);
    CHECK(read_export(&b, aid, NULL, &code) > 0 && code == 0);   /* then the export, once the render is done */
    ocd_heavy_status_get(hb, &st);
    CHECK(st.held == 0 && st.waiting[OCD_HEAVY_EXPORT] == 0);

    sqlite3_close(db);
    if (bs) ocd_blobstore_close(bs);
    client_close(&a); client_close(&b); client_close(&c);
    daemon_stop(&own);
    g_d = NULL;
    ocd_heavy_set_global(NULL);
    ocd_heavy_free(hb);
    ocd_netloop_set_export(NULL);
    unsetenv("OPENCHIME_H264_EXPORT");
}

/* Summaries over the wire (REQ-310, ARCH-116): the "summarize" capability is
 * told only when the worker is wired; a SUMMARIZE is built by the worker (a stub
 * model here) and answered with SUMMARY; asked again it comes from the store
 * without the model; an edit purges it and the next request builds again; with
 * no worker the answer is UNAVAILABLE. Its own daemon and database, so the
 * shared one's channel history does not enter the summary. */
/* The stub model. `during`, when set, is what happens while its next run is
 * under way -- the model busy, as a real one is for minutes -- done once, on
 * this thread, from inside the run; after it, a run whose request was
 * cancelled meanwhile stops at the gate, as a real one does at its next pause. */
typedef struct {
    int    calls;
    int    stopped;                 /* runs that stopped at the gate */
    void (*during)(void *ctx);
    void  *ctx;
    char   prompt[8192];            /* everything the last run was asked, for what went in */
    int    saw_file;                /* prompts that carried the file test's marker */
} sum_stub;
/* The stub model's overview, as summary_doc_ok expects it back. */
#define STUB_OVERVIEW "The ship date was set."
static void *sstub_open(void *ctx, char *err, size_t cap) { (void)err; (void)cap; return ctx; }
static void sstub_close(void *h) { (void)h; }
static int sstub_run(void *h, const char *system, const char *user, const char *grammar, int max_out,
                     ocd_sum_gate_fn gate, void *gctx, char **out, ocd_sum_run_stats *st, char *err, size_t cap) {
    (void)max_out; (void)err; (void)cap;
    sum_stub *s = h;
    s->calls++;
    snprintf(s->prompt, sizeof s->prompt, "%s\n%s", system ? system : "", user ? user : "");
    if (user && strstr(user, "PLUMBER-QUOTE-7")) s->saw_file++;
    if (s->during) {
        void (*during)(void *) = s->during;
        s->during = NULL;
        during(s->ctx);
        if (gate && gate(gctx)) { s->stopped++; return -1; }
    }
    if (st) memset(st, 0, sizeof *st);
    *out = strdup(grammar && strstr(grammar, "note ::=")   /* contract: the summary grammar's rule name */
                  ? "- [1] decision | Shipping | " STUB_OVERVIEW "\n"
                  : "Overview: [1] " STUB_OVERVIEW "\n## Shipping\n[1] " STUB_OVERVIEW "\n- [1] Ship on Friday\n");
    return 0;
}
static int sq_cpu(void *c, uint64_t *b, uint64_t *t) { (void)c; static uint64_t n; n += 100; *b = 0; *t = n; return 0; }
static int sq_mem(void *c, uint64_t *m) { (void)c; *m = 1u << 20; return 0; }
static int sq_net(void *c, uint64_t *n) { (void)c; *n = 0; return 0; }
static uint64_t sq_now(void *c) { (void)c; static uint64_t t; t += OCD_SUM_LOAD_SAMPLE_MS; return t; }
static ocd_dbwriter *g_sum_dbw;
static int sq_store(void *ctx, const ocd_sum_answer *a, ocd_sum_new *nodes, int n) {
    (void)ctx;
    return ocd_dbwriter_sum_store(g_sum_dbw, a, nodes, n);
}
static int sq_take(void *ctx, int64_t row) {
    (void)ctx;
    return ocd_dbwriter_sum_take(g_sum_dbw, row);
}

/* The requests in the summary queue a connection watches: none once the writer
 * has taken a DETACH, or a closed connection's drop. -1 if unread. */
static int sum_watched(void) {
    sqlite3 *db = NULL;
    int watched = -1;
    if (sqlite3_open_v2(tpath("itest_sum.db"), &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM summary_requests WHERE conn_id<>0;", -1, &st, NULL) ==
                SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
            watched = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    return watched;
}
/* The queue's rows, the notices, and the notices not yet seen. */
static void sum_counts(int *left, int *notices, int *unseen) {
    sqlite3 *ndb = NULL;
    if (sqlite3_open_v2(tpath("itest_sum.db"), &ndb, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK) {
        sqlite3_stmt *ns = NULL;
        if (sqlite3_prepare_v2(ndb, "SELECT (SELECT COUNT(*) FROM summary_requests), (SELECT COUNT(*) FROM "
                                    "summary_notices), (SELECT COUNT(*) FROM summary_notices WHERE seen_at_ms IS "
                                    "NULL);", -1, &ns, NULL) == SQLITE_OK && sqlite3_step(ns) == SQLITE_ROW) {
            *left = sqlite3_column_int(ns, 0);
            *notices = sqlite3_column_int(ns, 1);
            *unseen = sqlite3_column_int(ns, 2);
        }
        sqlite3_finalize(ns);
    }
    sqlite3_close(ndb);
}

/* A SUMMARY's body for the one message the stub summarizes: summary.overview
 * the stub's own words, one poster with an id, a count of one, and a source. */
static int summary_doc_ok(const char *body) {
    oct_json d;
    if (oct_json_parse(&d, body, strlen(body)) != 0) return 0;
    char text[256] = "";
    uint64_t count = 0;
    int sum = oct_json_get(&d, 0, "summary");
    int ov = sum >= 0 ? oct_json_get(&d, sum, "overview") : -1;
    int po = oct_json_get(&d, 0, "posters"), ct = oct_json_get(&d, 0, "count"), so = oct_json_get(&d, 0, "sources");
    int ok = ov >= 0 && oct_json_get_str(&d, ov, "text", text, sizeof text) == 0 &&
             strcmp(text, STUB_OVERVIEW) == 0 &&
             po >= 0 && d.t[po].type == JSMN_ARRAY && d.t[po].size == 1 && oct_json_get(&d, po + 1, "id") >= 0 &&
             ct >= 0 && oct_json_u64(&d, ct, &count) == 0 && count == 1 &&
             so >= 0 && d.t[so].type == JSMN_OBJECT && d.t[so].size >= 1;
    oct_json_free(&d);
    return ok;
}

/* The rows of the summary queue (summary_requests): -1 if unread. */
static int sum_rows(void) {
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    int rows = -1;
    if (sqlite3_open_v2(tpath("itest_sum.db"), &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK &&
        sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM summary_requests;", -1, &st, NULL) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW)
        rows = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    sqlite3_close(db);
    return rows;
}

/* What a test does on connection `c` while the model builds (sum_stub's
 * `during`): `frame` sent, if given (`sent` 1 when it was); the connection
 * closed, with `close_it`; the SUMMARY_QUEUED for `queued_req` read, if not 0,
 * its position in `queued_pos` (-1 when none came); each request in `cancel`
 * cancelled in turn, and its SUMMARY read, `cancelled` 1 when that said
 * CANCELLED (-1 when it said anything else, 0 when none came); then the queue's
 * rows, and how many of them a connection watches. */
typedef struct {
    client        *c;
    const uint8_t *frame;
    size_t         len;
    int            close_it;
    uint32_t       queued_req;
    uint32_t       cancel[2];
    int            n_cancel;
    int            sent, queued_pos, cancelled[2], rows, watched;
} sum_meanwhile;

static void sum_meanwhile_run(void *ctx) {
    sum_meanwhile *m = ctx;
    if (m->frame) m->sent = send_frame(m->c, m->frame, m->len) == 0;
    if (m->close_it) client_close(m->c);
    m->queued_pos = -1;
    for (int i = 0; m->queued_req && i < 100 && m->queued_pos < 0; i++) {
        ocw_header hdr;
        ocw_rbuf p;
        if (read_frame(m->c, &hdr, &p) != 0) break;
        ocw_summary_queued qq;
        if (hdr.msg_type == OCW_MSG_SUMMARY_QUEUED && ocw_decode_summary_queued(&p, &qq) == OCW_OK &&
            qq.req_id == m->queued_req)
            m->queued_pos = qq.position;
    }
    for (int k = 0; k < m->n_cancel; k++) {
        uint8_t buf[64];
        ocw_wbuf w;
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_summary_req cr = { m->cancel[k] };
        if (ocw_encode_summary_req(&w, OCW_PROTOCOL_VERSION, OCW_MSG_SUMMARY_CANCEL, &cr) != OCW_OK ||
            send_frame(m->c, buf, w.len) != 0) continue;
        for (int i = 0; i < 100 && !m->cancelled[k]; i++) {
            ocw_header hdr;
            ocw_rbuf p;
            ocw_summary sm;
            if (read_frame(m->c, &hdr, &p) != 0) break;
            if (hdr.msg_type == OCW_MSG_SUMMARY && ocw_decode_summary(&p, &sm) == OCW_OK && sm.req_id == m->cancel[k])
                m->cancelled[k] = sm.status == OCW_SUM_CANCELLED ? 1 : -1;
        }
    }
    m->rows = sum_rows();
    m->watched = sum_watched();
}

/* `q` sent, and its SUMMARY_QUEUED read: it is in the queue. 0, or -1. */
static int sum_ask(client *c, const ocw_summarize *q) {
    uint8_t buf[128];
    ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    if (ocw_encode_summarize(&w, OCW_PROTOCOL_VERSION, q) != OCW_OK || send_frame(c, buf, w.len) != 0) return -1;
    for (int i = 0; i < 100; i++) {
        ocw_header hdr;
        ocw_rbuf p;
        ocw_summary_queued qq;
        if (read_frame(c, &hdr, &p) != 0) return -1;
        if (hdr.msg_type == OCW_MSG_SUMMARY_QUEUED && ocw_decode_summary_queued(&p, &qq) == OCW_OK && qq.req_id == q->req_id) return 0;
    }
    return -1;
}

/* How many times `c` is sent request `req`'s summary, made, among all it is sent
 * before a list it then asks for. */
static int sum_got(client *c, uint32_t req) {
    uint8_t buf[64];
    ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    if (ocw_encode_list_invites(&w, OCW_PROTOCOL_VERSION) != OCW_OK || send_frame(c, buf, w.len) != 0) return -1;
    int got = 0;
    for (int i = 0; i < 300; i++) {
        ocw_header hdr;
        ocw_rbuf p;
        ocw_summary sm;
        if (read_frame(c, &hdr, &p) != 0) return -1;
        if (hdr.msg_type == OCW_MSG_SUMMARY && ocw_decode_summary(&p, &sm) == OCW_OK && sm.req_id == req && sm.status == OCW_SUM_OK) got++;
        if (hdr.msg_type == OCW_MSG_INVITE_LIST || hdr.msg_type == OCW_MSG_ERROR) return got;
    }
    return -1;
}

/* One step of the summary worker, here: the oldest request built, with
 * whatever the stub does meanwhile. A read inside it does not step the worker
 * again (seam_work). 1 when it built one. */
static int sum_step(ocd_sum_worker *wk) {
    g_in_sum_step = 1;
    int r = ocd_sum_worker_step(wk, ocs_clock_mono_ms());
    g_in_sum_step = 0;
    return r;
}

static int summarize_await(client *c, uint32_t req, uint8_t scope, ocw_summary *out, char *body, size_t cap) {
    uint8_t buf[128];
    ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_summarize sm = { req, OCD_DEFAULT_CHANNEL, scope, 0, 0, 0, 0 };
    if (ocw_encode_summarize(&w, OCW_PROTOCOL_VERSION, &sm) != OCW_OK || send_frame(c, buf, w.len) != 0) return -1;
    for (int i = 0; i < 50; i++) {
        ocw_header hdr;
        ocw_rbuf p;
        if (read_frame(c, &hdr, &p) != 0) return -1;
        if (hdr.msg_type != OCW_MSG_SUMMARY) continue;
        if (ocw_decode_summary(&p, out) != OCW_OK || out->req_id != req) return -1;
        snprintf(body, cap, "%.*s", (int)out->body.len, (const char *)out->body.ptr);
        return 0;
    }
    return -1;
}

/* A thread's summary (OCW_SUM_THREAD): its root and every reply. */
static int summarize_thread_await(client *c, uint32_t req, uint64_t root, ocw_summary *out, char *body, size_t cap) {
    uint8_t buf[128];
    ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_summarize sm = { req, OCD_DEFAULT_CHANNEL, OCW_SUM_THREAD, 0, 0, root, 0 };
    if (ocw_encode_summarize(&w, OCW_PROTOCOL_VERSION, &sm) != OCW_OK || send_frame(c, buf, w.len) != 0) return -1;
    for (int i = 0; i < 50; i++) {
        ocw_header hdr;
        ocw_rbuf p;
        if (read_frame(c, &hdr, &p) != 0) return -1;
        if (hdr.msg_type != OCW_MSG_SUMMARY) continue;
        if (ocw_decode_summary(&p, out) != OCW_OK || out->req_id != req) return -1;
        snprintf(body, cap, "%.*s", (int)out->body.len, (const char *)out->body.ptr);
        return 0;
    }
    return -1;
}

/* A text file's summary (OCW_SUM_FILE, REQ-310): a snippet summarised from its
 * text, which the engine is given; asked again, the stored one, the engine not
 * called; an image, and a file in a conversation the asker cannot read, refused. */
static int summarize_file(client *c, uint32_t req, uint64_t aid, ocw_summary *out, char *body, size_t cap) {
    uint8_t buf[128];
    ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_summarize sm = { req, OCD_DEFAULT_CHANNEL, OCW_SUM_FILE, 0, 0, 0, aid };
    if (ocw_encode_summarize(&w, OCW_PROTOCOL_VERSION, &sm) != OCW_OK || send_frame(c, buf, w.len) != 0) return -1;
    for (int i = 0; i < 50; i++) {
        ocw_header hdr;
        ocw_rbuf p;
        if (read_frame(c, &hdr, &p) != 0) return -1;
        if (hdr.msg_type != OCW_MSG_SUMMARY) continue;
        if (ocw_decode_summary(&p, out) != OCW_OK || out->req_id != req) return -1;
        snprintf(body, cap, "%.*s", (int)out->body.len, (const char *)out->body.ptr);
        return 0;
    }
    return -1;
}
static int reply_to(client *c, uint64_t root, uint8_t tag, const char *text) {
    uint8_t buf[512];
    ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send_reply r;
    memset(&r, 0, sizeof r);
    r.channel_id = OCD_DEFAULT_CHANNEL; r.parent_id = root; r.body = ocw_slice_str(text);
    memset(r.idem, tag, OCW_IDEM_SIZE);
    if (ocw_encode_send_reply(&w, OCW_PROTOCOL_VERSION, &r) != OCW_OK || send_frame(c, buf, w.len) != 0) return -1;
    for (int i = 0; i < 20; i++) {
        ocw_header hdr;
        ocw_rbuf p;
        if (read_frame(c, &hdr, &p) != 0) return -1;
        if (hdr.msg_type == OCW_MSG_SEND_ACK) return 0;
    }
    return -1;
}

static void test_summary_file(void) {
    daemon_t own;
    CHECK(own_begin(&own, "itest_sumf.db") == 0);
    if (!own.dbw) { own_end(&own); return; }
    uint64_t alice = ocd_dbwriter_register_local(own.dbw, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB);
    g_sum_dbw = own.dbw;
    sum_stub stub = {0};
    static ocd_sum_engine eng;
    eng.ctx = &stub; eng.version = "stub"; eng.open = sstub_open; eng.close = sstub_close; eng.run = sstub_run;
    static ocd_sum_probe quiet = { sq_cpu, sq_mem, sq_net, sq_now, NULL };
    ocd_sum_worker_cfg cfg;
    memset(&cfg, 0, sizeof cfg);
    static char sum_db[700];
    snprintf(sum_db, sizeof sum_db, "%s", tpath("itest_sumf.db"));
    cfg.db_path = sum_db; cfg.engine = &eng; cfg.probe = &quiet; cfg.sink.store = sq_store; cfg.sink.take = sq_take;
    char err[256] = "";
    ocd_sum_worker *wk = ocd_sum_worker_new(&cfg, err, sizeof err);
    CHECK(wk != NULL);
    ocd_netloop_set_summary(wk);
    g_sum_wk = wk;
    client a;
    uint64_t ua = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    uint64_t mid = say_something(&a, OCD_DEFAULT_CHANNEL, "Here is the quote.", 0x93);
    /* A snippet with its text in the blob store; an image; a file in a private
     * channel she is not in. */
    const char *text = "The plumber quoted 400 for the boiler. PLUMBER-QUOTE-7. Work starts Monday.";
    char blobs[700];
    snprintf(blobs, sizeof blobs, "%s/blobs", tpath("data"));
    ocd_blobstore *bs = ocd_blobstore_open(blobs, NULL);
    CHECK(bs != NULL);
    if (bs) {
        ocd_blob_writer *bw = ocd_blob_put_begin(bs, "0000000000006001", strlen(text));
        CHECK(bw && ocd_blob_put_chunk(bw, text, strlen(text)) == 0 && ocd_blob_put_commit(bw) == 0);
    }
    sqlite3 *db = NULL;
    CHECK(sqlite3_open(tpath("itest_sumf.db"), &db) == SQLITE_OK);
    sqlite3_busy_timeout(db, 5000);
    char sql[1400];
    snprintf(sql, sizeof sql,
             "INSERT INTO attachments(id, channel_id, message_id, uploader_id, storage_key, filename, mime, size, sha256, created_at_ms) "
             "VALUES(%u, %d, %llu, %llu, '0000000000006001', 'quote.txt', 'text/plain', %zu, x'00', 1);"
             "INSERT INTO attachments(id, channel_id, message_id, uploader_id, storage_key, filename, mime, size, sha256, created_at_ms) "
             "VALUES(%u, %d, %llu, %llu, '0000000000006002', 'p.png', 'image/png', 10, x'00', 1);"
             "INSERT INTO channels(id, kind, name, is_public, created_at_ms) VALUES(777, 'channel', 'secret', 0, 1);"
             "INSERT INTO attachments(id, channel_id, message_id, uploader_id, storage_key, filename, mime, size, sha256, created_at_ms) "
             "VALUES(%u, 777, %llu, %llu, '0000000000006003', 'q.txt', 'text/plain', 10, x'00', 1);",
             0x6001u, OCD_DEFAULT_CHANNEL, (unsigned long long)mid, (unsigned long long)alice, strlen(text),
             0x6002u, OCD_DEFAULT_CHANNEL, (unsigned long long)mid, (unsigned long long)alice,
             0x6003u, (unsigned long long)mid, (unsigned long long)alice);
    CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(db);
    ocw_summary sm;
    char body[4096];
    /* Summarised from its text. */
    CHECK(summarize_file(&a, 31, 0x6001, &sm, body, sizeof body) == 0 && sm.status == OCW_SUM_OK && sm.channel_id == OCD_DEFAULT_CHANNEL &&
          strstr(body, STUB_OVERVIEW) != NULL);
    CHECK(stub.saw_file >= 1);
    int calls = stub.calls;
    /* Asked again: the stored one, the engine not called. */
    CHECK(summarize_file(&a, 32, 0x6001, &sm, body, sizeof body) == 0 && sm.status == OCW_SUM_OK && strstr(body, STUB_OVERVIEW) != NULL);
    CHECK(stub.calls == calls);
    /* An image: not a text file. A file she cannot read: refused. */
    CHECK(summarize_file(&a, 33, 0x6002, &sm, body, sizeof body) == 0 && sm.status == OCW_SUM_UNAVAILABLE &&
          strstr(body, "text file") != NULL);
    CHECK(summarize_file(&a, 34, 0x6003, &sm, body, sizeof body) == 0 && sm.status == OCW_SUM_FORBIDDEN);
    CHECK(stub.calls == calls);
    client_close(&a);
    if (bs) ocd_blobstore_close(bs);
    g_sum_wk = NULL;
    if (wk) ocd_sum_worker_stop(wk);
    own_end(&own);
}

/* The daily recap (REQ-310), with the stub model and the held clock: three
 * channels chosen, one quiet and one the person has left; on a day not chosen
 * nothing; on a chosen day, at the time, one "Daily recap" in their
 * notes-to-self conversation naming exactly the channel with something new;
 * swept again the same day, nothing more. */
static uint64_t recap_chan(client *c, const char *name) {
    uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_channel cc = { ocw_slice_str(name), 1, {0}, {0} };
    CHECK(ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &cc) == OCW_OK && send_frame(c, buf, w.len) == 0);
    for (int i = 0; i < 20; i++) {
        ocw_header hdr; ocw_rbuf p;
        if (read_frame(c, &hdr, &p) != 0) return 0;
        ocw_channel_info ci;
        if (hdr.msg_type == OCW_MSG_CHANNEL_INFO && ocw_decode_channel_info(&p, &ci) == OCW_OK &&
            ci.name.len == strlen(name) && !memcmp(ci.name.ptr, name, ci.name.len)) return ci.channel_id;
    }
    return 0;
}
static int recap_set(client *c, uint16_t time_min, uint8_t days, const uint64_t *chs, int n) {
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_recap rc; memset(&rc, 0, sizeof rc);
    rc.time_min = time_min; rc.days = days; rc.count = (uint8_t)n;
    for (int i = 0; i < n; i++) rc.channels[i] = chs[i];
    if (ocw_encode_recap(&w, OCW_PROTOCOL_VERSION, OCW_MSG_RECAP_SET, &rc) != OCW_OK || send_frame(c, buf, w.len) != 0) return -1;
    for (int i = 0; i < 30; i++) {
        ocw_header hdr; ocw_rbuf p;
        if (read_frame(c, &hdr, &p) != 0) return -1;
        ocw_recap back;
        if (hdr.msg_type == OCW_MSG_RECAP && ocw_decode_recap(&p, &back) == OCW_OK)
            return back.count == n && back.days == days && back.time_min == time_min ? 0 : -1;
    }
    return -1;
}
static long long recap_q(const char *sql) {
    sqlite3 *db = NULL;
    long long v = -1;
    if (sqlite3_open(tpath("itest_recap.db"), &db) == SQLITE_OK) {
        sqlite3_busy_timeout(db, 5000);
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    return v;
}
static void test_daily_recap(void) {
    setenv("OPENCHIME_SUMMARY", "local", 1);
    char cfgerr[128];
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    daemon_t own;
    CHECK(own_begin(&own, "itest_recap.db") == 0);
    ocd_dbwriter *dbw2 = own.dbw;
    if (!dbw2) { own_end(&own); unsetenv("OPENCHIME_SUMMARY"); return; }
    CHECK(ocd_dbwriter_register_local(dbw2, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB) != 0);
    g_sum_dbw = dbw2;
    sum_stub stub = {0};
    static ocd_sum_engine eng;
    eng.ctx = &stub; eng.version = "stub"; eng.open = sstub_open; eng.close = sstub_close; eng.run = sstub_run;
    static ocd_sum_probe quiet = { sq_cpu, sq_mem, sq_net, sq_now, NULL };
    ocd_sum_worker_cfg cfg;
    memset(&cfg, 0, sizeof cfg);
    static char sum_db[700];
    snprintf(sum_db, sizeof sum_db, "%s", tpath("itest_recap.db"));
    cfg.db_path = sum_db; cfg.engine = &eng; cfg.probe = &quiet; cfg.sink.store = sq_store; cfg.sink.take = sq_take;
    char err[256] = "";
    ocd_sum_worker *wk = ocd_sum_worker_new(&cfg, err, sizeof err);
    CHECK(wk != NULL);
    ocd_netloop_set_summary(wk);
    g_sum_wk = wk;
    client a;
    uint64_t ua = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    uint64_t busy = recap_chan(&a, "recap-busy"), quiet_ch = recap_chan(&a, "recap-quiet"), left = recap_chan(&a, "recap-left");
    CHECK(busy && quiet_ch && left);
    CHECK(say_something(&a, busy, "The launch moved to Friday.", 0x31) != 0);
    CHECK(say_something(&a, left, "Something in a channel I will leave.", 0x32) != 0);
    {   /* and leaves the third */
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_channel_ref lr = { left };
        CHECK(ocw_encode_leave_channel(&w, OCW_PROTOCOL_VERSION, &lr) == OCW_OK && send_frame(&a, buf, w.len) == 0);
        seam_work(&own);
    }
    /* Today, by the daemon's clock at offset 0; the time already past. */
    int64_t now = (int64_t)ocs_clock_wall_ms();
    int today = (int)(((now / 86400000ll) % 7 + 4) % 7);
    uint64_t chs[2] = { busy, quiet_ch };
    CHECK(recap_set(&a, 0, (uint8_t)(0x7Fu & ~(1u << today)), chs, 2) == 0);   /* every day but today */
    ocd_dbwriter_sweep_now(dbw2);
    seam_work(&own);
    CHECK(recap_q("SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT) LIKE '**Daily recap**%'") == 0);
    CHECK(recap_q("SELECT recap_last_ms FROM users WHERE id=1") == 0);
    /* Today chosen, the left one with them: it is public, so still readable,
     * but they are no longer in it, so it is skipped. */
    uint64_t three[3] = { busy, quiet_ch, left };
    CHECK(recap_set(&a, 0, (uint8_t)(1u << today), three, 3) == 0);
    ocd_dbwriter_sweep_now(dbw2);
    for (int i = 0; i < 10; i++) seam_work(&own);
    CHECK(recap_q("SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT) LIKE '**Daily recap**%'") == 1);
    CHECK(recap_q("SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT) LIKE '%#recap-busy%' AND CAST(body AS TEXT) NOT LIKE '%#recap-quiet%' "
                  "AND CAST(body AS TEXT) NOT LIKE '%#recap-left%'") == 1);
    /* In their notes-to-self conversation: a DM whose only member is them. */
    CHECK(recap_q("SELECT COUNT(*) FROM messages m JOIN channels c ON c.id=m.channel_id WHERE c.kind='dm' AND "
                  "CAST(m.body AS TEXT) LIKE '**Daily recap**%' AND (SELECT COUNT(*) FROM channel_members cm WHERE cm.channel_id=c.id)=1") == 1);
    CHECK(recap_q("SELECT COUNT(*) FROM recap_runs") == 0 && recap_q("SELECT COUNT(*) FROM summary_requests") == 0);
    /* Swept again the same day: nothing more. */
    ocd_dbwriter_sweep_now(dbw2);
    for (int i = 0; i < 5; i++) seam_work(&own);
    CHECK(recap_q("SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT) LIKE '**Daily recap**%'") == 1);
    client_close(&a);
    g_sum_wk = NULL;
    ocd_netloop_set_summary(NULL);
    own_end(&own);
    ocd_sum_worker_stop(wk);
    g_sum_dbw = NULL;
    unsetenv("OPENCHIME_SUMMARY");
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
}

static void test_summaries(void) {
    daemon_t own;
    CHECK(own_begin(&own, "itest_sum.db") == 0);
    ocd_dbwriter *dbw2 = own.dbw;
    CHECK(dbw2 != NULL);
    if (!dbw2) { own_end(&own); return; }
    CHECK(ocd_dbwriter_register_local(dbw2, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB) != 0);
    g_sum_dbw = dbw2;
    sum_stub stub = {0};
    static ocd_sum_engine eng;
    eng.ctx = &stub; eng.version = "stub"; eng.open = sstub_open; eng.close = sstub_close; eng.run = sstub_run;
    static ocd_sum_probe quiet = { sq_cpu, sq_mem, sq_net, sq_now, NULL };
    ocd_sum_worker_cfg cfg;
    memset(&cfg, 0, sizeof cfg);
    static char sum_db[700];   /* the worker keeps the pointer: a buffer of its own */
    snprintf(sum_db, sizeof sum_db, "%s", tpath("itest_sum.db"));
    cfg.db_path = sum_db;
    cfg.engine = &eng;
    cfg.probe = &quiet;
    cfg.sink.store = sq_store;
    cfg.sink.take = sq_take;
    char err[256] = "";
    /* Without its thread: stepped when a read finds nothing waiting (seam_work),
     * or by the test, where what happens while it builds is the point. */
    ocd_sum_worker *wk = ocd_sum_worker_new(&cfg, err, sizeof err);
    CHECK(wk != NULL);
    ocd_netloop_set_summary(wk);
    g_sum_wk = wk;

    client a;
    CHECK(seam_open(&a) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(g_auth_summarize == 1);

    /* One message to summarize. */
    uint8_t buf[256];
    ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s = {0};
    s.channel_id = OCD_DEFAULT_CHANNEL;
    memset(s.idem, 0x5a, OCW_IDEM_SIZE);
    s.body = ocw_slice_str("We ship on Friday.");
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    uint64_t mid = 0;
    for (int i = 0; i < 20 && !mid; i++) {
        ocw_header hdr;
        ocw_rbuf p;
        CHECK(read_frame(&a, &hdr, &p) == 0);
        if (hdr.msg_type == OCW_MSG_SEND_ACK) { ocw_send_ack ack; CHECK(ocw_decode_send_ack(&p, &ack) == OCW_OK); mid = ack.message_id; }
    }
    CHECK(mid != 0);

    ocw_summary sm;
    char body[4096];
    CHECK(summarize_await(&a, 7, OCW_SUM_WEEK, &sm, body, sizeof body) == 0);
    CHECK(sm.status == OCW_SUM_OK && sm.summary_id != 0 && sm.end_ms > sm.start_ms);
    /* One five-word message: the summary is its overview, never longer than it;
     * one poster, one message counted, its source cited. Read as the document
     * it is (sum_worker.c), not as text. */
    CHECK(summary_doc_ok(body));
    int calls = stub.calls;
    CHECK(calls >= 1);
    uint64_t first = sm.summary_id;

    /* Again: from the store, the model not asked. */
    CHECK(summarize_await(&a, 8, OCW_SUM_WEEK, &sm, body, sizeof body) == 0);
    CHECK(sm.status == OCW_SUM_OK && sm.summary_id == first);
    CHECK(stub.calls == calls);

    /* An edit purges it; the next request builds again. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_edit e = { OCD_DEFAULT_CHANNEL, mid, ocw_slice_str("We ship on Monday.") };
    CHECK(ocw_encode_edit(&w, OCW_PROTOCOL_VERSION, &e) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    int edited = 0;
    for (int i = 0; i < 20 && !edited; i++) {
        ocw_header hdr;
        ocw_rbuf p;
        CHECK(read_frame(&a, &hdr, &p) == 0);
        edited = hdr.msg_type == OCW_MSG_MSG_EDITED;
    }
    CHECK(edited);
    CHECK(summarize_await(&a, 9, OCW_SUM_WEEK, &sm, body, sizeof body) == 0);
    CHECK(sm.status == OCW_SUM_OK && sm.summary_id != first);
    CHECK(stub.calls > calls);

    /* A thread (REQ-310): with no replies, refused; with them, made from its
     * root and replies alone, not the rest of the channel; asked again, from
     * the store; a new reply makes it again. Never the answer to a span. */
    {
        CHECK(summarize_thread_await(&a, 20, mid, &sm, body, sizeof body) == 0 && sm.status == OCW_SUM_FAILED);
        CHECK(reply_to(&a, mid, 0x61, "Bob will bring the zucchini bread.") == 0);
        int c0 = stub.calls;
        CHECK(summarize_thread_await(&a, 21, mid, &sm, body, sizeof body) == 0 && sm.status == OCW_SUM_OK);
        CHECK(stub.calls > c0 && strstr(stub.prompt, "zucchini") && strstr(stub.prompt, "Monday") &&
              !strstr(stub.prompt, "notes go out"));
        CHECK(strstr(body, "\"count\":2"));   /* its root and its reply: the thread's alone */
        uint64_t thread_sum = sm.summary_id;
        int c1 = stub.calls;
        CHECK(summarize_thread_await(&a, 22, mid, &sm, body, sizeof body) == 0 && sm.status == OCW_SUM_OK &&
              sm.summary_id == thread_sum && stub.calls == c1);
        CHECK(summarize_await(&a, 23, OCW_SUM_WEEK, &sm, body, sizeof body) == 0 && sm.summary_id != thread_sum);
        CHECK(reply_to(&a, mid, 0x62, "And the quince jam.") == 0);
        int c2 = stub.calls;
        CHECK(summarize_thread_await(&a, 24, mid, &sm, body, sizeof body) == 0 && sm.status == OCW_SUM_OK &&
              sm.summary_id != thread_sum && stub.calls > c2 && strstr(stub.prompt, "quince"));
        /* An unknown root is refused. */
        CHECK(summarize_thread_await(&a, 25, 987654, &sm, body, sizeof body) == 0 && sm.status == OCW_SUM_FAILED);
    }

    /* The queue (summary_requests): while the model is busy with one request,
     * a second is told it has one ahead of it; then it is made, and told so,
     * and answered. */
    {
        int c0 = stub.calls;
        g_workers_held = 1;                    /* nothing is built until the test steps it */
        /* A new message, so the first request needs the model and does not
         * come whole from the store; both spans take it in. */
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_send s2 = {0};
        s2.channel_id = OCD_DEFAULT_CHANNEL;
        memset(s2.idem, 0x5b, OCW_IDEM_SIZE);
        s2.body = ocw_slice_str("And the notes go out on Thursday.");
        CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s2) == OCW_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
        uint64_t now_ms = ocs_clock_wall_ms();
        ocw_summarize q1 = { 30, OCD_DEFAULT_CHANNEL, OCW_SUM_RANGE, now_ms - 2 * 86400000ull, now_ms + 86400000ull, 0, 0 };
        ocw_summarize q2 = { 31, OCD_DEFAULT_CHANNEL, OCW_SUM_RANGE, now_ms - 2 * 86400000ull + 1000, now_ms + 86400000ull, 0, 0 };
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_summarize(&w, OCW_PROTOCOL_VERSION, &q1) == OCW_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
        int saw1 = 0, made2 = 0, answered = 0;
        for (int i = 0; i < 60 && !saw1; i++) {
            ocw_header hdr;
            ocw_rbuf p;
            if (read_frame(&a, &hdr, &p) != 0) break;
            ocw_summary_queued qq;
            if (hdr.msg_type == OCW_MSG_SUMMARY_QUEUED && ocw_decode_summary_queued(&p, &qq) == OCW_OK && qq.req_id == 30)
                saw1 = 1;
        }
        g_workers_held = 0;
        CHECK(saw1);
        /* The first is being made: meanwhile the second is asked for, and waits
         * behind it. */
        uint8_t qb[128];
        ocw_wbuf qw;
        ocw_wbuf_init(&qw, qb, sizeof qb);
        CHECK(ocw_encode_summarize(&qw, OCW_PROTOCOL_VERSION, &q2) == OCW_OK);
        sum_meanwhile mw = { .c = &a, .frame = qb, .len = qw.len, .queued_req = 31 };
        stub.during = sum_meanwhile_run; stub.ctx = &mw;
        CHECK(sum_step(wk) == 1 && stub.calls != c0);
        CHECK(mw.sent);
        CHECK(mw.queued_pos == 1);
        CHECK(mw.rows == 2);   /* the queue, as a table */
        for (int i = 0; i < 200 && answered < 2; i++) {
            ocw_header hdr;
            ocw_rbuf p;
            if (read_frame(&a, &hdr, &p) != 0) break;
            ocw_summary_queued qq;
            ocw_summary sa;
            if (hdr.msg_type == OCW_MSG_SUMMARY_QUEUED && ocw_decode_summary_queued(&p, &qq) == OCW_OK &&
                qq.req_id == 31 && qq.position == 0)
                made2 = 1;
            if (hdr.msg_type == OCW_MSG_SUMMARY && ocw_decode_summary(&p, &sa) == OCW_OK &&
                (sa.req_id == 30 || sa.req_id == 31) && sa.status == OCW_SUM_OK)
                answered++;
        }
        CHECK(made2 && answered == 2);
        CHECK(sum_rows() == 0);   /* answered: out of the queue */
    }

    /* The same span asked for from two devices: made once, and each is answered
     * by the id it asked with -- in whatever order they asked, when one closes,
     * detaches or cancels, and once for a device that asked twice. */
    {
        uint64_t now_ms = ocs_clock_wall_ms(), day = 86400000ull;
        for (int way = 0; way < 5; way++) {
            client d1, d2;
            CHECK(seam_open(&d1) == 0 && do_handshake(&d1) == 0 && do_auth(&d1, "alice", "pw-alice", &ua) == 0);
            CHECK(seam_open(&d2) == 0 && do_handshake(&d2) == 0 && do_auth(&d2, "alice", "pw-alice", &ua) == 0);
            ocw_summarize q = { 60, OCD_DEFAULT_CHANNEL, OCW_SUM_RANGE, now_ms - (uint64_t)(4 + way) * day, now_ms + day + 11, 0, 0 };
            g_workers_held = 1;
            int c0 = stub.calls;
            CHECK(sum_ask(&d1, &q) == 0);
            if (way == 4) { q.req_id = 61; CHECK(sum_ask(&d1, &q) == 0); }           /* d1 again: the newer id */
            q.req_id = 70;
            CHECK(sum_ask(&d2, &q) == 0);
            CHECK(sum_rows() == 1);
            g_workers_held = 0;
            sum_meanwhile mw = { 0 };
            uint8_t fb[64]; ocw_wbuf fw; ocw_wbuf_init(&fw, fb, sizeof fb);
            if (way == 1) { mw.c = &d2; mw.close_it = 1; }                              /* the last to ask goes */
            if (way == 2) { mw.c = &d1; mw.cancel[0] = 60; mw.n_cancel = 1; }           /* the first cancels */
            if (way == 3) {                                                            /* the last detaches */
                ocw_summary_req dr = { 70 };
                CHECK(ocw_encode_summary_req(&fw, OCW_PROTOCOL_VERSION, OCW_MSG_SUMMARY_DETACH, &dr) == OCW_OK);
                mw.c = &d2; mw.frame = fb; mw.len = fw.len;
            }
            if (mw.c) { stub.during = sum_meanwhile_run; stub.ctx = &mw; }
            CHECK(sum_step(wk) == 1 && stub.calls > c0);
            if (mw.c) CHECK(mw.rows == 1 && mw.watched == 1);                            /* it goes on, watched by the other */
            if (way == 2) CHECK(mw.cancelled[0] == 1);
            int got1 = sum_got(&d1, way == 4 ? 61 : 60), got2 = way == 1 ? 0 : sum_got(&d2, 70);
            CHECK(got1 == (way == 2 ? 0 : 1) && got2 == (way == 1 || way == 3 ? 0 : 1));
            CHECK(sum_rows() == 0);
            int left = -1, notices = -1, unseen = -1;
            sum_counts(&left, &notices, &unseen);
            CHECK(unseen == 0);                                                        /* given to one: no notice waits */
            client_close(&d1);
            if (way != 1) client_close(&d2);
        }
        /* Cancelled by both: not made, and nothing kept. */
        client d1, d2;
        CHECK(seam_open(&d1) == 0 && do_handshake(&d1) == 0 && do_auth(&d1, "alice", "pw-alice", &ua) == 0);
        CHECK(seam_open(&d2) == 0 && do_handshake(&d2) == 0 && do_auth(&d2, "alice", "pw-alice", &ua) == 0);
        ocw_summarize q = { 60, OCD_DEFAULT_CHANNEL, OCW_SUM_RANGE, now_ms - 12 * day, now_ms + day + 11, 0, 0 };
        g_workers_held = 1;
        CHECK(sum_ask(&d1, &q) == 0);
        q.req_id = 70;
        CHECK(sum_ask(&d2, &q) == 0);
        sum_meanwhile m1 = { .c = &d1, .cancel = { 60 }, .n_cancel = 1 }, m2 = { .c = &d2, .cancel = { 70 }, .n_cancel = 1 };
        sum_meanwhile_run(&m1);
        CHECK(m1.cancelled[0] == 1 && m1.rows == 1 && m1.watched == 1);
        sum_meanwhile_run(&m2);
        CHECK(m2.cancelled[0] == 1 && m2.rows == 0);
        g_workers_held = 0;
        CHECK(sum_step(wk) == 0);
        client_close(&d1); client_close(&d2);
    }

    /* Today and since yesterday are the reader's days, up to now. */
    {
        /* "Today" is the daemon's, read from its answer: a midnight (UTC, the
         * reader's offset being 0) between the test's clock and the daemon's
         * moves both bounds, never the facts -- a day's start, at most a day
         * before the request and not after its answer. */
        uint64_t day = 86400000ull, t0 = ocs_clock_wall_ms();
        CHECK(summarize_await(&a, 40, OCW_SUM_TODAY, &sm, body, sizeof body) == 0);
        uint64_t t1 = ocs_clock_wall_ms() + 1000u;
        uint64_t today = sm.start_ms;
        CHECK(sm.status == OCW_SUM_OK && today % day == 0 && today <= t1 && t0 < today + day + 1000u);
        CHECK(sm.end_ms + 60000 > t0 && sm.end_ms <= t1 + 60000);
        CHECK(summarize_await(&a, 41, OCW_SUM_DAILY, &sm, body, sizeof body) == 0);
        uint64_t t2 = ocs_clock_wall_ms() + 1000u;
        CHECK(sm.status == OCW_SUM_OK && sm.start_ms % day == 0 &&
              (sm.start_ms == today - day || (sm.start_ms == today && today + day <= t2)));   /* or past midnight */
        CHECK(sm.end_ms + 60000 > t0);
    }

    /* A summary is its asker's (SUMMARIES.md §5). One they stop watching goes
     * on, and when made is told to every connection they have as a notice; it
     * opens as it was made, is in Activity, and is told again at sign-in until
     * seen. One cancelled -- waiting, or being made -- is answered CANCELLED,
     * and leaves nothing behind. */
    {
        client a2;
        CHECK(seam_open(&a2) == 0);
        CHECK(do_handshake(&a2) == 0);
        CHECK(do_auth(&a2, "alice", "pw-alice", &ua) == 0);
        uint64_t now_ms = ocs_clock_wall_ms(), day = 86400000ull;
        int c0 = stub.calls;
        ocw_summarize q = { 50, OCD_DEFAULT_CHANNEL, OCW_SUM_RANGE, now_ms - 3 * day, now_ms + day + 7, 0, 0 };
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_summarize(&w, OCW_PROTOCOL_VERSION, &q) == OCW_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
        /* Being made: meanwhile the asker stops watching it. */
        ocw_summary_req dr = { 50 };
        uint8_t db_[64];
        ocw_wbuf dw;
        ocw_wbuf_init(&dw, db_, sizeof db_);
        CHECK(ocw_encode_summary_req(&dw, OCW_PROTOCOL_VERSION, OCW_MSG_SUMMARY_DETACH, &dr) == OCW_OK);
        sum_meanwhile mw = { .c = &a, .frame = db_, .len = dw.len };
        stub.during = sum_meanwhile_run; stub.ctx = &mw;
        CHECK(sum_step(wk) == 1 && stub.calls > c0);   /* being made */
        CHECK(mw.sent);
        /* The detach is the writer's before the model is done. */
        CHECK(mw.watched == 0);
        uint64_t notice = 0;
        for (int i = 0; i < 200 && !notice; i++) {
            ocw_header hdr;
            ocw_rbuf p;
            if (read_frame(&a2, &hdr, &p) != 0) break;
            ocw_summary_ready rd;
            if (hdr.msg_type == OCW_MSG_SUMMARY_READY && ocw_decode_summary_ready(&p, &rd) == OCW_OK) {
                CHECK(rd.status == OCW_SUM_OK && rd.channel_id == OCD_DEFAULT_CHANNEL && rd.scope == OCW_SUM_RANGE &&
                      rd.start_ms == q.start_ms && rd.end_ms == q.end_ms && rd.made_at_ms > 0);
                notice = rd.notice_id;
            }
        }
        CHECK(notice != 0);
        /* The asker's own connection is told too, and is not sent the summary. */
        int told = 0, answered = 0;
        for (int i = 0; i < 200 && !told; i++) {
            ocw_header hdr;
            ocw_rbuf p;
            if (read_frame(&a, &hdr, &p) != 0) break;
            ocw_summary_ready rd;
            ocw_summary sa;
            if (hdr.msg_type == OCW_MSG_SUMMARY_READY && ocw_decode_summary_ready(&p, &rd) == OCW_OK)
                told = rd.notice_id == notice;
            if (hdr.msg_type == OCW_MSG_SUMMARY && ocw_decode_summary(&p, &sa) == OCW_OK && sa.req_id == 50) answered = 1;
        }
        CHECK(told && !answered);
        /* Opened: the summary as it was made, and the notice seen. */
        ocw_summary_open so = { 51, notice };
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_summary_open(&w, OCW_PROTOCOL_VERSION, &so) == OCW_OK);
        CHECK(send_frame(&a2, buf, w.len) == 0);
        int opened = 0;
        for (int i = 0; i < 100 && !opened; i++) {
            ocw_header hdr;
            ocw_rbuf p;
            if (read_frame(&a2, &hdr, &p) != 0) break;
            if (hdr.msg_type == OCW_MSG_SUMMARY && ocw_decode_summary(&p, &sm) == OCW_OK && sm.req_id == 51) {
                opened = sm.status == OCW_SUM_OK && sm.start_ms == q.start_ms &&
                         memmem(sm.body.ptr, sm.body.len, "\"overview\"", 10) != NULL ? 1 : -1;
            }
        }
        CHECK(opened == 1);
        /* In Activity, as the notice. */
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_list_activity(&w, OCW_PROTOCOL_VERSION, OCW_ACTF_INVOLVED) == OCW_OK);
        CHECK(send_frame(&a2, buf, w.len) == 0);
        int listed = 0, ended = 0;
        for (int i = 0; i < 300 && !ended; i++) {
            ocw_header hdr;
            ocw_rbuf p;
            if (read_frame(&a2, &hdr, &p) != 0) break;
            ocw_activity_entry ae;
            if (hdr.msg_type == OCW_MSG_ACTIVITY_ENTRY && ocw_decode_activity_entry(&p, &ae) == OCW_OK &&
                ae.kind == OCW_ACT_SUMMARY && ae.message_id == notice && ae.channel_id == OCD_DEFAULT_CHANNEL &&
                ae.action == OCW_SUM_OK)
                listed = 1;
            ended = hdr.msg_type == OCW_MSG_ACTIVITY;
        }
        CHECK(listed && ended);
        /* Another made unwatched, its connection then gone: told at the next
         * sign-in, until dismissed. */
        c0 = stub.calls;
        ocw_summarize q2 = { 52, OCD_DEFAULT_CHANNEL, OCW_SUM_RANGE, now_ms - 4 * day, now_ms + day + 7, 0, 0 };
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_summarize(&w, OCW_PROTOCOL_VERSION, &q2) == OCW_OK);
        CHECK(send_frame(&a2, buf, w.len) == 0);
        sum_meanwhile gone = { .c = &a2, .close_it = 1 };   /* its connection closed while it is made */
        stub.during = sum_meanwhile_run; stub.ctx = &gone;
        CHECK(sum_step(wk) == 1 && stub.calls != c0);
        CHECK(gone.watched == 0);
        uint64_t notice2 = 0;
        for (int i = 0; i < 200 && !notice2; i++) {
            ocw_header hdr;
            ocw_rbuf p;
            if (read_frame(&a, &hdr, &p) != 0) break;
            ocw_summary_ready rd;
            if (hdr.msg_type == OCW_MSG_SUMMARY_READY && ocw_decode_summary_ready(&p, &rd) == OCW_OK &&
                rd.start_ms == q2.start_ms)
                notice2 = rd.notice_id;
        }
        CHECK(notice2 != 0);
        CHECK(seam_open(&a2) == 0);
        CHECK(do_handshake(&a2) == 0);
        CHECK(do_auth(&a2, "alice", "pw-alice", &ua) == 0);
        int again = 0, again_first = 0;
        for (int i = 0; i < 100 && !again; i++) {
            ocw_header hdr;
            ocw_rbuf p;
            if (read_frame(&a2, &hdr, &p) != 0) break;
            ocw_summary_ready rd;
            if (hdr.msg_type == OCW_MSG_SUMMARY_READY && ocw_decode_summary_ready(&p, &rd) == OCW_OK) {
                if (rd.notice_id == notice) again_first = 1;   /* opened: not told again */
                again = rd.notice_id == notice2;
            }
        }
        CHECK(again && !again_first);
        ocw_summary_dismiss sd = { notice2 };
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_summary_dismiss(&w, OCW_PROTOCOL_VERSION, &sd) == OCW_OK);
        CHECK(send_frame(&a2, buf, w.len) == 0);
        /* Cancelled while being made, and while waiting behind it. */
        c0 = stub.calls;
        int stopped = stub.stopped;
        ocw_summarize q3 = { 60, OCD_DEFAULT_CHANNEL, OCW_SUM_RANGE, now_ms - 5 * day, now_ms + day + 7, 0, 0 };
        ocw_summarize q4 = { 61, OCD_DEFAULT_CHANNEL, OCW_SUM_RANGE, now_ms - 6 * day, now_ms + day + 7, 0, 0 };
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_summarize(&w, OCW_PROTOCOL_VERSION, &q3) == OCW_OK);
        CHECK(send_frame(&a2, buf, w.len) == 0);
        /* While the first is made: the second asked for, waiting behind it,
         * then each cancelled, the waiting one first. */
        uint8_t q4b[128];
        ocw_wbuf q4w;
        ocw_wbuf_init(&q4w, q4b, sizeof q4b);
        CHECK(ocw_encode_summarize(&q4w, OCW_PROTOCOL_VERSION, &q4) == OCW_OK);
        sum_meanwhile both = { .c = &a2, .frame = q4b, .len = q4w.len, .queued_req = 61, .cancel = { 61, 60 }, .n_cancel = 2 };
        stub.during = sum_meanwhile_run; stub.ctx = &both;
        CHECK(sum_step(wk) == 1 && stub.calls != c0);
        CHECK(both.sent);
        CHECK(both.queued_pos == 1);   /* waiting */
        for (int k = 0; k < 2; k++) CHECK(both.cancelled[k] == 1);
        /* The running one stopped at its next pause, the model done or not;
         * the worker moves on, as a fresh request answered shows, and what was
         * cancelled left no notice (below). */
        CHECK(stub.stopped == stopped + 1);
        CHECK(summarize_await(&a2, 62, OCW_SUM_TODAY, &sm, body, sizeof body) == 0 && sm.status == OCW_SUM_OK);
        /* A summary given live is marked seen by a write of its own, after the
         * SUMMARY is sent: run once what was outstanding has run. */
        int left = -1, notices = -1, unseen = -1;
        ocd_netloop_seam_pump(own.t);
        sum_counts(&left, &notices, &unseen);
        CHECK(left == 0);          /* cancelled: out of the queue */
        CHECK(unseen == 0);        /* opened, dismissed, or given to whoever watched */
        CHECK(notices >= 2);       /* and nothing for what was cancelled */
        client_close(&a2);
    }

    /* A channel the reader cannot read is refused. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_summarize no = { 10, 999999, OCW_SUM_WEEK, 0, 0, 0, 0 };
    CHECK(ocw_encode_summarize(&w, OCW_PROTOCOL_VERSION, &no) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    int refused = 0;
    for (int i = 0; i < 50 && !refused; i++) {
        ocw_header hdr;
        ocw_rbuf p;
        if (read_frame(&a, &hdr, &p) != 0) break;
        if (hdr.msg_type == OCW_MSG_SUMMARY && ocw_decode_summary(&p, &sm) == OCW_OK && sm.req_id == 10)
            refused = sm.status == OCW_SUM_FORBIDDEN ? 1 : -1;
    }
    CHECK(refused == 1);

    /* Without the worker: no capability, and SUMMARIZE is unavailable. */
    ocd_netloop_set_summary(NULL);
    g_sum_wk = NULL;
    CHECK(summarize_await(&a, 11, OCW_SUM_WEEK, &sm, body, sizeof body) == 0);
    CHECK(sm.status == OCW_SUM_UNAVAILABLE);
    client_close(&a);
    CHECK(seam_open(&a) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(g_auth_summarize == 0);
    client_close(&a);

    /* While summaries come up: offered, and a request waits in the queue for
     * the worker, which makes it once they are on. */
    ocd_netloop_summary_starting();
    CHECK(seam_open(&a) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(g_auth_summarize == 1);
    ocd_netloop_set_summary(wk);
    g_sum_wk = wk;
    CHECK(summarize_await(&a, 12, OCW_SUM_DAILY, &sm, body, sizeof body) == 0);
    CHECK(sm.status == OCW_SUM_OK);
    /* If they fail to come up, what waited is told so, and they are no longer
     * offered. */
    ocd_sum_worker_stop(wk);
    wk = NULL;
    ocd_netloop_set_summary(NULL);
    g_sum_wk = NULL;
    ocd_netloop_summary_starting();
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_summarize wait = { 13, OCD_DEFAULT_CHANNEL, OCW_SUM_UNREAD, 0, 0, 0, 0 };
    CHECK(ocw_encode_summarize(&w, OCW_PROTOCOL_VERSION, &wait) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    int queued = 0;
    for (int i = 0; i < 50 && !queued; i++) {
        ocw_header hdr;
        ocw_rbuf p;
        ocw_summary_queued qq;
        if (read_frame(&a, &hdr, &p) != 0) break;
        queued = hdr.msg_type == OCW_MSG_SUMMARY_QUEUED && ocw_decode_summary_queued(&p, &qq) == OCW_OK && qq.req_id == 13;
    }
    CHECK(queued);
    ocd_netloop_summary_failed();
    tick();                                    /* the loop's next turn takes it up */
    int told = 0;
    for (int i = 0; i < 50 && !told; i++) {
        ocw_header hdr;
        ocw_rbuf p;
        if (read_frame(&a, &hdr, &p) != 0) break;
        if (hdr.msg_type == OCW_MSG_SUMMARY && ocw_decode_summary(&p, &sm) == OCW_OK && sm.req_id == 13)
            told = sm.status == OCW_SUM_UNAVAILABLE ? 1 : -1;
    }
    CHECK(told == 1);
    client_close(&a);
    CHECK(seam_open(&a) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(g_auth_summarize == 0);
    client_close(&a);

    g_sum_wk = NULL;
    if (wk) ocd_sum_worker_stop(wk);
    own_end(&own);
}

/* One POST of `body` to /enroll-proof over a non-oc/1 connection; the answer
 * whole into `resp`. */
static void proof_post(const char *body, char *resp, size_t cap) {
    client h;
    resp[0] = '\0';
    CHECK(http_seam_open(&h) == 0);
    char req[512];
    int rn = snprintf(req, sizeof req,
        "POST /enroll-proof HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
        "Content-Length: %zu\r\nConnection: close\r\n\r\n%s", strlen(body), body);
    CHECK(send_frame(&h, (const uint8_t *)req, (size_t)rn) == 0);
    http_read_response(&h, resp, cap);
    client_close(&h);
}

/* Central's check of the address a workspace reported (AUTH.md §3.6): refused
 * until the binding is active, then the nonce is signed with the enrollment key
 * under the address proof's prefix -- verified here as central verifies it -- and
 * a nonce of any other shape is refused. */
static void test_address_proof_route(void) {
    const char *nonce = "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8";
    char body[128], resp[2048];
    snprintf(body, sizeof body, "{\"nonce\":\"%s\"}", nonce);

    ocd_netloop_set_enrollment(NULL, NULL);
    proof_post(body, resp, sizeof resp);
    CHECK(strncmp(resp, "HTTP/1.1 404", 12) == 0);

    static char pk[1024], aud[128];
    CHECK(ocd_enroll_generate(pk, sizeof pk, aud, sizeof aud) == 0);
    ocd_netloop_set_enrollment(aud, pk);

    proof_post(body, resp, sizeof resp);
    CHECK(strncmp(resp, "HTTP/1.1 200", 12) == 0);
    const char *json = strstr(resp, "\r\n\r\n");
    char sig_b64[256] = "";
    if (json) {
        oct_json d;
        if (oct_json_parse(&d, json + 4, strlen(json + 4)) == 0) {
            CHECK(oct_json_get_str(&d, 0, "signature", sig_b64, sizeof sig_b64) == 0);
            oct_json_free(&d);
        }
    }
    CHECK(sig_b64[0] != '\0');

    mbedtls_entropy_context ent; mbedtls_ctr_drbg_context rng; mbedtls_pk_context key;
    mbedtls_entropy_init(&ent); mbedtls_ctr_drbg_init(&rng); mbedtls_pk_init(&key);
    CHECK(mbedtls_ctr_drbg_seed(&rng, mbedtls_entropy_func, &ent, (const unsigned char *)"proof", 5) == 0);
    CHECK(mbedtls_pk_parse_key(&key, (const unsigned char *)pk, strlen(pk) + 1, NULL, 0,
                               mbedtls_ctr_drbg_random, &rng) == 0);
    uint8_t sig[128]; size_t siglen = 0;
    CHECK(mbedtls_base64_decode(sig, sizeof sig, &siglen, (const unsigned char *)sig_b64, strlen(sig_b64)) == 0);
    char msg[256];
    int mn = snprintf(msg, sizeof msg, "openchime-address-proof-v1|%s|%s", aud, nonce);
    uint8_t hash[32];
    mbedtls_sha256((const unsigned char *)msg, (size_t)mn, hash, 0);
    CHECK(mbedtls_pk_verify(&key, MBEDTLS_MD_SHA256, hash, sizeof hash, sig, siglen) == 0);
    mbedtls_pk_free(&key); mbedtls_ctr_drbg_free(&rng); mbedtls_entropy_free(&ent);

    proof_post("{\"nonce\":\"short\"}", resp, sizeof resp);
    CHECK(strncmp(resp, "HTTP/1.1 400", 12) == 0);
    proof_post("not json", resp, sizeof resp);
    CHECK(strncmp(resp, "HTTP/1.1 400", 12) == 0);

    ocd_netloop_set_enrollment(NULL, NULL);
}

/* Incoming webhooks over the wire (REQ-170, ARCH-32/54): a client mints a
 * per-channel token; a separate non-oc/1 (HTTP) TLS connection POSTs JSON to
 * /webhook/<token>; the channel member receives the message as a BROADCAST and
 * the sender gets 200. An unknown token gets 404. */
/* Agents over the wire (docs/details/MCP.md §3.1, §6): an owner makes one and
 * gets its token once; every roster learns it, marked; a member cannot make
 * one or put one in a channel; an owner puts it in a channel and the members'
 * list shows it there; tokens are minted, listed without themselves and
 * revoked; removing the agent takes it out of the channel. */
static int members_include(client *c, uint64_t channel, uint64_t user) {
    uint8_t buf[64]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_list_members lm = { channel };
    if (ocw_encode_list_members(&w, OCW_PROTOCOL_VERSION, &lm) != OCW_OK || send_frame(c, buf, w.len) != 0) return -1;
    int found = 0;
    for (;;) {
        if (read_frame(c, &hdr, &p) != 0) return -1;
        if (hdr.msg_type == OCW_MSG_MEMBERS) return found;
        if (hdr.msg_type != OCW_MSG_MEMBER_ENTRY) continue;
        ocw_member_entry me;
        if (ocw_decode_member_entry(&p, &me) == OCW_OK && me.user_id == user) found = 1;
    }
}

/* Apps over the wire (docs/details/APPS.md §9): a member cannot upload one; an
 * owner's package arrives in pieces, in order, and waits; declined, it is
 * gone; approved, its secrets go to the approver once and its bot to every
 * roster; uninstalled, the list is empty. */
static uint8_t *app_wire_package(const char *mf, size_t js_len, size_t *len) {
    int fd = memfd_create("pkg", MFD_CLOEXEC), out = memfd_create("signed", MFD_CLOEXEC);
    ocd_tgz *t = ocd_tgz_create(fd, 0);
    ocd_tgz_file(t, "manifest.json", strlen(mf));
    ocd_tgz_data(t, mf, strlen(mf));
    if (js_len) {   /* bytes that do not compress, so the package needs pieces */
        char *js = malloc(js_len);
        uint32_t x = 2463534242u;
        for (size_t i = 0; i < js_len; i++) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; js[i] = (char)('a' + x % 26); }
        ocd_tgz_file(t, "main.js", js_len);
        ocd_tgz_data(t, js, js_len);
        free(js);
    }
    if (strstr(mf, "\"icon\":\"icon.png\"")) {   /* a PNG's head, 16 by 16: all the package reads of it */
        static const uint8_t PNG[24] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n', 0, 0, 0, 13, 'I', 'H', 'D', 'R', 0, 0, 0, 16, 0, 0, 0, 16 };
        ocd_tgz_file(t, "icon.png", sizeof PNG);
        ocd_tgz_data(t, PNG, sizeof PNG);
    }
    ocd_tgz_finish(t);
    ocd_tgz_free(t);
    lseek(fd, 0, SEEK_SET);
    ocd_apppkg p;
    uint8_t *b = NULL;
    if (ocd_apppkg_read(fd, &p, NULL, 0) == 0) {
        if (ocd_apppkg_write_signed(out, &p, testpki_leaf_key(1), NULL, 0) == 0) {
            off_t n = lseek(out, 0, SEEK_END);
            b = malloc((size_t)n);
            lseek(out, 0, SEEK_SET);
            *len = b ? (size_t)read(out, b, (size_t)n) : 0;
        }
        ocd_apppkg_free(&p);
    }
    close(fd); close(out);
    return b;
}

static void send_app_piece(client *c, const uint8_t *pkg, size_t total, size_t off, size_t n) {
    static uint8_t buf[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_app_upload u = { (uint32_t)total, (uint32_t)off, { pkg + off, n } };
    CHECK(ocw_encode_app_upload(&w, OCW_PROTOCOL_VERSION, &u) == OCW_OK && send_frame(c, buf, w.len) == 0);
}

static void send_app_upload(client *c, const uint8_t *pkg, size_t total) {
    for (size_t off = 0; off < total; off += OCW_APP_PIECE)
        send_app_piece(c, pkg, total, off, total - off < OCW_APP_PIECE ? total - off : OCW_APP_PIECE);
}

/* The list as it is told: every APP_INFO up to APPS_END, into `out`. */
static int read_apps(client *c, ocw_app_info *out, int cap, char keys[][32]) {
    ocw_header hdr; ocw_rbuf p;
    int n = 0;
    for (;;) {
        if (read_frame(c, &hdr, &p) != 0) return -1;
        if (hdr.msg_type == OCW_MSG_APPS_END) return n;
        if (hdr.msg_type != OCW_MSG_APP_INFO || n >= cap) continue;
        if (ocw_decode_app_info(&p, &out[n]) != OCW_OK) return -1;
        snprintf(keys[n], 32, "%.*s", (int)out[n].app_key.len, (const char *)out[n].app_key.ptr);
        n++;
    }
}

static void test_app_vertical(void) {
    client a, b;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0);
    CHECK(seam_open(&b) == 0 && do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(ocd_apppkg_seam_trust(testpki_leaf_key(1)) == 0);
    ocw_header hdr; ocw_rbuf p; uint8_t buf[512]; ocw_wbuf w;
    ocw_app_info info[4]; char keys[4][32];
    static const char EXT[] = "{\"schema\":1,\"id\":\"standup\",\"name\":\"Standup\",\"description\":\"Daily updates.\","
        "\"version\":\"1.0.0\",\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"external\","
        "\"delivery\":\"socket\",\"scopes\":[\"chat:write\"]}";
    static const char INWS[] = "{\"schema\":1,\"id\":\"oncall\",\"name\":\"On call\",\"description\":\"Who is on call.\","
        "\"version\":\"0.3.1\",\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"in-workspace\","
        "\"scopes\":[\"chat:write\"],\"entry\":\"main.js\"}";
    size_t elen = 0, ilen = 0;
    uint8_t *ext = app_wire_package(EXT, 0, &elen), *inws = app_wire_package(INWS, 260000, &ilen);
    CHECK(ext && inws && ilen > 2 * OCW_APP_PIECE);
    if (!ext || !inws) { free(ext); free(inws); return; }

    /* A member is refused. */
    send_app_upload(&b, ext, elen);
    CHECK(read_type(&b, OCW_MSG_ERROR, &hdr, &p) == 0);
    ocw_error er; CHECK(ocw_decode_error(&p, &er) == OCW_OK && er.code == OCW_ERR_FORBIDDEN && !er.fatal);

    /* Out of order: refused, saying so. */
    send_app_piece(&a, inws, ilen, OCW_APP_PIECE, OCW_APP_PIECE);
    CHECK(read_type(&a, OCW_MSG_APP_REFUSED, &hdr, &p) == 0);
    ocw_app_refused rf; CHECK(ocw_decode_app_refused(&p, &rf) == OCW_OK && rf.reason.len > 0);

    /* In three pieces: waiting. */
    send_app_upload(&a, inws, ilen);
    CHECK(read_apps(&a, info, 4, keys) == 1 && info[0].pending && strcmp(keys[0], "oncall") == 0);
    uint64_t pending = info[0].id;
    /* Declined: gone. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_decide_app d = { pending, 0 };
    CHECK(ocw_encode_decide_app(&w, OCW_PROTOCOL_VERSION, &d) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_apps(&a, info, 4, keys) == 0);

    /* Approved: the secrets to the approver, the bot to every roster. */
    send_app_upload(&a, ext, elen);
    CHECK(read_apps(&a, info, 4, keys) == 1 && info[0].pending);
    ocw_wbuf_init(&w, buf, sizeof buf);
    d = (ocw_decide_app){ info[0].id, 1 };
    CHECK(ocw_encode_decide_app(&w, OCW_PROTOCOL_VERSION, &d) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_APP_SECRETS, &hdr, &p) == 0);
    ocw_app_secrets sec;
    CHECK(ocw_decode_app_secrets(&p, &sec) == OCW_OK && sec.install_id && sec.bot_token.len > 5 &&
          memcmp(sec.bot_token.ptr, OCW_PRINCIPAL_TOKEN_PREFIX, 5) == 0 && sec.app_level_token.len > 5 && sec.signing_secret.len == 64);
    uint64_t install = sec.install_id;
    CHECK(read_apps(&a, info, 4, keys) == 1 && !info[0].pending && info[0].id == install && strcmp(keys[0], "standup") == 0);
    uint64_t bot = info[0].bot_user_id;
    for (int k = 0; k < 2; k++) {
        client *c = k ? &b : &a;
        CHECK(read_type(c, OCW_MSG_USER_LIST, &hdr, &p) == 0);
        ocw_user_list_entry ue[4]; uint16_t n = 0;
        CHECK(ocw_decode_user_list(&p, ue, 4, &n) == OCW_OK && n == 1 && ue[0].user_id == bot && !ue[0].disabled);
    }
    /* Listed: never a secret again. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_list_apps(&w, OCW_PROTOCOL_VERSION) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_apps(&a, info, 4, keys) == 1);

    /* The delegate keys: the one trusted here was not recorded, so none. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_app_delegate dl = { OCW_APP_DELEGATE_LIST, ocw_slice_str("") };
    CHECK(ocw_encode_app_delegate(&w, OCW_PROTOCOL_VERSION, &dl) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_APP_DELEGATES, &hdr, &p) == 0);
    ocw_app_delegate_entry de[2]; uint16_t nd = 9;
    CHECK(ocw_decode_app_delegates(&p, de, 2, &nd) == OCW_OK && nd == 0);

    /* Uninstalled: the list empty, the bot off in every roster. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_uninstall_app un = { install };
    CHECK(ocw_encode_uninstall_app(&w, OCW_PROTOCOL_VERSION, &un) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_apps(&a, info, 4, keys) == 0);
    CHECK(read_type(&b, OCW_MSG_USER_LIST, &hdr, &p) == 0);
    ocw_user_list_entry ue[4]; uint16_t n = 0;
    CHECK(ocw_decode_user_list(&p, ue, 4, &n) == OCW_OK && n == 1 && ue[0].user_id == bot && ue[0].disabled);
    free(ext); free(inws);
    client_close(&a);
    client_close(&b);
}

static void test_agent_vertical(void) {
    client a, b;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0);
    CHECK(seam_open(&b) == 0 && do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    ocw_header hdr; ocw_rbuf p; uint8_t buf[512]; ocw_wbuf w;

    /* A member is refused. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_agent ca = { ocw_slice_str("Robo"), ocw_slice_str("first"), ocw_slice_str("chat:write") };
    CHECK(ocw_encode_create_agent(&w, OCW_PROTOCOL_VERSION, &ca) == OCW_OK && send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_ERROR, &hdr, &p) == 0);
    ocw_error er; CHECK(ocw_decode_error(&p, &er) == OCW_OK && er.code == OCW_ERR_FORBIDDEN && !er.fatal);

    /* The owner makes it: the token to her alone, the roster row to both. */
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_AGENT_TOKEN, &hdr, &p) == 0);
    ocw_agent_token at; CHECK(ocw_decode_agent_token(&p, &at) == OCW_OK);
    uint64_t agent = at.agent_id;
    size_t pl = strlen(OCW_PRINCIPAL_TOKEN_PREFIX);
    CHECK(agent && at.token.len == pl + 43 && memcmp(at.token.ptr, OCW_PRINCIPAL_TOKEN_PREFIX, pl) == 0);
    for (int k = 0; k < 2; k++) {
        client *c = k ? &b : &a;
        CHECK(read_type(c, OCW_MSG_USER_LIST, &hdr, &p) == 0);
        ocw_user_list_entry ue[4]; uint16_t n = 0;
        CHECK(ocw_decode_user_list(&p, ue, 4, &n) == OCW_OK && n == 1 && ue[0].user_id == agent &&
              (ue[0].flags & OCW_USER_AGENT));
    }

    /* Another token; the list shows two, without either token. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_mint_agent_token mt = { agent, ocw_slice_str("laptop"), ocw_slice_str("im:history") };
    CHECK(ocw_encode_mint_agent_token(&w, OCW_PROTOCOL_VERSION, &mt) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_AGENT_TOKEN, &hdr, &p) == 0);
    ocw_agent_token at2; CHECK(ocw_decode_agent_token(&p, &at2) == OCW_OK && at2.agent_id == agent);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_list_agent_tokens lt = { agent };
    CHECK(ocw_encode_list_agent_tokens(&w, OCW_PROTOCOL_VERSION, &lt) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_AGENT_TOKEN_LIST, &hdr, &p) == 0);
    {
        ocw_agent_token_entry te[4]; uint16_t n = 0; uint64_t aid = 0;
        CHECK(ocw_decode_agent_token_list(&p, &aid, te, 4, &n) == OCW_OK && aid == agent && n == 2);
        CHECK(te[0].created_by == ua && te[1].token_id == at2.token_id);
    }
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_revoke_agent_token rt = { agent, at2.token_id };
    CHECK(ocw_encode_revoke_agent_token(&w, OCW_PROTOCOL_VERSION, &rt) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_AGENT_TOKEN_LIST, &hdr, &p) == 0);
    {
        ocw_agent_token_entry te[4]; uint16_t n = 0; uint64_t aid = 0;
        CHECK(ocw_decode_agent_token_list(&p, &aid, te, 4, &n) == OCW_OK && n == 1);
    }

    /* Into the general channel: a member may not put it there; the owner may,
     * and the members' list then has it. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_channel_member_op inv = { OCD_DEFAULT_CHANNEL, agent };
    CHECK(ocw_encode_invite_to_channel(&w, OCW_PROTOCOL_VERSION, &inv) == OCW_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_ERROR, &hdr, &p) == 0);
    CHECK(ocw_decode_error(&p, &er) == OCW_OK && er.code == OCW_ERR_FORBIDDEN);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    CHECK(members_include(&b, OCD_DEFAULT_CHANNEL, agent) == 1);

    /* Removed: everyone hears it, and it is no longer in the channel. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_remove_agent ra = { agent };
    CHECK(ocw_encode_remove_agent(&w, OCW_PROTOCOL_VERSION, &ra) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    for (int k = 0; k < 2; k++) {
        client *c = k ? &b : &a;
        CHECK(read_type(c, OCW_MSG_USER_UPDATED, &hdr, &p) == 0);
        ocw_user_updated uu; CHECK(ocw_decode_user_updated(&p, &uu) == OCW_OK && uu.user_id == agent && uu.disabled);
    }
    CHECK(members_include(&b, OCD_DEFAULT_CHANNEL, agent) == 0);
    client_close(&a);
    client_close(&b);
}

/* The MCP endpoint over the wire (docs/details/MCP.md): off, /mcp is not there;
 * on, discovery needs no token, everything else a valid agent token (401 with
 * a challenge otherwise); tools/list's channel enum is the agent's channels;
 * read_history pages back by cursor; search finds; a post reaches a member as a
 * BROADCAST from the agent, and the same key posts once; a channel the agent is
 * not in and a missing scope are tool errors; every tool call is one audit row. */
#define MCP_V "2026-07-28"

/* One request to /mcp: the status, with the answer's body in `out`. `work`
 * runs what the request left waiting (a content check) before the answer is read. */
static int mcp_call_ex(const char *verb, const char *token, const char *method,
                       const char *name, const char *params, char *out, size_t cap, int work) {
    client h;
    if (http_seam_open(&h) != 0) return -1;
    char body[2048], req[4096], auth[160] = "", mh[96] = "", nh[96] = "";
    int bn = snprintf(body, sizeof body,
                      "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"%s\",\"params\":{%s%s\"_meta\":"
                      "{\"io.modelcontextprotocol/protocolVersion\":\"" MCP_V "\"}}}",
                      method ? method : "", params ? params : "", params && params[0] ? "," : "");
    if (token) snprintf(auth, sizeof auth, "Authorization: Bearer %s\r\n", token);
    if (method) snprintf(mh, sizeof mh, "Mcp-Method: %s\r\n", method);
    if (name) snprintf(nh, sizeof nh, "Mcp-Name: %s\r\n", name);
    int rn = snprintf(req, sizeof req,
                      "%s /mcp HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\nMCP-Protocol-Version: " MCP_V
                      "\r\n%s%s%sContent-Length: %d\r\nConnection: close\r\n\r\n%s",
                      verb, auth, mh, nh, strcmp(verb, "POST") ? 0 : bn, strcmp(verb, "POST") ? "" : body);
    int st = -1;
    if (send_frame(&h, (const uint8_t *)req, (size_t)rn) == 0) {
        if (work) seam_work(g_d);
        http_read_response(&h, out, cap);
        if (strncmp(out, "HTTP/1.1 ", 9) == 0) st = atoi(out + 9);
    }
    client_close(&h);
    return st;
}

static int mcp_call(const char *verb, const char *token, const char *method,
                    const char *name, const char *params, char *out, size_t cap) {
    return mcp_call_ex(verb, token, method, name, params, out, cap, 0);
}

static void test_mcp_off(void) {
    char resp[4096];
    CHECK(mcp_call("POST", NULL, "server/discover", NULL, "", resp, sizeof resp) == 404);
}

static int64_t mcp_scalar(sqlite3 *db, const char *sql) {
    sqlite3_stmt *st = NULL;
    int64_t v = -1;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
        v = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return v;
}

/* SCIM provisioning over the wire (AUTH.md §8.14): off, /scim/ is not there;
 * on, every request needs the token; an account is made, found, renamed,
 * deactivated (its connection dropped and its sessions ended) and brought
 * back; an address twice is 409, an owner 403, Groups 501; each change is
 * audited, never with the token. */
#define SCIM_TOKEN "scim-test-token-0123456789abcdefghijklmnop"

static int scim_call(const char *verb, const char *path, const char *token, const char *body, char *out, size_t cap) {
    client h;
    if (http_seam_open(&h) != 0) return -1;
    char req[4096], auth[160] = "";
    if (token) snprintf(auth, sizeof auth, "Authorization: Bearer %s\r\n", token);
    int rn = snprintf(req, sizeof req, "%s %s HTTP/1.1\r\nHost: x\r\nContent-Type: application/scim+json\r\n%s"
                                       "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                      verb, path, auth, body ? strlen(body) : 0, body ? body : "");
    int st = -1;
    out[0] = 0;
    if (send_frame(&h, (const uint8_t *)req, (size_t)rn) == 0) {
        http_read_response(&h, out, cap);
        if (strncmp(out, "HTTP/1.1 ", 9) == 0) st = atoi(out + 9);
    }
    client_close(&h);
    return st;
}

static uint64_t scim_id_of(const char *resp) {
    const char *p = strstr(resp, "\"id\":\"");
    return p ? strtoull(p + 6, NULL, 10) : 0;
}

static void test_scim_off(void) {
    char resp[2048];
    CHECK(scim_call("GET", "/scim/v2/Users", SCIM_TOKEN, NULL, resp, sizeof resp) == 404);
}

static void test_scim_wire(void) {
    setenv("OPENCHIME_SCIM_TOKEN", SCIM_TOKEN, 1);
    daemon_t own;
    CHECK(own_begin(&own, "itest_scim.db") == 0);
    ocd_dbwriter *dbw2 = own.dbw;
    if (!dbw2) { unsetenv("OPENCHIME_SCIM_TOKEN"); return; }
    uint64_t alice = ocd_dbwriter_register_local(dbw2, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB);
    uint64_t bob = ocd_dbwriter_register_local(dbw2, "bob", "pw-bob", OCW_ROLE_MEMBER, PW_KIB);
    CHECK(alice != 0 && bob != 0);
    char resp[16384], path[96];

    /* The token, and only it. */
    CHECK(scim_call("GET", "/scim/v2/Users", NULL, NULL, resp, sizeof resp) == 401);
    CHECK(strstr(resp, "WWW-Authenticate: Bearer") && strstr(resp, "urn:ietf:params:scim:api:messages:2.0:Error"));
    CHECK(scim_call("GET", "/scim/v2/Users", "scim-test-token-0123456789abcdefghijklmnoX", NULL, resp, sizeof resp) == 401);
    CHECK(scim_call("GET", "/scim/v2/ServiceProviderConfig", SCIM_TOKEN, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "application/scim+json") && strstr(resp, "\"patch\":{\"supported\":true}"));
    CHECK(scim_call("GET", "/scim/v2/Groups", SCIM_TOKEN, NULL, resp, sizeof resp) == 501);

    /* Made, bound to its address; the same address again is refused. */
    const char *SAM = "{\"schemas\":[\"urn:ietf:params:scim:schemas:core:2.0:User\"],\"userName\":\"Sam@Example.com\","
                      "\"name\":{\"givenName\":\"Sam\",\"familyName\":\"Okafor\"},\"externalId\":\"ext-1\",\"active\":true}";
    CHECK(scim_call("POST", "/scim/v2/Users", SCIM_TOKEN, SAM, resp, sizeof resp) == 201);
    uint64_t sam = scim_id_of(resp);
    CHECK(sam != 0 && strstr(resp, "\"userName\":\"sam@example.com\"") && strstr(resp, "\"displayName\":\"Sam Okafor\""));
    CHECK(scim_call("POST", "/scim/v2/Users", SCIM_TOKEN, SAM, resp, sizeof resp) == 409);
    CHECK(scim_call("POST", "/scim/v2/Users", SCIM_TOKEN, "{\"userName\":\"nobody\"}", resp, sizeof resp) == 400);

    /* Found by its address, by the provider's id, and by its own. */
    CHECK(scim_call("GET", "/scim/v2/Users?filter=userName%20eq%20%22SAM%40example.com%22", SCIM_TOKEN, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"totalResults\":1") && scim_id_of(resp) == sam);
    CHECK(scim_call("GET", "/scim/v2/Users?filter=externalId%20eq%20%22ext-1%22", SCIM_TOKEN, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"totalResults\":1"));
    CHECK(scim_call("GET", "/scim/v2/Users?filter=userName%20sw%20%22s%22", SCIM_TOKEN, NULL, resp, sizeof resp) == 400);
    CHECK(scim_call("GET", "/scim/v2/Users?count=1&startIndex=2", SCIM_TOKEN, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"totalResults\":3") && strstr(resp, "\"itemsPerPage\":1") && strstr(resp, "\"startIndex\":2"));
    snprintf(path, sizeof path, "/scim/v2/Users/%llu", (unsigned long long)sam);
    CHECK(scim_call("GET", path, SCIM_TOKEN, NULL, resp, sizeof resp) == 200 && scim_id_of(resp) == sam);
    CHECK(scim_call("GET", "/scim/v2/Users/999999", SCIM_TOKEN, NULL, resp, sizeof resp) == 404);

    /* Renamed by PATCH. */
    CHECK(scim_call("PATCH", path, SCIM_TOKEN, "{\"Operations\":[{\"op\":\"replace\",\"path\":\"displayName\",\"value\":\"Sam O.\"}]}",
                    resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"displayName\":\"Sam O.\"") != NULL);

    /* Deactivated: bob's live connection hears it and is dropped, his sessions go. */
    client b;
    CHECK(seam_open(&b) == 0 && do_handshake(&b) == 0);
    uint64_t ub = 0;
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0 && ub == bob);
    snprintf(path, sizeof path, "/scim/v2/Users/%llu", (unsigned long long)bob);
    CHECK(scim_call("PATCH", path, SCIM_TOKEN, "{\"Operations\":[{\"op\":\"Replace\",\"path\":\"active\",\"value\":\"False\"}]}",
                    resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"active\":false") != NULL);
    {
        ocw_header hdr; ocw_rbuf p;
        CHECK(read_type(&b, OCW_MSG_USER_UPDATED, &hdr, &p) == 0);
        ocw_user_updated uu;
        CHECK(ocw_decode_user_updated(&p, &uu) == OCW_OK && uu.user_id == bob && uu.disabled == 1);
    }
    client_close(&b);
    /* Brought back, and deactivated again by DELETE, which erases nothing. */
    CHECK(scim_call("PATCH", path, SCIM_TOKEN, "{\"Operations\":[{\"op\":\"replace\",\"value\":{\"active\":true}}]}",
                    resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"active\":true") != NULL);
    CHECK(scim_call("DELETE", path, SCIM_TOKEN, NULL, resp, sizeof resp) == 204);
    CHECK(scim_call("GET", path, SCIM_TOKEN, NULL, resp, sizeof resp) == 200 && strstr(resp, "\"active\":false"));

    /* An owner is out of reach. */
    snprintf(path, sizeof path, "/scim/v2/Users/%llu", (unsigned long long)alice);
    CHECK(scim_call("DELETE", path, SCIM_TOKEN, NULL, resp, sizeof resp) == 403);
    CHECK(scim_call("PATCH", path, SCIM_TOKEN, "{\"Operations\":[{\"op\":\"replace\",\"path\":\"active\",\"value\":false}]}",
                    resp, sizeof resp) == 403);

    /* What is on disk: bob's sessions ended; each change audited, no token in any row. */
    {
        sqlite3 *db = NULL;
        CHECK(sqlite3_open_v2(tpath("itest_scim.db"), &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
        char sql[300];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM sessions WHERE user_id=%llu;", (unsigned long long)bob);
        CHECK(mcp_scalar(db, sql) == 0);
        CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE action='scim.create';") == 1);
        CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE action='scim.update';") == 1);
        CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE action='scim.deactivate';") == 2);
        CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE action='scim.activate';") == 1);
        CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE COALESCE(detail,'') LIKE '%scim-test-token%';") == 0);
        CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM users WHERE scim_external_id='ext-1' AND subject='scim:sam@example.com';") == 1);
        sqlite3_close(db);
    }
    own_end(&own);
    unsetenv("OPENCHIME_SCIM_TOKEN");
}

/* alice sends `text` to channel 1 over her socket; the message's id. */
static uint64_t mcp_seed(client *a, const char *text, uint8_t tag) {
    uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s = {0}; s.channel_id = OCD_DEFAULT_CHANNEL; memset(s.idem, tag, OCW_IDEM_SIZE);
    s.body = ocw_slice_str(text);
    if (ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) != OCW_OK || send_frame(a, buf, w.len) != 0) return 0;
    ocw_header hdr; ocw_rbuf p;
    if (read_type(a, OCW_MSG_SEND_ACK, &hdr, &p) != 0) return 0;
    ocw_send_ack ack;
    if (ocw_decode_send_ack(&p, &ack) != OCW_OK) return 0;
    if (read_type(a, OCW_MSG_BROADCAST, &hdr, &p) != 0) return 0;
    return ack.message_id;
}

/* Search channels (SEARCH-CHANNELS.md). */
static int read_error(client *c, uint16_t *code);   /* below */
static int main_db_int(const char *sql);           /* below */
static void main_db_exec(const char *sql);         /* below */
static uint64_t sc_channel(client *c, const char *name, int is_public) {
    uint8_t buf[256]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_channel cc = { ocw_slice_str(name), (uint8_t)is_public, {0}, {0} };
    if (ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &cc) != OCW_OK || send_frame(c, buf, w.len) != 0) return 0;
    if (read_type(c, OCW_MSG_CHANNEL_INFO, &hdr, &p) != 0) return 0;
    static ocw_channel_info ci;
    return ocw_decode_channel_info(&p, &ci) == OCW_OK ? ci.channel_id : 0;
}

static uint64_t sc_post(client *c, uint64_t ch, const char *text, uint8_t tag) {
    uint8_t buf[512]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s = {0}; s.channel_id = ch; memset(s.idem, tag, OCW_IDEM_SIZE); s.body = ocw_slice_str(text);
    if (ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) != OCW_OK || send_frame(c, buf, w.len) != 0) return 0;
    if (read_type(c, OCW_MSG_SEND_ACK, &hdr, &p) != 0) return 0;
    ocw_send_ack ack;
    return ocw_decode_send_ack(&p, &ack) == OCW_OK ? ack.message_id : 0;
}

/* A search channel made: its id, and the scope its SEARCH_CHANNEL_INFO said;
 * 0 and the refusal's code in *code. */
static uint64_t sc_make(client *c, const char *name, const char *query, uint8_t scope, uint16_t *code) {
    uint8_t buf[1024]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_search_channel m = { ocw_slice_str(name), ocw_slice_str(query), scope };
    *code = 0;
    if (ocw_encode_create_search_channel(&w, OCW_PROTOCOL_VERSION, &m) != OCW_OK || send_frame(c, buf, w.len) != 0) return 0;
    for (int i = 0; i < 16; i++) {
        if (read_frame_raw(c, &hdr, &p) != 0) return 0;
        if (hdr.msg_type == OCW_MSG_ERROR) { ocw_error e; if (ocw_decode_error(&p, &e) == OCW_OK) *code = e.code; return 0; }
        if (hdr.msg_type == OCW_MSG_CHANNEL_INFO) {
            static ocw_channel_info ci;
            if (ocw_decode_channel_info(&p, &ci) != OCW_OK || ci.kind != OCW_CHANNEL_KIND_SEARCH) return 0;
            if (read_type(c, OCW_MSG_SEARCH_CHANNEL_INFO, &hdr, &p) != 0) return 0;
            ocw_search_channel_info si;
            if (ocw_decode_search_channel_info(&p, &si) != OCW_OK || si.channel_id != ci.channel_id || si.scope != scope ||
                si.query.len != strlen(query) || memcmp(si.query.ptr, query, si.query.len)) return 0;
            return ci.channel_id;
        }
    }
    return 0;
}

/* A page of `ch`: its bodies, a line each, oldest first. */
static void sc_page(client *c, uint64_t ch, char *out, size_t cap) {
    uint8_t buf[64]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;
    out[0] = '\0';
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_history_request hr = { ch, 0, 50 };
    CHECK(ocw_encode_history_request(&w, OCW_PROTOCOL_VERSION, &hr) == OCW_OK && send_frame(c, buf, w.len) == 0);
    for (int i = 0; i < 128; i++) {
        if (read_frame_raw(c, &hdr, &p) != 0) break;
        if (hdr.msg_type == OCW_MSG_BACKFILL_DONE) break;
        ocw_broadcast bc;
        if (hdr.msg_type == OCW_MSG_BROADCAST && ocw_decode_broadcast(&p, &bc) == OCW_OK && bc.channel_id == ch) {
            size_t n = strlen(out);
            snprintf(out + n, cap - n, "%.*s\n", (int)bc.body.len, (const char *)bc.body.ptr);
        }
    }
}

/* A search channel's contents are what its query matches -- public channels
 * for a public one, and its creator's own conversations too for a personal
 * one -- read as a page, history included, each new match sent in as it is
 * posted; it takes no message, no archive, and no second member when
 * personal; its creator alone changes its query, which says so in it; and a
 * person holds twenty. */
static int read_frame_or_quiet(client *c, ocw_header *hdr, ocw_rbuf *p);   /* fwd */
static void test_search_channels(void) {
    daemon_t own;
    CHECK(own_begin(&own, "itest_search.db") == 0);
    ocd_dbwriter *dbw2 = own.dbw;
    if (!dbw2) return;
    CHECK(ocd_dbwriter_register_local(dbw2, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB) != 0);
    CHECK(ocd_dbwriter_register_local(dbw2, "bob", "pw-bob", OCW_ROLE_MEMBER, PW_KIB) != 0);
    client a, b;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0);
    CHECK(seam_open(&b) == 0 && do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0 && do_auth(&b, "bob", "pw-bob", &ub) == 0);
    ocw_header hdr; ocw_rbuf p;
    uint16_t code = 0;
    static char page[16384];
    uint64_t ops = sc_channel(&b, "ops", 1), secret = sc_channel(&a, "secret", 0);
    CHECK(ops && secret);
    CHECK(sc_post(&b, ops, "release candidate one", 0x31) != 0);
    CHECK(sc_post(&a, secret, "release of the secret plan", 0x32) != 0);
    CHECK(sc_post(&b, ops, "lunch at noon", 0x33) != 0);

    /* Public: what public channels hold, history included; nothing private. */
    uint64_t pub = sc_make(&a, "Releases", "release", OCW_SEARCH_SCOPE_PUBLIC, &code);
    CHECK(pub != 0);
    sc_page(&a, pub, page, sizeof page);
    CHECK(strstr(page, "release candidate one\n") && !strstr(page, "secret") && !strstr(page, "lunch"));
    /* A client holding nothing of it is given it as any channel is, by backfill. */
    { uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
      ocw_cursor cur = { pub, 0 };
      ocw_backfill_request req = { 1, &cur };
      CHECK(ocw_encode_backfill_request(&w, OCW_PROTOCOL_VERSION, &req) == OCW_OK && send_frame(&a, buf, w.len) == 0);
      int found = 0;
      for (int i = 0; i < 32 && !found; i++) {
          if (read_frame_raw(&a, &hdr, &p) != 0 || hdr.msg_type == OCW_MSG_BACKFILL_DONE) break;
          ocw_broadcast bc;
          if (hdr.msg_type == OCW_MSG_BROADCAST && ocw_decode_broadcast(&p, &bc) == OCW_OK && bc.channel_id == pub &&
              bc.body.len == 21 && !memcmp(bc.body.ptr, "release candidate one", 21)) found = 1;
      }
      CHECK(found); }
    /* Personal: the creator's own conversations as well. */
    uint64_t mine = sc_make(&a, "", "release", OCW_SEARCH_SCOPE_PERSONAL, &code);
    CHECK(mine != 0);
    sc_page(&a, mine, page, sizeof page);
    CHECK(strstr(page, "release candidate one\n") && strstr(page, "release of the secret plan\n"));

    /* A new match is sent into both, as it is posted. */
    uint64_t m2 = sc_post(&b, ops, "release two is out", 0x34);
    CHECK(m2 != 0);
    int in_pub = 0, in_mine = 0;
    for (int i = 0; i < 16 && !(in_pub && in_mine); i++) {
        if (read_type(&a, OCW_MSG_BROADCAST, &hdr, &p) != 0) break;
        ocw_broadcast bc;
        if (ocw_decode_broadcast(&p, &bc) != OCW_OK || bc.message_id != m2) continue;
        in_pub |= bc.channel_id == pub;
        in_mine |= bc.channel_id == mine;
    }
    CHECK(in_pub && in_mine);

    /* An edit and a delete of a match show on the next read of both. */
    uint64_t m3 = sc_post(&b, ops, "release three draft", 0x37);
    CHECK(m3 != 0);
    { uint8_t buf[256]; ocw_wbuf w;
      ocw_wbuf_init(&w, buf, sizeof buf);
      ocw_edit e = { ops, m3, ocw_slice_str("release three, revised") };
      CHECK(ocw_encode_edit(&w, OCW_PROTOCOL_VERSION, &e) == OCW_OK && send_frame(&b, buf, w.len) == 0);
      CHECK(read_type(&b, OCW_MSG_MSG_EDITED, &hdr, &p) == 0); }
    while (read_frame_or_quiet(&a, &hdr, &p) == 1) {}
    sc_page(&a, pub, page, sizeof page);
    CHECK(strstr(page, "release three, revised\n") && !strstr(page, "release three draft"));
    sc_page(&a, mine, page, sizeof page);
    CHECK(strstr(page, "release three, revised\n") && !strstr(page, "release three draft"));
    { uint8_t buf[64]; ocw_wbuf w;
      ocw_wbuf_init(&w, buf, sizeof buf);
      ocw_delete d = { ops, m3 };
      CHECK(ocw_encode_delete(&w, OCW_PROTOCOL_VERSION, &d) == OCW_OK && send_frame(&b, buf, w.len) == 0);
      CHECK(read_type(&b, OCW_MSG_MSG_DELETED, &hdr, &p) == 0); }
    while (read_frame_or_quiet(&a, &hdr, &p) == 1) {}
    while (read_frame_or_quiet(&b, &hdr, &p) == 1) {}
    sc_page(&a, pub, page, sizeof page);
    CHECK(!strstr(page, "release three") && strstr(page, "release two is out\n"));
    sc_page(&a, mine, page, sizeof page);
    CHECK(!strstr(page, "release three") && strstr(page, "release two is out\n"));

    /* It takes no message, and no archive. */
    CHECK(sc_post(&a, pub, "into the lens", 0x35) == 0);
    { uint8_t buf[256]; ocw_wbuf w;
      ocw_wbuf_init(&w, buf, sizeof buf);
      ocw_send s = {0}; s.channel_id = pub; memset(s.idem, 0x36, OCW_IDEM_SIZE); s.body = ocw_slice_str("again");
      CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK && send_frame(&a, buf, w.len) == 0);
      CHECK(read_error(&a, &code) == 0 && code == OCW_ERR_SEARCH_CHANNEL);
      ocw_wbuf_init(&w, buf, sizeof buf);
      ocw_update_channel uc = { pub, OCW_CHUP_ARCHIVE, ocw_slice_str("") };
      CHECK(ocw_encode_update_channel(&w, OCW_PROTOCOL_VERSION, &uc) == OCW_OK && send_frame(&a, buf, w.len) == 0);
      CHECK(read_error(&a, &code) == 0 && code == OCW_ERR_SEARCH_CHANNEL);
      /* A personal one, no second member; a public one takes bob. */
      ocw_wbuf_init(&w, buf, sizeof buf);
      ocw_channel_member_op op = { mine, ub };
      CHECK(ocw_encode_invite_to_channel(&w, OCW_PROTOCOL_VERSION, &op) == OCW_OK && send_frame(&a, buf, w.len) == 0);
      CHECK(read_error(&a, &code) == 0 && code == OCW_ERR_SEARCH_PERSONAL);
      ocw_wbuf_init(&w, buf, sizeof buf);
      op.channel_id = pub;
      CHECK(ocw_encode_invite_to_channel(&w, OCW_PROTOCOL_VERSION, &op) == OCW_OK && send_frame(&a, buf, w.len) == 0);
      CHECK(read_type(&b, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0); }
    char q[256];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM channel_members WHERE channel_id=%llu;", (unsigned long long)pub);
    CHECK(main_db_int(q) == 2);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM channel_members WHERE channel_id=%llu;", (unsigned long long)mine);
    CHECK(main_db_int(q) == 1);
    sc_page(&b, pub, page, sizeof page);                               /* bob reads what alice does */
    CHECK(strstr(page, "release candidate one\n") && strstr(page, "release two is out\n") && !strstr(page, "secret"));

    /* Only its creator changes its query; the change is said in it, to both. */
    { uint8_t buf[256]; ocw_wbuf w;
      ocw_wbuf_init(&w, buf, sizeof buf);
      ocw_set_search_query sq = { pub, ocw_slice_str("candidate") };
      CHECK(ocw_encode_set_search_query(&w, OCW_PROTOCOL_VERSION, &sq) == OCW_OK && send_frame(&b, buf, w.len) == 0);
      CHECK(read_error(&b, &code) == 0 && code == OCW_ERR_FORBIDDEN);
      CHECK(send_frame(&a, buf, w.len) == 0);
      CHECK(read_type(&b, OCW_MSG_SEARCH_CHANNEL_INFO, &hdr, &p) == 0);
      ocw_search_channel_info si;
      CHECK(ocw_decode_search_channel_info(&p, &si) == OCW_OK && si.channel_id == pub && si.query.len == 9);
      CHECK(read_type(&a, OCW_MSG_SEARCH_CHANNEL_INFO, &hdr, &p) == 0); }                /* alice too */
    sc_page(&b, pub, page, sizeof page);
    CHECK(strstr(page, "release candidate one\n") && !strstr(page, "release two") &&
          strstr(page, "changed this channel's search to \"candidate\""));

    /* A query that is nothing is refused; and twenty is the most one person holds. */
    CHECK(sc_make(&a, "x", "   ", OCW_SEARCH_SCOPE_PUBLIC, &code) == 0 && code == OCW_ERR_SEARCH_QUERY);
    for (int i = 0; i < 18; i++) CHECK(sc_make(&a, "more", "lunch", OCW_SEARCH_SCOPE_PERSONAL, &code) != 0);
    CHECK(sc_make(&a, "one too many", "lunch", OCW_SEARCH_SCOPE_PERSONAL, &code) == 0 && code == OCW_ERR_SEARCH_LIMIT);

    /* Signing in, its members are told each one's query. */
    client b2;
    CHECK(seam_open(&b2) == 0 && do_handshake(&b2) == 0 && do_auth(&b2, "bob", "pw-bob", &ub) == 0);
    { uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
      CHECK(ocw_encode_list_channels(&w, OCW_PROTOCOL_VERSION) == OCW_OK && send_frame(&b2, buf, w.len) == 0);
      CHECK(read_type(&b2, OCW_MSG_SEARCH_CHANNEL_INFO, &hdr, &p) == 0);
      ocw_search_channel_info si;
      CHECK(ocw_decode_search_channel_info(&p, &si) == OCW_OK && si.channel_id == pub && si.creator_id == ua); }
    client_close(&b2);
    client_close(&b);
    client_close(&a);
    own_end(&own);
}

/* The web widget (WEB-WIDGET.md): one request as a site's page sends it,
 * from `source`; its status, and the whole response in `resp`. */
#define WG_SITE "https://shop.test"
static uint64_t read_group_info(client *c, const char *handle, uint16_t *n_members);   /* below */
static int main_db_int(const char *sql);                                                 /* below */
static int wg_call(const char *source, const char *method, const char *path, const char *origin, const char *token,
                   const char *body, char *resp, size_t cap) {
    static char req[40000];
    char ob[300] = "", ab[120] = "";
    if (origin) snprintf(ob, sizeof ob, "Origin: %s\r\n", origin);
    if (token) snprintf(ab, sizeof ab, "Authorization: Bearer %s\r\n", token);
    size_t bl = body ? strlen(body) : 0;
    int n = snprintf(req, sizeof req, "%s %s HTTP/1.1\r\nHost: chat.test\r\n%s%sContent-Type: application/json\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n%s", method, path, ob, ab, bl, body ? body : "");
    if (n < 0 || (size_t)n >= sizeof req) { resp[0] = '\0'; return -1; }
    return seam_http_from(source, 0, req, (size_t)n, resp, cap);
}

/* A new visitor's token (64 hex characters), and its id. */
static int wg_session(const char *source, char tok[65], uint64_t *visitor) {
    static char resp[4096];
    if (wg_call(source, "POST", "/widget/v1/session", WG_SITE, NULL, "{}", resp, sizeof resp) != 201) return -1;
    const char *t = strstr(resp, "\"token\":\""), *v = strstr(resp, "\"visitor\":");
    if (!t || !v) return -1;
    snprintf(tok, 65, "%.64s", t + 9);
    *visitor = strtoull(v + 10, NULL, 10);
    return strlen(tok) == 64 ? 0 : -1;
}

/* Off, the widget is nowhere: every path of it 404. */
static void test_widget_off(void) {
    char resp[2048];
    CHECK(wg_call("10.1.0.1", "POST", "/widget/v1/session", WG_SITE, NULL, "{}", resp, sizeof resp) == 404);
    CHECK(wg_call("10.1.0.1", "GET", "/widget/v1/poll", WG_SITE, NULL, NULL, resp, sizeof resp) == 404);
    CHECK(wg_call("10.1.0.1", "GET", "/widget/v1/widget.js", NULL, NULL, NULL, resp, sizeof resp) == 404);
}

/* What a site loads: the bubble, asked for again at each use, and the panel's
 * files, each under the name of what it holds and kept for good; to any site,
 * since they are public; under no other name. */
static void widget_files(void) {
    static char resp[65536];
    CHECK(wg_call("10.2.9.1", "GET", "/widget/v1/widget.js", NULL, NULL, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "Content-Type: text/javascript") && strstr(resp, "Cache-Control: no-cache\r\n") && strstr(resp, "ETag: \"") &&
          strstr(resp, "Access-Control-Allow-Origin: *\r\n") && strstr(resp, "stand in for widget.js"));
    CHECK(wg_call("10.2.9.1", "GET", "/widget/v1/licenses.txt", NULL, NULL, NULL, resp, sizeof resp) == 200 && strstr(resp, "stand in for licenses.txt"));
    static const struct { const unsigned char *body; const size_t *len; const char *ext, *type; } P[] = {
        { ocd_widget_panel_js, &ocd_widget_panel_js_len, "js", "Content-Type: text/javascript" },
        { ocd_widget_panel_css, &ocd_widget_panel_css_len, "css", "Content-Type: text/css" },
    };
    for (int i = 0; i < 2; i++) {
        unsigned char h[32];
        char path[80];
        mbedtls_sha256(P[i].body, *P[i].len, h, 0);
        int n = snprintf(path, sizeof path, "/widget/v1/panel.");
        for (int k = 0; k < 8; k++) n += snprintf(path + n, sizeof path - (size_t)n, "%02x", h[k]);
        snprintf(path + n, sizeof path - (size_t)n, ".%s", P[i].ext);
        CHECK(wg_call("10.2.9.1", "GET", path, "https://evil.test", NULL, NULL, resp, sizeof resp) == 200);
        CHECK(strstr(resp, P[i].type) && strstr(resp, "immutable\r\n") && strstr(resp, "Access-Control-Allow-Origin: *\r\n") &&
              strstr(resp, "Cross-Origin-Resource-Policy: cross-origin\r\n"));
        path[n - 1] = path[n - 1] == '0' ? '1' : '0';
        CHECK(wg_call("10.2.9.1", "GET", path, NULL, NULL, NULL, resp, sizeof resp) == 404);
    }
}

/* On: only the sites allowed, each answered with its CORS headers; a session
 * made and resumed by its token; a visitor's first message opening a thread in
 * the widget channel that mentions the answering group, whose members follow
 * it; a member's reply reaching a held poll; the visitor nowhere else; and
 * each limit's 429. */
static void test_widget_wire(void) {
    setenv("OPENCHIME_WIDGET", "on", 1);
    setenv("OPENCHIME_WIDGET_ORIGINS", WG_SITE ", https://other.test", 1);
    setenv("OPENCHIME_WIDGET_CHANNEL", "help", 1);
    setenv("OPENCHIME_WIDGET_ANSWERERS", "support", 1);
    daemon_t own;
    CHECK(own_begin(&own, "itest_widget.db") == 0);
    ocd_dbwriter *dbw2 = own.dbw;
    if (dbw2) {
        CHECK(ocd_dbwriter_register_local(dbw2, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB) != 0);
        CHECK(ocd_dbwriter_register_local(dbw2, "bob", "pw-bob", OCW_ROLE_MEMBER, PW_KIB) != 0);
        client a, b;
        CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0);
        CHECK(seam_open(&b) == 0 && do_handshake(&b) == 0);
        uint64_t ua = 0, ub = 0;
        CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0 && do_auth(&b, "bob", "pw-bob", &ub) == 0);
        ocw_header hdr; ocw_rbuf p;
        uint8_t buf[512]; ocw_wbuf w;
        /* bob makes #help, where the chats land; alice makes @support, with bob in it. */
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_create_channel cch = { ocw_slice_str("help"), 1, {0}, {0} };
        CHECK(ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &cch) == OCW_OK && send_frame(&b, buf, w.len) == 0);
        CHECK(read_type(&b, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
        static ocw_channel_info info;
        CHECK(ocw_decode_channel_info(&p, &info) == OCW_OK);
        uint64_t help = info.channel_id;
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_create_group cg = { ocw_slice_str("support"), ocw_slice_str("Support"), ocw_slice_str("") };
        CHECK(ocw_encode_create_group(&w, OCW_PROTOCOL_VERSION, &cg) == OCW_OK && send_frame(&a, buf, w.len) == 0);
        uint64_t g = read_group_info(&a, "support", NULL);
        static ocw_group_members_op op;
        op.group_id = g; op.count = 1; op.user_ids[0] = ub;
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_group_members_op(&w, OCW_PROTOCOL_VERSION, OCW_MSG_GROUP_ADD_MEMBERS, &op) == OCW_OK &&
              send_frame(&a, buf, w.len) == 0);
        CHECK(read_group_info(&a, "support", NULL) == g);

        widget_files();
        static char resp[65536];
        /* Only the sites allowed; they are told so in CORS. */
        CHECK(wg_call("10.2.0.1", "POST", "/widget/v1/session", "https://evil.test", NULL, "{}", resp, sizeof resp) == 403);
        CHECK(strstr(resp, "Access-Control-Allow-Origin") == NULL);
        CHECK(wg_call("10.2.0.1", "POST", "/widget/v1/session", NULL, NULL, "{}", resp, sizeof resp) == 403);
        CHECK(wg_call("10.2.0.1", "OPTIONS", "/widget/v1/send", WG_SITE, NULL, NULL, resp, sizeof resp) == 204);
        CHECK(strstr(resp, "Access-Control-Allow-Origin: " WG_SITE "\r\n") && strstr(resp, "Authorization"));

        /* A session: made, its token shown once; resumed by it; a wrong one refused. */
        char tok[65];
        uint64_t vis = 0;
        CHECK(wg_session("10.2.0.2", tok, &vis) == 0 && vis != 0);
        char body[200];
        snprintf(body, sizeof body, "{\"token\":\"%s\"}", tok);
        CHECK(wg_call("10.2.0.2", "POST", "/widget/v1/session", WG_SITE, NULL, body, resp, sizeof resp) == 200);
        CHECK(strstr(resp, "\"token\"") == NULL && strtoull(strstr(resp, "\"visitor\":") + 10, NULL, 10) == vis);
        char wrong[65];
        memset(wrong, 'a', 64); wrong[64] = '\0';
        snprintf(body, sizeof body, "{\"token\":\"%s\"}", wrong);
        CHECK(wg_call("10.2.0.2", "POST", "/widget/v1/session", WG_SITE, NULL, body, resp, sizeof resp) == 401);
        CHECK(wg_call("10.2.0.2", "POST", "/widget/v1/send", WG_SITE, wrong, "{\"type\":\"message\",\"text\":\"hi\"}",
                      resp, sizeof resp) == 401);
        char q[300];
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM users WHERE id=%llu AND kind='visitor';", (unsigned long long)vis);
        CHECK(main_db_int(q) == 1);
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM widget_sessions WHERE user_id=%llu AND length(token_hash)=32 "
                              "AND origin='" WG_SITE "';", (unsigned long long)vis);
        CHECK(main_db_int(q) == 1);

        /* Malformed, blank and too long are refused. */
        CHECK(wg_call("10.2.0.3", "POST", "/widget/v1/send", WG_SITE, tok, "{\"type\":\"msg\"}", resp, sizeof resp) == 400);
        CHECK(wg_call("10.2.0.3", "POST", "/widget/v1/send", WG_SITE, tok, "{\"type\":\"message\",\"text\":\"  \"}",
                      resp, sizeof resp) == 400);
        static char longb[5000];
        int ln = snprintf(longb, sizeof longb, "{\"type\":\"message\",\"text\":\"");
        for (int i = 0; i < 4001; i++) longb[ln++] = 'x';
        snprintf(longb + ln, sizeof longb - (size_t)ln, "\"}");
        CHECK(wg_call("10.2.0.3", "POST", "/widget/v1/send", WG_SITE, tok, longb, resp, sizeof resp) == 400);

        /* The first message: a thread in #help, its root mentioning @support,
         * which bob is told of and follows; the message is a reply in it. */
        CHECK(wg_call("10.2.0.4", "POST", "/widget/v1/send", WG_SITE, tok,
                      "{\"type\":\"message\",\"text\":\"Where is my order?\"}", resp, sizeof resp) == 202);
        {   /* bob is told of it in #help (past the notice of his joining @support). */
            ocw_broadcast bc;
            int got = 0;
            for (int i = 0; i < 8 && !got; i++) {
                if (read_type(&b, OCW_MSG_BROADCAST, &hdr, &p) != 0 || ocw_decode_broadcast(&p, &bc) != OCW_OK) break;
                got = bc.channel_id == help;
            }
            static const char OPEN[] = "Chat with a visitor (from " WG_SITE ") @support";
            CHECK(got && bc.author_id == vis && bc.body.len == sizeof OPEN - 1 && !memcmp(bc.body.ptr, OPEN, sizeof OPEN - 1));
        }
        CHECK(read_type(&b, OCW_MSG_THREAD_REPLY, &hdr, &p) == 0);
        snprintf(q, sizeof q, "SELECT thread_root FROM widget_sessions WHERE user_id=%llu;", (unsigned long long)vis);
        int root = main_db_int(q);
        CHECK(root > 0);
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE parent_id=%d AND author_id=%llu AND "
                              "CAST(body AS TEXT)='Where is my order?';", root, (unsigned long long)vis);
        CHECK(main_db_int(q) == 1);
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM thread_follows WHERE root_id=%d AND user_id=%llu AND state=1;",
                 root, (unsigned long long)ub);
        CHECK(main_db_int(q) == 1);
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM mentions WHERE message_id=%d AND user_id=%llu;", root, (unsigned long long)ub);
        CHECK(main_db_int(q) == 1);                                     /* @support reaches bob */
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM channel_members WHERE user_id=%llu;", (unsigned long long)vis);
        CHECK(main_db_int(q) == 0);                                     /* a member of nothing */

        /* A poll with nothing new is held; bob's reply answers it. */
        snprintf(q, sizeof q, "SELECT MAX(id) FROM messages WHERE parent_id=%d;", root);
        int last = main_db_int(q);
        client hp;
        CHECK(http_seam_open(&hp) == 0);
        char preq[600];
        int pn = snprintf(preq, sizeof preq, "GET /widget/v1/poll?after=%d HTTP/1.1\r\nHost: chat.test\r\nOrigin: " WG_SITE
                          "\r\nAuthorization: Bearer %s\r\nConnection: close\r\n\r\n", last, tok);
        CHECK(send_frame(&hp, (const uint8_t *)preq, (size_t)pn) == 0);
        CHECK(http_read_response(&hp, resp, sizeof resp) == 0);          /* held */
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_send_reply sr = {0}; sr.channel_id = help; memset(sr.idem, 0x77, OCW_IDEM_SIZE);
        sr.parent_id = (uint64_t)root; sr.body = ocw_slice_str("It ships today.");
        CHECK(ocw_encode_send_reply(&w, OCW_PROTOCOL_VERSION, &sr) == OCW_OK && send_frame(&b, buf, w.len) == 0);
        CHECK(read_type(&b, OCW_MSG_SEND_ACK, &hdr, &p) == 0);
        CHECK(http_read_response(&hp, resp, sizeof resp) > 0 && !strncmp(resp, "HTTP/1.1 200", 12));
        CHECK(strstr(resp, "\"from\":\"bob\",\"text\":\"It ships today.\"") && strstr(resp, "\"mine\":false") &&
              !strstr(resp, "Where is my order?"));
        CHECK(strstr(resp, "Access-Control-Allow-Origin: " WG_SITE));
        /* From the start: the visitor's own, then bob's. */
        CHECK(wg_call("10.2.0.5", "GET", "/widget/v1/poll?after=0", WG_SITE, tok, NULL, resp, sizeof resp) == 200);
        { const char *mine = strstr(resp, "\"from\":\"you\",\"text\":\"Where is my order?\""), *his = strstr(resp, "It ships today.");
          CHECK(mine && his && mine < his && !strstr(resp, "Chat with a visitor")); }

        /* Whoever asks, the writer holds a visitor's post to its own thread:
         * not into another thread, not a second chat, not another channel. */
        {
            ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_send sd = {0}; sd.channel_id = help; memset(sd.idem, 0x78, OCW_IDEM_SIZE); sd.body = ocw_slice_str("Team note");
            CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &sd) == OCW_OK && send_frame(&b, buf, w.len) == 0);
            CHECK(read_type(&b, OCW_MSG_SEND_ACK, &hdr, &p) == 0);
            ocw_send_ack ack; CHECK(ocw_decode_send_ack(&p, &ack) == OCW_OK);
            const struct { int type; uint64_t channel, parent; } forged[3] = {
                { OCD_JOB_SEND_REPLY, help, ack.message_id }, { OCD_JOB_SEND, help, 0 }, { OCD_JOB_SEND, 1, 0 },
            };
            for (int k = 0; k < 3; k++) {
                ocd_job *j = ocd_job_new(forged[k].type, 0);
                CHECK(j && ocd_job_set_body(j, (const uint8_t *)"sneaky", 6) == 0);
                if (!j) continue;
                j->user_id = vis; j->widget = vis; j->channel_id = forged[k].channel; j->parent_id = forged[k].parent;
                memset(j->idem, 0x60 + k, sizeof j->idem);
                ocd_dbwriter_submit(dbw2, j);
            }
            ocd_netloop_seam_pump(g_d->t);
            CHECK(main_db_int("SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='sneaky';") == 0);
        }

        /* Another visitor sees nothing of it: held, then answered empty when its time is up. */
        char tok2[65];
        uint64_t vis2 = 0;
        CHECK(wg_session("10.2.0.6", tok2, &vis2) == 0 && vis2 != vis);
        client hp2;
        CHECK(http_seam_open(&hp2) == 0);
        pn = snprintf(preq, sizeof preq, "GET /widget/v1/poll HTTP/1.1\r\nHost: chat.test\r\nOrigin: " WG_SITE
                      "\r\nAuthorization: Bearer %s\r\nConnection: close\r\n\r\n", tok2);
        CHECK(send_frame(&hp2, (const uint8_t *)preq, (size_t)pn) == 0);
        CHECK(http_read_response(&hp2, resp, sizeof resp) == 0);
        pass_ms(OCD_WIDGET_POLL_MS + 1000);
        CHECK(http_read_response(&hp2, resp, sizeof resp) > 0 && strstr(resp, "{\"messages\":[]}"));

        /* A new visitor's first message and first poll, under way together: the poll, which knows
         * of no chat, is answered by the message that begins it. */
        {
            char tok5[65];
            uint64_t vis5 = 0;
            client sp5, hp5;
            CHECK(wg_session("10.2.0.9", tok5, &vis5) == 0);
            CHECK(http_seam_open(&sp5) == 0 && http_seam_open(&hp5) == 0);
            ocd_dbwriter_hold(dbw2, OCD_DBW_HOLD_ALL);
            pn = snprintf(preq, sizeof preq, "POST /widget/v1/send HTTP/1.1\r\nHost: chat.test\r\nOrigin: " WG_SITE
                          "\r\nAuthorization: Bearer %s\r\nContent-Length: 44\r\n\r\n{\"type\":\"message\",\"text\":\"Is anyone there?\"}", tok5);
            CHECK(send_frame(&sp5, (const uint8_t *)preq, (size_t)pn) == 0);
            pn = snprintf(preq, sizeof preq, "GET /widget/v1/poll HTTP/1.1\r\nHost: chat.test\r\nOrigin: " WG_SITE
                          "\r\nAuthorization: Bearer %s\r\n\r\n", tok5);
            CHECK(send_frame(&hp5, (const uint8_t *)preq, (size_t)pn) == 0);
            ocd_dbwriter_hold(dbw2, 0);
            CHECK(http_read_response(&sp5, resp, sizeof resp) > 0 && !strncmp(resp, "HTTP/1.1 202", 12));
            CHECK(http_read_response(&hp5, resp, sizeof resp) > 0 && strstr(resp, "\"from\":\"you\",\"text\":\"Is anyone there?\","));
        }

        /* The WebSocket: only from an allowed site; nothing before its
         * session; then what the visitor has not seen, every reply as it is
         * posted, and its own messages into its chat -- a new visitor's chat
         * begun by its first. */
        {
            static const char UPG[] = "GET /widget/v1/ws HTTP/1.1\r\nHost: chat.test\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\nOrigin: %s\r\n\r\n";
            char up[400];
            client ws;
            int un = snprintf(up, sizeof up, UPG, "https://evil.test");
            CHECK(http_seam_open(&ws) == 0 && send_frame(&ws, (const uint8_t *)up, (size_t)un) == 0);
            CHECK(http_read_response(&ws, resp, sizeof resp) > 0 && !strncmp(resp, "HTTP/1.1 403", 12));
            un = snprintf(up, sizeof up, UPG, WG_SITE);
            CHECK(http_seam_open(&ws) == 0 && send_frame(&ws, (const uint8_t *)up, (size_t)un) == 0);
            CHECK(http_read_response(&ws, resp, sizeof resp) > 0 && !strncmp(resp, "HTTP/1.1 101", 12));
            static const char EARLY[] = "{\"type\":\"message\",\"text\":\"hello?\"}";
            CHECK(send_frame(&ws, (const uint8_t *)EARLY, sizeof EARLY - 1) == 0);
            CHECK(http_read_response(&ws, resp, sizeof resp) > 0 && strstr(resp, "{\"type\":\"error\",\"error\":\"unknown session\"}\n"));
            CHECK(!ocd_netloop_seam_is_open(g_d->t, ws.id));

            CHECK(http_seam_open(&ws) == 0 && send_frame(&ws, (const uint8_t *)up, (size_t)un) == 0);
            char auth[200];
            int an = snprintf(auth, sizeof auth, "{\"type\":\"auth\",\"token\":\"%s\",\"after\":0}", tok);
            CHECK(send_frame(&ws, (const uint8_t *)auth, (size_t)an) == 0);
            CHECK(http_read_response(&ws, resp, sizeof resp) > 0);
            char ready[80];
            snprintf(ready, sizeof ready, "{\"type\":\"ready\",\"visitor\":%llu}\n", (unsigned long long)vis);
            { const char *r0 = strstr(resp, ready), *m1 = strstr(resp, "Where is my order?"), *m2 = strstr(resp, "It ships today.");
              CHECK(r0 && m1 && m2 && r0 < m1 && m1 < m2); }
            /* bob's next reply is pushed as it is posted. */
            ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_send_reply s2 = {0}; s2.channel_id = help; memset(s2.idem, 0x79, OCW_IDEM_SIZE);
            s2.parent_id = (uint64_t)root; s2.body = ocw_slice_str("Anything else?");
            CHECK(ocw_encode_send_reply(&w, OCW_PROTOCOL_VERSION, &s2) == OCW_OK && send_frame(&b, buf, w.len) == 0);
            CHECK(read_type(&b, OCW_MSG_SEND_ACK, &hdr, &p) == 0);
            CHECK(http_read_response(&ws, resp, sizeof resp) > 0 &&
                  strstr(resp, "\"from\":\"bob\",\"text\":\"Anything else?\",") != NULL);
            /* Typing goes nowhere; a message goes into its chat, and comes back as its own. */
            static const char TYPING[] = "{\"type\":\"typing\"}", MSG[] = "{\"type\":\"message\",\"text\":\"No, thanks\"}";
            CHECK(send_frame(&ws, (const uint8_t *)TYPING, sizeof TYPING - 1) == 0 && send_frame(&ws, (const uint8_t *)MSG, sizeof MSG - 1) == 0);
            CHECK(read_type(&b, OCW_MSG_THREAD_REPLY, &hdr, &p) == 0);
            CHECK(http_read_response(&ws, resp, sizeof resp) > 0 &&
                  strstr(resp, "\"from\":\"you\",\"text\":\"No, thanks\",") != NULL);
            snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE parent_id=%d AND author_id=%llu AND "
                                  "CAST(body AS TEXT)='No, thanks';", root, (unsigned long long)vis);
            CHECK(main_db_int(q) == 1);
            /* Still open past the sign-in deadline: its session is its sign-in. */
            pass_ms(60000);
            CHECK(ocd_netloop_seam_is_open(g_d->t, ws.id));

            /* A new visitor's first message over its WebSocket begins its chat. */
            char tok3[65];
            uint64_t vis3 = 0;
            CHECK(wg_session("10.2.0.7", tok3, &vis3) == 0);
            client ws3;
            CHECK(http_seam_open(&ws3) == 0 && send_frame(&ws3, (const uint8_t *)up, (size_t)un) == 0);
            an = snprintf(auth, sizeof auth, "{\"type\":\"auth\",\"token\":\"%s\"}", tok3);
            CHECK(send_frame(&ws3, (const uint8_t *)auth, (size_t)an) == 0);
            static const char HI[] = "{\"type\":\"message\",\"text\":\"Do you ship abroad?\"}";
            CHECK(send_frame(&ws3, (const uint8_t *)HI, sizeof HI - 1) == 0);
            CHECK(http_read_response(&ws3, resp, sizeof resp) > 0 &&
                  strstr(resp, "\"from\":\"you\",\"text\":\"Do you ship abroad?\",") != NULL);
            snprintf(q, sizeof q, "SELECT COUNT(*) FROM widget_sessions s JOIN messages m ON m.parent_id=s.thread_root "
                                  "WHERE s.user_id=%llu AND CAST(m.body AS TEXT)='Do you ship abroad?';", (unsigned long long)vis3);
            CHECK(main_db_int(q) == 1);

            /* The channel archived, nothing more is taken there, and the visitor is told: one with
             * a chat, and one whose chat it would have begun. Another's chat says nothing of it. */
            char tok4[65];
            uint64_t vis4 = 0;
            CHECK(wg_session("10.2.0.8", tok4, &vis4) == 0);
            client ws4;
            CHECK(http_seam_open(&ws4) == 0 && send_frame(&ws4, (const uint8_t *)up, (size_t)un) == 0);
            an = snprintf(auth, sizeof auth, "{\"type\":\"auth\",\"token\":\"%s\"}", tok4);
            CHECK(send_frame(&ws4, (const uint8_t *)auth, (size_t)an) == 0);
            CHECK(http_read_response(&ws4, resp, sizeof resp) > 0 && strstr(resp, "\"type\":\"ready\""));
            static const char NOT_SENT[] = "{\"type\":\"error\",\"error\":\"not sent\"}\n";
            for (int on = 1; on >= 0; on--) {
                ocw_wbuf_init(&w, buf, sizeof buf);
                ocw_update_channel uc = { help, on ? OCW_CHUP_ARCHIVE : OCW_CHUP_UNARCHIVE, ocw_slice_str("") };
                CHECK(ocw_encode_update_channel(&w, OCW_PROTOCOL_VERSION, &uc) == OCW_OK && send_frame(&b, buf, w.len) == 0);
                seam_work(g_d);
                if (!on) break;
                CHECK(send_frame(&ws3, (const uint8_t *)HI, sizeof HI - 1) == 0);
                CHECK(http_read_response(&ws3, resp, sizeof resp) > 0 && strstr(resp, NOT_SENT));
                CHECK(send_frame(&ws4, (const uint8_t *)HI, sizeof HI - 1) == 0);
                CHECK(http_read_response(&ws4, resp, sizeof resp) > 0 && strstr(resp, NOT_SENT));
                CHECK(http_read_response(&ws, resp, sizeof resp) > 0 && !strstr(resp, "not sent"));
                CHECK(main_db_int("SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='Do you ship abroad?';") == 1);
            }
        }

        /* The limits, in a minute of their own: a visitor's ten messages, an
         * address's thirty requests, a site's six hundred; past each, 429 and
         * when to come back. */
        pass_ms(60000);
        int st = 0;
        for (int i = 0; i < 10; i++) {
            char src[32]; snprintf(src, sizeof src, "10.3.0.%d", i + 1);
            st = wg_call(src, "POST", "/widget/v1/send", WG_SITE, tok, "{\"type\":\"message\",\"text\":\"again\"}", resp, sizeof resp);
            CHECK(st == 202);
        }
        CHECK(wg_call("10.3.0.99", "POST", "/widget/v1/send", WG_SITE, tok, "{\"type\":\"message\",\"text\":\"again\"}",
                      resp, sizeof resp) == 429 && strstr(resp, "Retry-After: 60\r\n"));
        for (int i = 0; i < 30; i++)
            CHECK(wg_call("10.4.0.1", "OPTIONS", "/widget/v1/poll", WG_SITE, NULL, NULL, resp, sizeof resp) == 204 || i >= 30);
        CHECK(wg_call("10.4.0.1", "POST", "/widget/v1/session", WG_SITE, NULL, "{}", resp, sizeof resp) == 429);
        int seen = 0;
        for (int i = 0; i < 600 && seen == 0; i++) {
            char src[32]; snprintf(src, sizeof src, "10.5.%d.%d", i / 25, i % 25 + 1);
            if (wg_call(src, "OPTIONS", "/widget/v1/poll", "https://other.test", NULL, NULL, resp, sizeof resp) != 204) seen = i + 1;
        }
        CHECK(seen == 0);
        CHECK(wg_call("10.6.0.1", "OPTIONS", "/widget/v1/poll", "https://other.test", NULL, NULL, resp, sizeof resp) == 429);
        CHECK(wg_call("10.6.0.1", "OPTIONS", "/widget/v1/poll", WG_SITE, NULL, NULL, resp, sizeof resp) == 204);
        client_close(&b);
        client_close(&a);
    }
    own_end(&own);
    unsetenv("OPENCHIME_WIDGET"); unsetenv("OPENCHIME_WIDGET_ORIGINS");
    unsetenv("OPENCHIME_WIDGET_CHANNEL"); unsetenv("OPENCHIME_WIDGET_ANSWERERS");
    char cfgerr[128];
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
}

/* What a connection was sent since it was last asked. */
static size_t wg_heard(client *c, char *resp, size_t cap) {
    size_t n = http_read_response(c, resp, cap);
    ocd_netloop_seam_take_of(c->d->t, c->id);
    return n;
}

/* A visitor's WebSocket signed in with `tok`: what it was told, in `resp`. */
static int wg_ws(client *ws, const char *tok, char *resp, size_t cap) {
    static const char UP[] = "GET /widget/v1/ws HTTP/1.1\r\nHost: chat.test\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                             "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\nOrigin: " WG_SITE "\r\n\r\n";
    char auth[200];
    if (http_seam_open(ws) != 0 || send_frame(ws, (const uint8_t *)UP, sizeof UP - 1) != 0) return -1;
    int n = snprintf(auth, sizeof auth, "{\"type\":\"auth\",\"token\":\"%s\"}", tok);
    if (send_frame(ws, (const uint8_t *)auth, (size_t)n) != 0) return -1;
    return wg_heard(ws, resp, cap) > 0 && strstr(resp, "\"type\":\"ready\"") ? 0 : -1;
}
static int wg_write(client *ws, const char *json) { return send_frame(ws, (const uint8_t *)json, strlen(json)); }
static int wg_post(client *c, uint64_t channel, uint64_t parent, int idem, const char *text) {
    uint8_t buf[512]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;
    ocw_wbuf_init(&w, buf, sizeof buf);
    if (parent) {
        ocw_send_reply r = {0}; r.channel_id = channel; r.parent_id = parent; memset(r.idem, idem, OCW_IDEM_SIZE); r.body = ocw_slice_str(text);
        if (ocw_encode_send_reply(&w, OCW_PROTOCOL_VERSION, &r) != OCW_OK) return -1;
    } else {
        ocw_send r = {0}; r.channel_id = channel; memset(r.idem, idem, OCW_IDEM_SIZE); r.body = ocw_slice_str(text);
        if (ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &r) != OCW_OK) return -1;
    }
    return send_frame(c, buf, w.len) == 0 && read_type(c, OCW_MSG_SEND_ACK, &hdr, &p) == 0 ? 0 : -1;
}

/* Each chat a private channel of its own, with the people who answer in it and
 * nobody else; what is said there reaches the visitor and what is said in a
 * thread there does not; archived, the next message begins another. Outside
 * the hours, or with nobody who answers online, a visitor is told so and may
 * leave an address. A chat idle for its days is ended, and its visitor gone. */
static void test_widget_channels(void) {
    const char *was = getenv("TZ");
    char keep[64];
    snprintf(keep, sizeof keep, "%s", was ? was : "");
    setenv("TZ", "UTC0", 1);
    tzset();
    setenv("OPENCHIME_WIDGET", "on", 1);
    setenv("OPENCHIME_WIDGET_ORIGINS", WG_SITE, 1);
    setenv("OPENCHIME_WIDGET_LANDING", "channel:support-{date}-{visitor}", 1);
    setenv("OPENCHIME_WIDGET_ANSWERERS", "nobody-here, @Bob, carol", 1);
    setenv("OPENCHIME_WIDGET_IDLE_DAYS", "30", 1);
    daemon_t own;
    CHECK(own_begin(&own, "itest_widget_ch.db") == 0);
    if (own.dbw) {
        CHECK(ocd_dbwriter_register_local(own.dbw, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB) != 0);
        CHECK(ocd_dbwriter_register_local(own.dbw, "bob", "pw-bob", OCW_ROLE_MEMBER, PW_KIB) != 0);
        CHECK(ocd_dbwriter_register_local(own.dbw, "carol", "pw-carol", OCW_ROLE_MEMBER, PW_KIB) != 0);
        client a, b, ws;
        uint64_t ua = 0, ub = 0;
        CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
        static char resp[65536];
        char tok[65], q[500];
        uint64_t vis = 0;
        ocw_header hdr; ocw_rbuf p;
        uint8_t buf[512]; ocw_wbuf w;

        pass_ms(61000);                                     /* the last test's minute limits, past */
        /* Alice is here, but it is not she who answers. */
        CHECK(wg_session("10.7.0.1", tok, &vis) == 0);
        CHECK(wg_ws(&ws, tok, resp, sizeof resp) == 0 && strstr(resp, ",\"away\":{\"opens\":0,\"email\":true}}\n"));
        client_close(&ws);
        CHECK(seam_open(&b) == 0 && do_handshake(&b) == 0 && do_auth(&b, "bob", "pw-bob", &ub) == 0);
        CHECK(wg_ws(&ws, tok, resp, sizeof resp) == 0 && !strstr(resp, "away"));
        CHECK(main_db_int("SELECT COUNT(*) FROM channels WHERE name LIKE 'support-%';") == 0);   /* nothing said, no channel */

        /* The first message: the channel, told to bob as it is made, then the opening, naming him, then the message. */
        CHECK(wg_write(&ws, "{\"type\":\"message\",\"text\":\"Where is my order?\"}") == 0);
        CHECK(wg_heard(&ws, resp, sizeof resp) > 0 && strstr(resp, "\"from\":\"you\",\"text\":\"Where is my order?\",") && !strstr(resp, "Chat with a visitor"));
        static ocw_channel_info info;
        CHECK(read_type(&b, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0 && ocw_decode_channel_info(&p, &info) == OCW_OK);
        const uint64_t ch = info.channel_id;
        CHECK(!info.is_public && info.joined && info.name.len == 8 + 8 + 1 + 8 && !memcmp(info.name.ptr, "support-", 8));
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM channels c JOIN users u ON u.id=%llu WHERE c.id=%llu AND c.name='support-' || "
                              "strftime('%%Y%%m%%d', c.created_at_ms/1000, 'unixepoch') || '-' || substr(u.subject, 9, 8) AND c.topic='Chat with a visitor from " WG_SITE "';",
                 (unsigned long long)vis, (unsigned long long)ch);
        CHECK(main_db_int(q) == 1);
        ocw_broadcast bc;
        char opening[200];
        snprintf(opening, sizeof opening, "Chat with a visitor (from " WG_SITE ") <@U%llu> <@U", (unsigned long long)ub);
        CHECK(read_type(&b, OCW_MSG_BROADCAST, &hdr, &p) == 0 && ocw_decode_broadcast(&p, &bc) == OCW_OK && bc.channel_id == ch &&
              bc.author_id == vis && bc.body.len > strlen(opening) && !memcmp(bc.body.ptr, opening, strlen(opening)));
        CHECK(read_type(&b, OCW_MSG_BROADCAST, &hdr, &p) == 0 && ocw_decode_broadcast(&p, &bc) == OCW_OK && bc.channel_id == ch &&
              bc.body.len == 18 && !memcmp(bc.body.ptr, "Where is my order?", 18));
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM mentions WHERE channel_id=%llu AND user_id=%llu;", (unsigned long long)ch, (unsigned long long)ub);
        CHECK(main_db_int(q) == 1);
        /* In it: bob and carol, who manage it, and the workspace that made it; not alice, and not the visitor. */
        snprintf(q, sizeof q, "SELECT group_concat(name) = 'Workspace,bob,carol' FROM (SELECT u.display_name AS name FROM channel_members m "
                              "JOIN users u ON u.id=m.user_id WHERE m.channel_id=%llu ORDER BY name);", (unsigned long long)ch);
        CHECK(main_db_int(q) == 1);

        /* Bob's answer, in the channel, is the visitor's; what he says in a thread there is not, unless it is also in the channel. */
        CHECK(wg_post(&b, ch, 0, 0x21, "It ships today.") == 0);
        CHECK(wg_heard(&ws, resp, sizeof resp) > 0 && strstr(resp, "\"from\":\"bob\",\"text\":\"It ships today.\",") && !strstr(resp, "Where is"));
        CHECK(wg_post(&b, ch, bc.message_id, 0x22, "Check with the depot first") == 0);
        CHECK(wg_heard(&ws, resp, sizeof resp) == 0);
        CHECK(wg_write(&ws, "{\"type\":\"message\",\"text\":\"Thanks\"}") == 0);
        CHECK(wg_heard(&ws, resp, sizeof resp) > 0 && strstr(resp, "\"text\":\"Thanks\"") && !strstr(resp, "depot"));
        CHECK(wg_call("10.7.0.2", "GET", "/widget/v1/poll?after=0", WG_SITE, tok, NULL, resp, sizeof resp) == 200);
        CHECK(strstr(resp, "Where is my order?") && strstr(resp, "It ships today.") && strstr(resp, "Thanks") && !strstr(resp, "depot") && !strstr(resp, "Chat with a visitor"));
        /* A poll is answered by it too. */
        {
            client hp;
            char preq[400];
            snprintf(q, sizeof q, "SELECT MAX(id) FROM messages WHERE channel_id=%llu;", (unsigned long long)ch);
            int pn = snprintf(preq, sizeof preq, "GET /widget/v1/poll?after=%d HTTP/1.1\r\nHost: chat.test\r\nOrigin: " WG_SITE
                              "\r\nAuthorization: Bearer %s\r\n\r\n", main_db_int(q), tok);
            CHECK(http_seam_open(&hp) == 0 && send_frame(&hp, (const uint8_t *)preq, (size_t)pn) == 0 && http_read_response(&hp, resp, sizeof resp) == 0);
            CHECK(wg_post(&b, ch, 0, 0x23, "You are welcome") == 0);
            CHECK(http_read_response(&hp, resp, sizeof resp) > 0 && strstr(resp, "You are welcome"));
        }
        /* The writer holds a visitor to its own channel, and out of the threads in it. */
        {
            const struct { int type; uint64_t channel, parent; } forged[2] = { { OCD_JOB_SEND_REPLY, ch, bc.message_id }, { OCD_JOB_SEND, 1, 0 } };
            for (int k = 0; k < 2; k++) {
                ocd_job *j = ocd_job_new(forged[k].type, 0);
                CHECK(j && ocd_job_set_body(j, (const uint8_t *)"sneaky", 6) == 0);
                if (!j) continue;
                j->user_id = vis; j->widget = vis; j->channel_id = forged[k].channel; j->parent_id = forged[k].parent;
                memset(j->idem, 0x50 + k, sizeof j->idem);
                ocd_dbwriter_submit(own.dbw, j);
            }
            ocd_netloop_seam_pump(g_d->t);
            CHECK(main_db_int("SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='sneaky';") == 0);
        }

        /* Bob archives it, the chat done: the next message is refused once, then begins another, of the same name and a number. */
        CHECK(wg_heard(&ws, resp, sizeof resp) > 0);                       /* what went before */
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_update_channel uc = { ch, OCW_CHUP_ARCHIVE, ocw_slice_str("") };
        CHECK(ocw_encode_update_channel(&w, OCW_PROTOCOL_VERSION, &uc) == OCW_OK && send_frame(&b, buf, w.len) == 0);
        seam_work(g_d);
        CHECK(wg_write(&ws, "{\"type\":\"message\",\"text\":\"One more thing\"}") == 0);
        CHECK(wg_heard(&ws, resp, sizeof resp) > 0 && strstr(resp, "\"error\":\"not sent\""));
        CHECK(wg_write(&ws, "{\"type\":\"message\",\"text\":\"One more thing\"}") == 0);
        CHECK(wg_heard(&ws, resp, sizeof resp) > 0 && strstr(resp, "\"from\":\"you\",\"text\":\"One more thing\","));
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM widget_sessions s JOIN channels n ON n.id=s.channel_id JOIN channels o ON o.id=%llu "
                              "WHERE s.user_id=%llu AND n.id<>o.id AND n.name=o.name || '-2' AND o.archived_at_ms IS NOT NULL AND n.archived_at_ms IS NULL;",
                 (unsigned long long)ch, (unsigned long long)vis);
        CHECK(main_db_int(q) == 1);

        /* An address: refused before there is a chat, and when it is none; then kept, and said where the team reads it. */
        char tok2[65];
        uint64_t vis2 = 0;
        CHECK(wg_session("10.7.0.3", tok2, &vis2) == 0);
        CHECK(wg_call("10.7.0.3", "POST", "/widget/v1/send", WG_SITE, tok2, "{\"type\":\"email\",\"email\":\"dana@example.com\"}", resp, sizeof resp) == 400);
        CHECK(wg_call("10.7.0.3", "POST", "/widget/v1/send", WG_SITE, tok, "{\"type\":\"email\",\"email\":\"dana\"}", resp, sizeof resp) == 400);
        CHECK(wg_call("10.7.0.3", "POST", "/widget/v1/send", WG_SITE, tok, "{\"type\":\"email\",\"email\":\"dana@example.com\"}", resp, sizeof resp) == 202);
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM widget_sessions s JOIN messages m ON m.channel_id=s.channel_id AND m.author_id=s.user_id "
                              "WHERE s.user_id=%llu AND s.email='dana@example.com' AND CAST(m.body AS TEXT)='My email address is dana@example.com';", (unsigned long long)vis);
        CHECK(main_db_int(q) == 1);
        CHECK(wg_write(&ws, "{\"type\":\"email\",\"email\":\"dana@example.org\"}") == 0 && wg_heard(&ws, resp, sizeof resp) > 0 &&
              strstr(resp, "My email address is dana@example.org"));
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM widget_sessions WHERE user_id=%llu AND email='dana@example.org';", (unsigned long long)vis);
        CHECK(main_db_int(q) == 1);

        /* Nobody who answers is here: told so, and not asked again for what was given. */
        client_close(&b);
        ocd_netloop_seam_pump(g_d->t);
        char body[100];
        snprintf(body, sizeof body, "{\"token\":\"%s\"}", tok);
        CHECK(wg_call("10.7.0.4", "POST", "/widget/v1/session", WG_SITE, NULL, body, resp, sizeof resp) == 200 && strstr(resp, "\"away\":{\"opens\":0,\"email\":false}"));

        /* Thirty days with nothing said: the channel archived, the visitor gone and told, the one who wrote nothing with it, each audited. */
        pass_ms(29ull * 86400000);
        seam_work(g_d);
        CHECK(main_db_int("SELECT COUNT(*) FROM widget_sessions;") == 2);
        pass_ms(2ull * 86400000);
        seam_work(g_d);
        CHECK(wg_heard(&ws, resp, sizeof resp) > 0 && strstr(resp, "{\"type\":\"error\",\"error\":\"unknown session\"}\n"));
        CHECK(!ocd_netloop_seam_is_open(g_d->t, ws.id));
        CHECK(wg_call("10.7.0.5", "POST", "/widget/v1/session", WG_SITE, NULL, body, resp, sizeof resp) == 401);
        CHECK(main_db_int("SELECT COUNT(*) FROM widget_sessions;") == 0);
        CHECK(main_db_int("SELECT COUNT(*) FROM channels WHERE name LIKE 'support-%' AND archived_at_ms IS NULL;") == 0);
        CHECK(main_db_int("SELECT COUNT(*) FROM audit_log WHERE action='widget.archive' AND detail='idle for 30 days';") == 2);
        client_close(&a);
    }
    own_end(&own);

    /* The hours, on the clock's own day: closed now, and open a minute on. */
    setenv("OPENCHIME_WIDGET_ANSWERERS", "alice", 1);
    const time_t now = (time_t)(ocs_clock_wall_ms() / 1000);
    struct tm lt;
    gmtime_r(&now, &lt);
    static const char D[7][4] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    const int tomorrow = (lt.tm_wday + 1) % 7;
    char hours[40], opens[60];
    snprintf(hours, sizeof hours, "%s 09:00-17:00", D[tomorrow]);
    const unsigned long long nine = ((unsigned long long)now / 86400 + 1) * 86400 + 9 * 3600;
    snprintf(opens, sizeof opens, "\"away\":{\"opens\":%llu,\"email\":true}", nine * 1000);
    setenv("OPENCHIME_WIDGET_HOURS", hours, 1);
    CHECK(own_begin(&own, "itest_widget_hr.db") == 0);
    if (own.dbw) {
        CHECK(ocd_dbwriter_register_local(own.dbw, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB) != 0);
        client a;
        uint64_t ua = 0;
        static char resp[8192];
        CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
        CHECK(wg_call("10.8.0.1", "POST", "/widget/v1/session", WG_SITE, NULL, "{}", resp, sizeof resp) == 201 && strstr(resp, opens));
        pass_ms((nine - (unsigned long long)now) * 1000);
        CHECK(wg_call("10.8.0.2", "POST", "/widget/v1/session", WG_SITE, NULL, "{}", resp, sizeof resp) == 201 && !strstr(resp, "away"));
        client_close(&a);
    }
    own_end(&own);

    /* With a channel for each chat and nobody to answer, there is nowhere for one. */
    unsetenv("OPENCHIME_WIDGET_HOURS");
    setenv("OPENCHIME_WIDGET_ANSWERERS", "nobody-here", 1);
    CHECK(own_begin(&own, "itest_widget_no.db") == 0);
    if (own.dbw) {
        char tok[65];
        uint64_t vis = 0;
        static char resp[8192];
        CHECK(wg_session("10.8.1.1", tok, &vis) == 0);
        CHECK(wg_call("10.8.1.1", "POST", "/widget/v1/send", WG_SITE, tok, "{\"type\":\"message\",\"text\":\"hi\"}", resp, sizeof resp) == 503);
    }
    own_end(&own);
    char cfgerr[256];
    setenv("OPENCHIME_WIDGET_LANDING", "channel:support", 1);
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) != 0 && strstr(cfgerr, "OPENCHIME_WIDGET_LANDING"));
    setenv("OPENCHIME_WIDGET_LANDING", "thread", 1);
    setenv("OPENCHIME_WIDGET_HOURS", "weekdays", 1);
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) != 0 && strstr(cfgerr, "OPENCHIME_WIDGET_HOURS"));
    static const char *const V[] = { "OPENCHIME_WIDGET", "OPENCHIME_WIDGET_ORIGINS", "OPENCHIME_WIDGET_LANDING", "OPENCHIME_WIDGET_ANSWERERS",
                                     "OPENCHIME_WIDGET_HOURS", "OPENCHIME_WIDGET_IDLE_DAYS" };
    for (size_t i = 0; i < sizeof V / sizeof V[0]; i++) unsetenv(V[i]);
    if (was) setenv("TZ", keep, 1); else unsetenv("TZ");
    tzset();
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
}

/* The operator's verification webhook, standing in for the network: answers
 * each request as `mode` says (1 yes, 0 no, -1 nobody there), and keeps it. */
static struct { int mode[8], seen, timeout[8]; char head[8][1024], body[8][1024]; } g_vs;
static int vouch_sender(void *ctx, const char *url, const char *headers, const char *body, size_t len,
                        int timeout_ms, ocd_owh_reply *out) {
    (void)ctx; (void)url;
    memset(out, 0, sizeof *out);
    int i = g_vs.seen++;
    if (i >= 8) return -1;
    snprintf(g_vs.head[i], sizeof g_vs.head[i], "%s", headers);
    snprintf(g_vs.body[i], sizeof g_vs.body[i], "%.*s", (int)len, body);
    g_vs.timeout[i] = timeout_ms;
    if (g_vs.mode[i] < 0) return -1;
    out->status = 200;
    out->body = strdup(g_vs.mode[i] ? "{\"verified\":true}" : "{\"verified\":false}");
    out->body_len = out->body ? strlen(out->body) : 0;
    return 0;
}
/* Whether request `i` to it is signed with `secret` over what it carried. */
static int vouch_signed(int i, const char *secret) {
    const char *ts = strstr(g_vs.head[i], "X-Slack-Request-Timestamp: "), *sig = strstr(g_vs.head[i], "X-Slack-Signature: ");
    if (!ts || !sig) return 0;
    char base[1200], want[3 + 64 + 1] = "v0=";
    int n = snprintf(base, sizeof base, "v0:%llu:%s", strtoull(ts + 27, NULL, 10), g_vs.body[i]);
    unsigned char mac[32];
    if (n < 0 || mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), (const unsigned char *)secret, strlen(secret),
                                 (const unsigned char *)base, (size_t)n, mac) != 0) return 0;
    for (int k = 0; k < 32; k++) snprintf(want + 3 + 2 * k, 3, "%02x", mac[k]);
    return !strncmp(sig + 19, want, 67);
}
/* The visitor a session answer names, and its token when it carries one. */
static uint64_t wg_named(const char *resp, char tok[65]) {
    const char *t = strstr(resp, "\"token\":\""), *v = strstr(resp, "\"visitor\":");
    if (tok) tok[0] = '\0';
    if (t && tok) snprintf(tok, 65, "%.64s", t + 9);
    return v ? strtoull(v + 10, NULL, 10) : 0;
}

/* Who a visitor is: the site's token says so, and the same subject is the same
 * visitor in any browser; a bad token is refused, never taken as nobody. A
 * name a visitor gives is shown marked unverified until the operator's webhook,
 * asked once, vouches for it. A visitor the site named outlives an idle chat. */
static void test_widget_identity(void) {
    wt_signer key, other;
    CHECK(wt_start(&key) == 0 && wt_start(&other) == 0);
    const char *ISS = "https://shop.test/auth", *AUD = "shop-chat", *SECRET = "a-verify-secret-of-some-length";
    char jwks[700];
    snprintf(jwks, sizeof jwks, "%s", tpath("widget_jwks.json"));
    FILE *f = fopen(jwks, "w");
    if (f) { fputs(key.jwks, f); fclose(f); }
    setenv("OPENCHIME_WIDGET", "on", 1);
    setenv("OPENCHIME_WIDGET_ORIGINS", WG_SITE, 1);
    setenv("OPENCHIME_WIDGET_LANDING", "channel:chat-{visitor}", 1);
    setenv("OPENCHIME_WIDGET_ANSWERERS", "bob", 1);
    setenv("OPENCHIME_WIDGET_JWT_ISSUER", ISS, 1);
    setenv("OPENCHIME_WIDGET_JWT_AUDIENCE", AUD, 1);
    setenv("OPENCHIME_WIDGET_JWKS", jwks, 1);
    setenv("OPENCHIME_WIDGET_VERIFY_URL", "https://verify.test/visitors", 1);
    setenv("OPENCHIME_WIDGET_VERIFY_SECRET", SECRET, 1);
    memset(&g_vs, 0, sizeof g_vs);
    g_vs.mode[0] = 1; g_vs.mode[1] = 0; g_vs.mode[2] = -1;
    daemon_t own;
    CHECK(own_begin(&own, "itest_widget_id.db") == 0);
    ocd_webhooks_out *o = ocd_webhooks_out_new((const uint8_t *)"0123456789abcdef0123456789abcdef", vouch_sender, NULL, NULL);
    CHECK(o != NULL);
    ocd_netloop_set_webhooks_out(o);
    if (own.dbw && o) {
        pass_ms(61000);                                       /* the last test's minute limits, past */
        CHECK(ocd_dbwriter_register_local(own.dbw, "bob", "pw-bob", OCW_ROLE_OWNER, PW_KIB) != 0);
        client b;
        uint64_t ub = 0;
        CHECK(seam_open(&b) == 0 && do_handshake(&b) == 0 && do_auth(&b, "bob", "pw-bob", &ub) == 0);
        static char resp[8192];
        char body[3000], tok[2000], t1[65], t2[65], q[400];
        const unsigned long long now = ocs_clock_wall_ms() / 1000;

        /* The site's token: a visitor known by its subject, its name and its address. */
        wt_token(&key, ISS, AUD, "cust-42", "Dana Lee", "dana@shop.test", now - 5, 300, tok, sizeof tok);
        snprintf(body, sizeof body, "{\"id_token\":\"%s\"}", tok);
        CHECK(wg_call("10.9.0.1", "POST", "/widget/v1/session", WG_SITE, NULL, body, resp, sizeof resp) == 201);
        const uint64_t dana = wg_named(resp, t1);
        CHECK(dana && strlen(t1) == 64);
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM users u JOIN widget_sessions s ON s.user_id=u.id WHERE u.id=%llu AND u.kind='visitor' "
                              "AND u.display_name='Dana Lee' AND s.email='dana@shop.test' AND s.known=3;", (unsigned long long)dana);
        CHECK(main_db_int(q) == 1);
        /* Another browser, the same subject: the same visitor, with a token of its own, and the name as the site now says it. */
        wt_token(&key, ISS, AUD, "cust-42", "Dana L. Lee", "", now, 300, tok, sizeof tok);
        snprintf(body, sizeof body, "{\"id_token\":\"%s\",\"token\":\"%s\"}", tok, t1);
        CHECK(wg_call("10.9.0.2", "POST", "/widget/v1/session", WG_SITE, NULL, body, resp, sizeof resp) == 201);
        CHECK(wg_named(resp, t2) == dana && strlen(t2) == 64 && strcmp(t1, t2));
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM users u JOIN widget_sessions s ON s.user_id=u.id WHERE u.id=%llu "
                              "AND u.display_name='Dana L. Lee' AND s.email='dana@shop.test';", (unsigned long long)dana);
        CHECK(main_db_int(q) == 1);
        CHECK(main_db_int("SELECT COUNT(*) FROM users WHERE kind='visitor';") == 1);
        /* What it says reaches the team under that name. */
        CHECK(wg_call("10.9.0.2", "POST", "/widget/v1/send", WG_SITE, t2, "{\"type\":\"message\",\"text\":\"Where is order 7?\"}", resp, sizeof resp) == 202);
        ocw_header hdr; ocw_rbuf p;
        ocw_broadcast bc;
        int heard = 0;
        for (int k = 0; k < 4 && !heard; k++)
            if (read_type(&b, OCW_MSG_BROADCAST, &hdr, &p) == 0 && ocw_decode_broadcast(&p, &bc) == OCW_OK && bc.body.len == 17 &&
                !memcmp(bc.body.ptr, "Where is order 7?", 17))
                heard = bc.author_id == dana && bc.author_name.len == 11 && !memcmp(bc.author_name.ptr, "Dana L. Lee", 11);
        CHECK(heard);

        /* Refused, each, and nobody made: expired, from another issuer, for another audience, signed by another key, not a token. */
        static char bad[5][2000];
        wt_token(&key, ISS, AUD, "cust-43", "Eve", "", now - 1000, 300, bad[0], sizeof bad[0]);
        wt_token(&key, "https://elsewhere.test", AUD, "cust-43", "Eve", "", now, 300, bad[1], sizeof bad[1]);
        wt_token(&key, ISS, "another-app", "cust-43", "Eve", "", now, 300, bad[2], sizeof bad[2]);
        wt_token(&other, ISS, AUD, "cust-43", "Eve", "", now, 300, bad[3], sizeof bad[3]);
        snprintf(bad[4], sizeof bad[4], "not.a.token");
        for (int k = 0; k < 5; k++) {
            CHECK(snprintf(body, sizeof body, "{\"id_token\":\"%s\"}", bad[k]) < (int)sizeof body);
            CHECK(wg_call("10.9.0.3", "POST", "/widget/v1/session", WG_SITE, NULL, body, resp, sizeof resp) == 401 &&
                  strstr(resp, "the id_token is not valid") && !strstr(resp, "\"token\""));
        }
        CHECK(wg_call("10.9.0.3", "POST", "/widget/v1/session", WG_SITE, NULL, "{\"id_token\":\"\"}", resp, sizeof resp) == 400);
        CHECK(main_db_int("SELECT COUNT(*) FROM users WHERE kind='visitor';") == 1);

        /* A name given: shown marked, and the webhook asked once, signed, with five seconds to answer. Its yes takes the mark away. */
        CHECK(wg_call("10.9.0.4", "POST", "/widget/v1/session", WG_SITE, NULL, "{\"name\":\"Sam Doe\",\"email\":\"sam@mail.test\"}", resp, sizeof resp) == 201);
        const uint64_t sam = wg_named(resp, t1);
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM users u JOIN widget_sessions s ON s.user_id=u.id WHERE u.id=%llu "
                              "AND u.display_name='Sam Doe (unverified)' AND s.name='Sam Doe' AND s.email='sam@mail.test' AND s.known=1;", (unsigned long long)sam);
        CHECK(sam && main_db_int(q) == 1);
        CHECK(ocd_webhooks_out_step(o, ocs_clock_wall_ms()) == 1 && g_vs.seen == 1 && g_vs.timeout[0] == 5000 && vouch_signed(0, SECRET));
        char want[300];
        snprintf(want, sizeof want, "{\"type\":\"widget_visitor\",\"visitor\":\"U%llu\",\"name\":\"Sam Doe\",\"email\":\"sam@mail.test\",\"origin\":\"" WG_SITE "\"}",
                 (unsigned long long)sam);
        CHECK(!strcmp(g_vs.body[0], want));
        tick();
        seam_work(g_d);
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM users u JOIN widget_sessions s ON s.user_id=u.id WHERE u.id=%llu AND u.display_name='Sam Doe' AND s.known=2;",
                 (unsigned long long)sam);
        CHECK(main_db_int(q) == 1);
        /* Given again: not taken, and nobody asked. */
        snprintf(body, sizeof body, "{\"token\":\"%s\",\"name\":\"Someone Else\"}", t1);
        CHECK(wg_call("10.9.0.4", "POST", "/widget/v1/session", WG_SITE, NULL, body, resp, sizeof resp) == 200 && wg_named(resp, NULL) == sam);
        CHECK(main_db_int(q) == 1 && ocd_webhooks_out_step(o, ocs_clock_wall_ms()) == 0);
        /* Its no, and nobody there: the mark stays, and is what the team sees. */
        CHECK(wg_call("10.9.0.5", "POST", "/widget/v1/session", WG_SITE, NULL, "{\"name\":\"Kim\"}", resp, sizeof resp) == 201);
        const uint64_t kim = wg_named(resp, t1);
        CHECK(wg_call("10.9.0.6", "POST", "/widget/v1/session", WG_SITE, NULL, "{\"name\":\"Lee\"}", resp, sizeof resp) == 201);
        const uint64_t lee = wg_named(resp, NULL);
        CHECK(ocd_webhooks_out_step(o, ocs_clock_wall_ms()) == 2 && g_vs.seen == 3);
        tick();
        seam_work(g_d);
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM users u JOIN widget_sessions s ON s.user_id=u.id WHERE u.id IN (%llu, %llu) "
                              "AND u.display_name=s.name || ' (unverified)' AND s.known=1;", (unsigned long long)kim, (unsigned long long)lee);
        CHECK(main_db_int(q) == 2);
        CHECK(wg_call("10.9.0.5", "POST", "/widget/v1/send", WG_SITE, t1, "{\"type\":\"message\",\"text\":\"Hello there\"}", resp, sizeof resp) == 202);
        heard = 0;
        for (int k = 0; k < 4 && !heard; k++)
            if (read_type(&b, OCW_MSG_BROADCAST, &hdr, &p) == 0 && ocw_decode_broadcast(&p, &bc) == OCW_OK && bc.body.len == 11 &&
                !memcmp(bc.body.ptr, "Hello there", 11))
                heard = bc.author_id == kim && bc.author_name.len == 16 && !memcmp(bc.author_name.ptr, "Kim (unverified)", 16);
        CHECK(heard);
        /* What is no name or no address is refused. */
        CHECK(wg_call("10.9.0.7", "POST", "/widget/v1/session", WG_SITE, NULL, "{\"name\":\"  \"}", resp, sizeof resp) == 400);
        CHECK(wg_call("10.9.0.7", "POST", "/widget/v1/session", WG_SITE, NULL, "{\"name\":\"Pat\",\"email\":\"pat\"}", resp, sizeof resp) == 400);

        /* Thirty days on: the site's visitor stays, its chat ended, and writes another; the others are gone. */
        pass_ms(31ull * 86400000);
        seam_work(g_d);
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM users u JOIN widget_sessions s ON s.user_id=u.id WHERE u.id=%llu AND u.disabled=0 "
                              "AND s.thread_root=0 AND s.channel_id=0;", (unsigned long long)dana);
        CHECK(main_db_int(q) == 1);
        CHECK(main_db_int("SELECT COUNT(*) FROM widget_sessions;") == 1);
        CHECK(main_db_int("SELECT COUNT(*) FROM channels WHERE name LIKE 'chat-%' AND archived_at_ms IS NULL;") == 0);
        CHECK(wg_call("10.9.0.8", "POST", "/widget/v1/send", WG_SITE, t2, "{\"type\":\"message\",\"text\":\"Back again\"}", resp, sizeof resp) == 202);
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM widget_sessions s JOIN channels c ON c.id=s.channel_id WHERE s.user_id=%llu "
                              "AND c.archived_at_ms IS NULL AND c.name LIKE 'chat-%%-2';", (unsigned long long)dana);
        CHECK(main_db_int(q) == 1);
        /* Removed by the team, the site's word does not bring it back. */
        snprintf(q, sizeof q, "UPDATE users SET disabled=1 WHERE id=%llu;", (unsigned long long)dana);
        main_db_exec(q);
        wt_token(&key, ISS, AUD, "cust-42", "Dana Lee", "", ocs_clock_wall_ms() / 1000, 300, tok, sizeof tok);
        snprintf(body, sizeof body, "{\"id_token\":\"%s\"}", tok);
        CHECK(wg_call("10.9.0.9", "POST", "/widget/v1/session", WG_SITE, NULL, body, resp, sizeof resp) == 403);
        client_close(&b);
    }
    ocd_netloop_set_webhooks_out(NULL);
    ocd_webhooks_out_stop(o);
    own_end(&own);

    /* What is wrong with the settings stops the daemon. */
    char cfgerr[256];
    unsetenv("OPENCHIME_WIDGET_JWT_AUDIENCE");
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) != 0 && strstr(cfgerr, "OPENCHIME_WIDGET_JWT_AUDIENCE"));
    setenv("OPENCHIME_WIDGET_JWT_AUDIENCE", AUD, 1);
    setenv("OPENCHIME_WIDGET_JWKS", tpath("no-such-keys.json"), 1);
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) != 0 && strstr(cfgerr, "OPENCHIME_WIDGET_JWKS"));
    setenv("OPENCHIME_WIDGET_JWKS", jwks, 1);
    setenv("OPENCHIME_WIDGET_VERIFY_SECRET", "short", 1);
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) != 0 && strstr(cfgerr, "OPENCHIME_WIDGET_VERIFY_SECRET"));
    setenv("OPENCHIME_WIDGET_VERIFY_SECRET", SECRET, 1);
    setenv("OPENCHIME_WIDGET_VERIFY_URL", "http://verify.test/visitors", 1);
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) != 0 && strstr(cfgerr, "OPENCHIME_WIDGET_VERIFY_URL"));
    static const char *const V[] = { "OPENCHIME_WIDGET", "OPENCHIME_WIDGET_ORIGINS", "OPENCHIME_WIDGET_LANDING", "OPENCHIME_WIDGET_ANSWERERS",
                                     "OPENCHIME_WIDGET_JWT_ISSUER", "OPENCHIME_WIDGET_JWT_AUDIENCE", "OPENCHIME_WIDGET_JWKS",
                                     "OPENCHIME_WIDGET_VERIFY_URL", "OPENCHIME_WIDGET_VERIFY_SECRET" };
    for (size_t i = 0; i < sizeof V / sizeof V[0]; i++) unsetenv(V[i]);
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    remove(jwks);
    wt_end(&key);
    wt_end(&other);
}

static void test_mcp_wire(void) {
    setenv("OPENCHIME_MCP", "on", 1);
    /* A refill of one a minute: within this test the budget is spent by count
     * alone, never earned back by how long it takes. */
    setenv("OPENCHIME_MCP_CALLS_PER_MINUTE", "1", 1);
    daemon_t own;
    CHECK(own_begin(&own, "itest_mcp.db") == 0);
    ocd_dbwriter *dbw2 = own.dbw;
    if (!dbw2) { unsetenv("OPENCHIME_MCP"); unsetenv("OPENCHIME_MCP_CALLS_PER_MINUTE"); return; }
    CHECK(ocd_dbwriter_register_local(dbw2, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB) != 0);
    char resp[65536];

    /* Discovery asks no token; a GET is not served; no token or a wrong one is
     * challenged. */
    CHECK(mcp_call("POST", NULL, "server/discover", NULL, "", resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"supportedVersions\":[\"" MCP_V "\"]") != NULL);
    CHECK(mcp_call("GET", NULL, NULL, NULL, NULL, resp, sizeof resp) == 405);
    CHECK(mcp_call("DELETE", NULL, NULL, NULL, NULL, resp, sizeof resp) == 405);
    /* The earlier era's handshake is refused with the revision this speaks. */
    CHECK(mcp_call("POST", NULL, "initialize", NULL, "", resp, sizeof resp) == 400);
    CHECK(strstr(resp, "UnsupportedProtocolVersionError") && strstr(resp, "\"" MCP_V "\""));
    {   /* A body over the route's limit is refused before it is read. */
        client h;
        CHECK(http_seam_open(&h) == 0);
        const char *big = "POST /mcp HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
                          "Content-Length: 10000000\r\nConnection: close\r\n\r\n";
        CHECK(send_frame(&h, (const uint8_t *)big, strlen(big)) == 0);
        http_read_response(&h, resp, sizeof resp);
        CHECK(strncmp(resp, "HTTP/1.1 413", 12) == 0);
        client_close(&h);
    }
    CHECK(mcp_call("POST", NULL, "tools/list", NULL, "", resp, sizeof resp) == 401);
    CHECK(strstr(resp, "WWW-Authenticate: Bearer") != NULL);   /* contract: the challenge RFC 6750 names */
    CHECK(mcp_call("POST", "ocpt_AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", "tools/list", NULL, "",
                   resp, sizeof resp) == 401);

    /* An agent with two tokens: one reads and posts, one only posts; in the
     * general channel; and a private channel it is not in. */
    client a;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    ocw_header hdr; ocw_rbuf p; uint8_t buf[512]; ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_agent ca = { ocw_slice_str("Robo"), ocw_slice_str("ci"), ocw_slice_str("chat:write channels:history groups:history") };
    CHECK(ocw_encode_create_agent(&w, OCW_PROTOCOL_VERSION, &ca) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_AGENT_TOKEN, &hdr, &p) == 0);
    ocw_agent_token at; CHECK(ocw_decode_agent_token(&p, &at) == OCW_OK);
    uint64_t agent = at.agent_id;
    char tok[96] = "", tok2[96] = "";
    if (at.token.len < sizeof tok) { memcpy(tok, at.token.ptr, at.token.len); tok[at.token.len] = '\0'; }
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_mint_agent_token mt = { agent, ocw_slice_str("poster"), ocw_slice_str("chat:write") };
    CHECK(ocw_encode_mint_agent_token(&w, OCW_PROTOCOL_VERSION, &mt) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_AGENT_TOKEN, &hdr, &p) == 0);
    ocw_agent_token at2; CHECK(ocw_decode_agent_token(&p, &at2) == OCW_OK);
    if (at2.token.len < sizeof tok2) { memcpy(tok2, at2.token.ptr, at2.token.len); tok2[at2.token.len] = '\0'; }
    char tok3[96] = "";
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_mint_agent_token mt3 = { agent, ocw_slice_str("burst"), ocw_slice_str("channels:history") };
    CHECK(ocw_encode_mint_agent_token(&w, OCW_PROTOCOL_VERSION, &mt3) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_AGENT_TOKEN, &hdr, &p) == 0);
    ocw_agent_token at3; CHECK(ocw_decode_agent_token(&p, &at3) == OCW_OK);
    if (at3.token.len < sizeof tok3) { memcpy(tok3, at3.token.ptr, at3.token.len); tok3[at3.token.len] = '\0'; }
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_channel_member_op inv = { OCD_DEFAULT_CHANNEL, agent };
    CHECK(ocw_encode_invite_to_channel(&w, OCW_PROTOCOL_VERSION, &inv) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_channel cch = { ocw_slice_str("mcp-secret"), 0, {0}, {0} };
    CHECK(ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &cch) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    static ocw_channel_info info;
    CHECK(ocw_decode_channel_info(&p, &info) == OCW_OK);
    uint64_t secret = info.channel_id;

    /* Three messages to page through and search. */
    uint64_t m1 = mcp_seed(&a, "alpha deploy started", 0x41);
    uint64_t m2 = mcp_seed(&a, "beta checks green", 0x42);
    uint64_t m3 = mcp_seed(&a, "gamma deploy finished", 0x43);
    CHECK(m1 && m2 && m3 && m1 < m2 && m2 < m3);

    /* tools/list: the three tools, the enum the agent's channels only. */
    CHECK(mcp_call("POST", tok, "tools/list", NULL, "", resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"read_history\"") && strstr(resp, "\"search\"") && strstr(resp, "\"post\""));
    CHECK(strstr(resp, "\"enum\":[\"#") != NULL && strstr(resp, "mcp-secret") == NULL);
    CHECK(strstr(resp, "\"cacheScope\":\"private\"") != NULL);

    /* read_history: the newest two, then the one before by the cursor. */
    char args[512], want[64];
    CHECK(mcp_call("POST", tok, "tools/call", "read_history",
                   "\"name\":\"read_history\",\"arguments\":{\"channel\":1,\"limit\":2}", resp, sizeof resp) == 200);
    snprintf(want, sizeof want, "\"older\":%llu", (unsigned long long)m2);
    CHECK(strstr(resp, "\"isError\":false") && strstr(resp, "gamma deploy finished") && strstr(resp, want) &&
          !strstr(resp, "alpha deploy started"));
    snprintf(args, sizeof args, "\"name\":\"read_history\",\"arguments\":{\"channel\":1,\"limit\":2,\"before\":%llu}",
             (unsigned long long)m2);
    CHECK(mcp_call("POST", tok, "tools/call", "read_history", args, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "alpha deploy started") && !strstr(resp, "beta checks green") && !strstr(resp, "\"older\""));

    /* search: both deploys, by their excerpts. */
    CHECK(mcp_call("POST", tok, "tools/call", "search",
                   "\"name\":\"search\",\"arguments\":{\"query\":\"deploy\"}", resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"excerpt\"") && strstr(resp, "alpha deploy started") && strstr(resp, "gamma deploy finished") &&
          !strstr(resp, "beta checks green"));

    /* post: alice receives it as a BROADCAST from the agent; the same key
     * again posts nothing new and answers the same id. */
    const char *pa = "\"name\":\"post\",\"arguments\":{\"channel\":1,\"text\":\"hello from robo\",\"key\":\"k-1\"}";
    CHECK(mcp_call("POST", tok2, "tools/call", "post", pa, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"isError\":false") != NULL);
    char first_id[64] = "";
    const char *idp = strstr(resp, "\\\"id\\\":");
    if (idp) snprintf(first_id, sizeof first_id, "%.20s", idp);
    CHECK(read_type(&a, OCW_MSG_BROADCAST, &hdr, &p) == 0);
    ocw_broadcast bc; CHECK(ocw_decode_broadcast(&p, &bc) == OCW_OK);
    CHECK(bc.author_id == agent && bc.channel_id == OCD_DEFAULT_CHANNEL && bc.body.len == 15);
    CHECK(mcp_call("POST", tok2, "tools/call", "post", pa, resp, sizeof resp) == 200);
    CHECK(first_id[0] && strstr(resp, first_id) != NULL);
    sqlite3 *db = NULL;
    CHECK(sqlite3_open_v2(tpath("itest_mcp.db"), &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
    char q[256];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE author_id=%llu;", (unsigned long long)agent);
    CHECK(mcp_scalar(db, q) == 1);

    /* A reply in a thread: the thread's first message counts it, and `thread`
     * reads the replies alone. */
    snprintf(args, sizeof args, "\"name\":\"post\",\"arguments\":{\"channel\":1,\"thread\":%llu,\"text\":\"on it\"}",
             (unsigned long long)m1);
    CHECK(mcp_call("POST", tok2, "tools/call", "post", args, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"isError\":false") != NULL);
    CHECK(mcp_call("POST", tok, "tools/call", "read_history",
                   "\"name\":\"read_history\",\"arguments\":{\"channel\":1}", resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"replies\":1") != NULL && strstr(resp, "on it") == NULL);
    snprintf(args, sizeof args, "\"name\":\"read_history\",\"arguments\":{\"channel\":1,\"thread\":%llu}",
             (unsigned long long)m1);
    CHECK(mcp_call("POST", tok, "tools/call", "read_history", args, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "on it") != NULL && strstr(resp, "gamma deploy finished") == NULL);

    /* Refused as tool errors: a channel it is not in, said as if it did not
     * exist; and a token without the scope to read. */
    snprintf(args, sizeof args, "\"name\":\"read_history\",\"arguments\":{\"channel\":%llu}", (unsigned long long)secret);
    CHECK(mcp_call("POST", tok, "tools/call", "read_history", args, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"isError\":true") && strstr(resp, "no such conversation"));   /* contract: the same words whether it exists or not */
    CHECK(mcp_call("POST", tok, "tools/call", "read_history",
                   "\"name\":\"read_history\",\"arguments\":{\"channel\":\"#nope\"}", resp, sizeof resp) == 200);
    CHECK(strstr(resp, "no such conversation") != NULL);   /* contract: the same words whether it exists or not */
    CHECK(mcp_call("POST", tok2, "tools/call", "read_history",
                   "\"name\":\"read_history\",\"arguments\":{\"channel\":1}", resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"isError\":true") && strstr(resp, "channels:history"));

    /* One audit row a tool call: four reads, a search, three posts, three
     * refusals; none of it text, a query or a token. */
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE family=5;") == 11);
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE family=5 AND (detail LIKE '%deploy%' OR detail LIKE '%hello%'"
                         " OR detail LIKE '%ocpt_%');") == 0);
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE family=5 AND action='mcp.post' AND detail LIKE 'token=poster %';") == 3);
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE family=3 AND action='mcp.auth_failed';") == 1);

    /* The budget, by count: a burst of 20 holds six searches of three; the
     * seventh is 429 with Retry-After before anything is read, and is still a
     * row, refused, holding no query. */
    const char *sq = "\"name\":\"search\",\"arguments\":{\"query\":\"zebra\"}";
    for (int i = 0; i < 6; i++)
        CHECK(mcp_call("POST", tok3, "tools/call", "search", sq, resp, sizeof resp) == 200);
    CHECK(mcp_call("POST", tok3, "tools/call", "search", sq, resp, sizeof resp) == 429);
    CHECK(strstr(resp, "Retry-After: ") != NULL);   /* contract: the header RFC 9110 names */
    CHECK((mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE family=5 AND action='mcp.search'"
                                    " AND outcome=0 AND detail='token=burst over the limit';") == 1));
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE family=5 AND action='mcp.search' AND outcome=1"
                         " AND detail LIKE 'token=burst %';") == 6);
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE family=5 AND detail LIKE '%zebra%';") == 0);

    /* Refused tokens count against the source (REQ-191): after twenty, the
     * next request is refused as rate-limited, a valid token or not, without a
     * lookup or a row of its own. */
    for (int i = 0; i < 20; i++)
        CHECK(mcp_call("POST", "ocpt_AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", "tools/list", NULL, "",
                       resp, sizeof resp) == 401);
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE family=3 AND action='mcp.auth_failed';") == 21);
    CHECK(mcp_call("POST", tok, "tools/list", NULL, "", resp, sizeof resp) == 429);
    CHECK(mcp_call("POST", "ocpt_AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", "tools/list", NULL, "",
                   resp, sizeof resp) == 429);
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE family=3 AND action='mcp.auth_failed';") == 21);
    sqlite3_close(db);

    client_close(&a);
    unsetenv("OPENCHIME_MCP");
    unsetenv("OPENCHIME_MCP_CALLS_PER_MINUTE");
    db_unlink("itest_mcp.db");
    own_end(&own);
}

/* The HTTP API over the wire (docs/details/API.md): off, /api/ is not there;
 * on, every method needs an agent's token -- a missing, unknown, revoked or
 * person's token is `invalid_auth` alike -- and its scope; a method's budget
 * is answered in every response's headers and, spent, as 429 with
 * Retry-After; each call is one audit row naming the method and the token,
 * never the token itself or what was sent. */

/* One request to /api/<path>: the status, the whole answer in `out`. */
static int api_call(const char *verb, const char *path, const char *token, const char *ctype, const char *body,
                    const char *headers, char *out, size_t cap) {
    client h;
    if (http_seam_open(&h) != 0) return -1;
    char req[16384], auth[160] = "", ct[96] = "";
    if (token) snprintf(auth, sizeof auth, "Authorization: Bearer %s\r\n", token);
    if (ctype) snprintf(ct, sizeof ct, "Content-Type: %s\r\n", ctype);
    int rn = snprintf(req, sizeof req, "%s /api/%s HTTP/1.1\r\nHost: x\r\n%s%s%sContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
                      verb, path, ct, auth, headers ? headers : "", body ? strlen(body) : 0, body ? body : "");
    int st = -1;
    out[0] = 0;
    if (rn > 0 && (size_t)rn < sizeof req && send_frame(&h, (const uint8_t *)req, (size_t)rn) == 0) {
        http_read_response(&h, out, cap);
        if (strncmp(out, "HTTP/1.1 ", 9) == 0) st = atoi(out + 9);
    }
    client_close(&h);
    return st;
}

#define API_FORM "application/x-www-form-urlencoded"
#define API_JSON "application/json; charset=utf-8"

/* A token of `agent` (0: a new agent, named `name`, whose id is written back)
 * holding `scopes`, minted by the signed-in owner on `a`. */
static void api_token(client *a, uint64_t *agent, const char *name, const char *scopes, char *tok, size_t cap,
                      uint64_t *token_id) {
    ocw_header hdr; ocw_rbuf p; uint8_t buf[512]; ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    if (!*agent) {
        ocw_create_agent ca = { ocw_slice_str(name), ocw_slice_str("first"), ocw_slice_str(scopes) };
        CHECK(ocw_encode_create_agent(&w, OCW_PROTOCOL_VERSION, &ca) == OCW_OK && send_frame(a, buf, w.len) == 0);
    } else {
        ocw_mint_agent_token mt = { *agent, ocw_slice_str(name), ocw_slice_str(scopes) };
        CHECK(ocw_encode_mint_agent_token(&w, OCW_PROTOCOL_VERSION, &mt) == OCW_OK && send_frame(a, buf, w.len) == 0);
    }
    tok[0] = '\0';
    CHECK(read_type(a, OCW_MSG_AGENT_TOKEN, &hdr, &p) == 0);
    ocw_agent_token at;
    if (ocw_decode_agent_token(&p, &at) != OCW_OK) { CHECK(0); return; }
    if (!*agent) *agent = at.agent_id;
    if (token_id) *token_id = at.token_id;
    if (at.token.len < cap) { memcpy(tok, at.token.ptr, at.token.len); tok[at.token.len] = '\0'; }
}

/* The value of string field `name` in a JSON answer (the first), or "". */
static const char *api_str(const char *resp, const char *name, char *out, size_t cap) {
    char key[64];
    snprintf(key, sizeof key, "\"%s\":\"", name);
    const char *p = strstr(resp, key);
    out[0] = '\0';
    if (!p) return out;
    p += strlen(key);
    size_t n = 0;
    while (p[n] && p[n] != '"' && n + 1 < cap) n++;
    memcpy(out, p, n);
    out[n] = '\0';
    return out;
}

/* A message's ts as the API writes it, from what the database holds. */
static void api_ts_of(sqlite3 *db, uint64_t mid, char out[OCD_WEBAPI_TS_MAX]) {
    char sql[96];
    snprintf(sql, sizeof sql, "SELECT created_at_ms FROM messages WHERE id=%llu;", (unsigned long long)mid);
    ocd_webapi_ts(out, (uint64_t)mcp_scalar(db, sql), mid);
}

/* The reading methods over the wire: the agent's channels and no others, a
 * channel's history paged by cursor while it changes, a thread found by any
 * of its ts, bounds by ts or time, people, and the workspace. */
static int api_matches(const char *resp) {
    int n = 0;
    for (const char *s = resp; (s = strstr(s, "\"permalink\":")) != NULL; s++) n++;
    return n;
}

static void test_api_reads(void) {
    setenv("OPENCHIME_DEV_SEND_RATE", "0", 1);   /* fifty-five posted at once, for the page's cap */
    daemon_t own;
    CHECK(own_begin(&own, "itest_api_reads.db") == 0);
    ocd_dbwriter *dbw2 = own.dbw;
    if (!dbw2) { unsetenv("OPENCHIME_DEV_SEND_RATE"); return; }
    uint64_t alice = ocd_dbwriter_register_local(dbw2, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB);
    CHECK(alice != 0);
    static char resp[65536];
    char want[160], cur[128], ts[OCD_WEBAPI_TS_MAX], body[512];
    client a;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    uint64_t agent = 0;
    char tok[96], pub[96];
    api_token(&a, &agent, "Reader", "channels:read groups:read channels:history groups:history users:read"
              " users:read.email users.profile:read usergroups:read dnd:read team:read emoji:read", tok, sizeof tok, NULL);
    api_token(&a, &agent, "public", "channels:read channels:history", pub, sizeof pub, NULL);
    ocw_header hdr; ocw_rbuf p; uint8_t buf[512]; ocw_wbuf w;
    uint64_t in = 0, out = 0;
    for (int k = 0; k < 2; k++) {
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_create_channel cc = { ocw_slice_str(k ? "api-out" : "api-in"), 0, {0}, {0} };
        CHECK(ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &cc) == OCW_OK && send_frame(&a, buf, w.len) == 0);
        CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
        static ocw_channel_info ci;
        CHECK(ocw_decode_channel_info(&p, &ci) == OCW_OK);
        if (k) out = ci.channel_id; else in = ci.channel_id;
    }
    uint64_t into[2] = { OCD_DEFAULT_CHANNEL, in };
    for (int k = 0; k < 2; k++) {
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_channel_member_op inv = { into[k], agent };
        CHECK(ocw_encode_invite_to_channel(&w, OCW_PROTOCOL_VERSION, &inv) == OCW_OK && send_frame(&a, buf, w.len) == 0);
        CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    }
    uint64_t m[7] = { 0 };
    const char *words[] = { "", "api-one", "api-two", "api-three", "api-four", "api-five" };
    for (int i = 1; i <= 5; i++) CHECK((m[i] = sc_post(&a, OCD_DEFAULT_CHANNEL, words[i], (uint8_t)(0x40 + i))) != 0);
    CHECK(reply_to(&a, m[2], 0x50, "api-reply") == 0);
    sqlite3 *db = NULL;
    CHECK(sqlite3_open_v2(tpath("itest_api_reads.db"), &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);

    /* The agent's channels: the general one and the private one it is in;
     * a token without groups:read sees only the public one. */
    CHECK(api_call("POST", "conversations.list", tok, API_FORM, "types=public_channel,private_channel", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"id\":\"C1\"") && strstr(resp, "\"name\":\"api-in\"") && !strstr(resp, "api-out"));
    CHECK(api_call("POST", "conversations.list", pub, API_FORM, "types=public_channel,private_channel", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"id\":\"C1\"") && !strstr(resp, "api-in"));
    CHECK(api_call("POST", "conversations.list", tok, API_FORM, "types=shared", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"invalid_types\"") != NULL);
    CHECK(api_call("POST", "conversations.info", tok, API_FORM, "channel=C1", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"is_general\":true") && strstr(resp, "\"is_member\":true"));
    CHECK(api_call("POST", "conversations.members", tok, API_FORM, "channel=C1", NULL, resp, sizeof resp) == 200);
    snprintf(want, sizeof want, "\"U%llu\"", (unsigned long long)agent);
    CHECK(strstr(resp, want) != NULL);

    /* One it is not in, one that does not exist: the same answer. A private
     * one it is in, read with a token for public channels only: its scope. */
    snprintf(body, sizeof body, "channel=C%llu", (unsigned long long)out);
    CHECK(api_call("POST", "conversations.history", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":false,\"error\":\"channel_not_found\"}") != NULL);
    CHECK(api_call("POST", "conversations.history", tok, API_FORM, "channel=C999999", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":false,\"error\":\"channel_not_found\"}") != NULL);
    snprintf(body, sizeof body, "channel=C%llu", (unsigned long long)in);
    CHECK(api_call("POST", "conversations.history", pub, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"missing_scope\",\"needed\":\"groups:history\"") != NULL);

    /* History, newest first, two at a time; between the pages a message is
     * posted and one not yet read is deleted: the next page goes on from
     * where the first ended, with neither. */
    CHECK(api_call("POST", "conversations.history", tok, API_FORM, "channel=C1&limit=2", NULL, resp, sizeof resp) == 200);
    {
        const char *a5 = strstr(resp, "api-five"), *a4 = strstr(resp, "api-four");
        CHECK(a5 && a4 && a5 < a4 && !strstr(resp, "api-three") && strstr(resp, "\"has_more\":true"));
    }
    api_ts_of(db, m[5], ts);
    snprintf(want, sizeof want, "\"ts\":\"%s\"", ts);
    CHECK(strstr(resp, want) != NULL);
    api_str(resp, "next_cursor", cur, sizeof cur);
    CHECK(cur[0] != '\0');
    CHECK((m[6] = sc_post(&a, OCD_DEFAULT_CHANNEL, "api-six", 0x46)) != 0);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_delete d = { OCD_DEFAULT_CHANNEL, m[3] };
    CHECK(ocw_encode_delete(&w, OCW_PROTOCOL_VERSION, &d) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_MSG_DELETED, &hdr, &p) == 0);
    snprintf(body, sizeof body, "channel=C1&limit=2&cursor=%s", cur);
    CHECK(api_call("POST", "conversations.history", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    {
        const char *a2 = strstr(resp, "api-two"), *a1 = strstr(resp, "api-one");
        CHECK(a2 && a1 && a2 < a1 && !strstr(resp, "api-three") && !strstr(resp, "api-six") && !strstr(resp, "api-four"));
        CHECK(strstr(resp, "\"reply_count\":1") != NULL);
    }
    CHECK(api_call("POST", "conversations.history", tok, API_FORM, "channel=C1&cursor=bm9wZQ", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"invalid_cursor\"") != NULL);

    /* Bounds: a ts names its message, inclusive or not; a plain time is a time. */
    api_ts_of(db, m[4], ts);
    snprintf(body, sizeof body, "channel=C1&oldest=%s&inclusive=true", ts);
    CHECK(api_call("POST", "conversations.history", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "api-six") && strstr(resp, "api-five") && strstr(resp, "api-four") && !strstr(resp, "api-two"));
    snprintf(body, sizeof body, "channel=C1&oldest=%s", ts);
    CHECK(api_call("POST", "conversations.history", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "api-five") && !strstr(resp, "api-four"));
    CHECK(api_call("POST", "conversations.history", tok, API_FORM, "channel=C1&latest=1000", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"messages\":[]") != NULL);
    CHECK(api_call("POST", "conversations.history", tok, API_FORM, "channel=C1&oldest=soon", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"ok\":false") != NULL);

    /* A thread, by its first message's ts or a reply's: the first, then the reply. */
    api_ts_of(db, m[2], ts);
    snprintf(body, sizeof body, "channel=C1&ts=%s", ts);
    CHECK(api_call("POST", "conversations.replies", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    {
        const char *r0 = strstr(resp, "api-two"), *r1 = strstr(resp, "api-reply");
        CHECK(r0 && r1 && r0 < r1);
        snprintf(want, sizeof want, "\"thread_ts\":\"%s\"", ts);
        CHECK(strstr(r1, want) != NULL);
    }
    uint64_t rid = (uint64_t)mcp_scalar(db, "SELECT MAX(id) FROM messages WHERE parent_id IS NOT NULL;");
    api_ts_of(db, rid, ts);
    snprintf(body, sizeof body, "channel=C1&ts=%s", ts);
    CHECK(api_call("POST", "conversations.replies", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "api-two") && strstr(resp, "api-reply"));
    /* The id alone, or the id in another second, names nothing. */
    snprintf(body, sizeof body, "channel=C1&ts=1.%06llu", (unsigned long long)m[2]);
    CHECK(api_call("POST", "conversations.replies", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"thread_not_found\"") != NULL);

    /* People, and the workspace. */
    snprintf(body, sizeof body, "user=U%llu", (unsigned long long)alice);
    CHECK(api_call("POST", "users.info", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"name\":\"alice\"") && strstr(resp, "\"is_owner\":true") && strstr(resp, "\"email\":"));
    CHECK(api_call("POST", "users.info", tok, API_FORM, "user=U999999", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"user_not_found\"") != NULL);
    CHECK(api_call("POST", "users.profile.get", tok, API_FORM, "", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"profile\":{") && strstr(resp, "\"display_name\":\"Reader\""));
    CHECK(api_call("POST", "users.getPresence", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"presence\":\"active\"") != NULL);
    CHECK(api_call("POST", "users.getPresence", tok, API_FORM, "", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"presence\":\"away\"") != NULL);
    CHECK(api_call("POST", "users.lookupByEmail", tok, API_FORM, "email=nobody%40example.com", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"users_not_found\"") != NULL);
    CHECK(api_call("POST", "users.list", tok, API_FORM, "limit=1", NULL, resp, sizeof resp) == 200);
    snprintf(want, sizeof want, "\"id\":\"U%llu\"", (unsigned long long)alice);
    CHECK(strstr(resp, want) && strstr(resp, "\"is_bot\":false"));
    api_str(resp, "next_cursor", cur, sizeof cur);
    snprintf(body, sizeof body, "limit=1&cursor=%s", cur);
    CHECK(cur[0] && api_call("POST", "users.list", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(!strstr(resp, want) && strstr(resp, "\"members\":[{"));
    CHECK(api_call("POST", "team.info", tok, API_FORM, "", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"team\":{\"id\":\"T") && strstr(resp, "\"domain\":\"x\""));
    CHECK(api_call("POST", "emoji.list", tok, API_FORM, "", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":true,\"emoji\":{}}") != NULL);
    CHECK(api_call("POST", "dnd.info", tok, API_FORM, "", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"dnd_enabled\":false") && strstr(resp, "\"snooze_enabled\":false"));
    CHECK(api_call("POST", "usergroups.list", tok, API_FORM, "", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":true,\"usergroups\":[]}") != NULL);

    /* Search: only the channels the agent is in and may read; by time, paged
     * while a message is posted between pages; by relevance; the operators. */
    CHECK(sc_post(&a, out, "api-secret", 0x60) != 0);
    CHECK(sc_post(&a, in, "api-private", 0x61) != 0);
    CHECK(api_call("POST", "search.messages", tok, API_FORM, "query=secret", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"matches\":[],\"total\":0") != NULL);
    CHECK(api_call("POST", "search.messages", tok, API_FORM, "query=private", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "api-private") && strstr(resp, "\"is_private\":true"));
    CHECK(api_call("POST", "search.messages", pub, API_FORM, "query=private", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"total\":0") != NULL);
    CHECK(api_call("POST", "search.messages", tok, API_FORM, "query=api%20in%3Ageneral&sort=timestamp&count=2", NULL, resp, sizeof resp) == 200);
    {
        /* A reply is found as any message is: the newest two are api-six and it. */
        const char *a6 = strstr(resp, "api-six"), *ar = strstr(resp, "api-reply");
        CHECK(a6 && ar && a6 < ar && !strstr(resp, "api-five") && strstr(resp, "\"channel\":{\"id\":\"C1\""));
        CHECK(strstr(resp, "\"total\":6") != NULL);
    }
    api_str(resp, "next_cursor", cur, sizeof cur);
    CHECK(cur[0] != '\0');
    CHECK(sc_post(&a, OCD_DEFAULT_CHANNEL, "api-seven", 0x62) != 0);
    snprintf(body, sizeof body, "query=api%%20in%%3Ageneral&sort=timestamp&count=2&cursor=%s", cur);
    CHECK(api_call("POST", "search.messages", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "api-five") && strstr(resp, "api-four") && !strstr(resp, "api-seven") && !strstr(resp, "api-six"));
    CHECK(api_call("POST", "search.messages", tok, API_FORM, "query=five", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "api-five") && strstr(resp, "\"total\":1") && strstr(resp, "\"permalink\":"));
    snprintf(body, sizeof body, "query=from%%3A%%3C%%40U%llu%%3E%%20reply", (unsigned long long)alice);
    CHECK(api_call("POST", "search.messages", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "api-reply") && strstr(resp, "\"total\":1"));
    CHECK(api_call("POST", "search.messages", tok, API_FORM, "query=from%3Anobody%20api", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"total\":0") != NULL);
    CHECK(api_call("POST", "search.messages", tok, API_FORM, "query=", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"no_query\"") != NULL);
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE action='api.search.messages' AND detail LIKE '%results=%';") == 8);
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE action='api.search.messages' AND (detail LIKE '%five%'"
                         " OR detail LIKE '%secret%' OR target LIKE '%five%');") == 0);
    /* A page is 20 when its size is not given, and never more than 50. */
    for (int k = 0; k < 55; k++) {
        char t[32];
        snprintf(t, sizeof t, "pagefill-%d", k);
        CHECK(sc_post(&a, OCD_DEFAULT_CHANNEL, t, (uint8_t)(0x70 + k)) != 0);
    }
    CHECK(api_call("POST", "search.messages", tok, API_FORM, "query=pagefill", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"total\":55") && api_matches(resp) == 20);
    CHECK(api_call("POST", "search.messages", tok, API_FORM, "query=pagefill&count=100", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"total\":55") && api_matches(resp) == 50);

    sqlite3_close(db);
    client_close(&a);
    db_unlink("itest_api_reads.db");
    own_end(&own);
    unsetenv("OPENCHIME_DEV_SEND_RATE");
}

static void test_api_off(void) {
    setenv("OPENCHIME_API", "off", 1);
    daemon_t own;
    CHECK(own_begin(&own, "itest_api_off.db") == 0);
    char resp[4096];
    if (own.dbw) CHECK(api_call("POST", "auth.test", "ocpt_x", API_FORM, "", NULL, resp, sizeof resp) == 404);
    unsetenv("OPENCHIME_API");
    db_unlink("itest_api_off.db");
    own_end(&own);
}

static void test_api_wire(void) {
    /* Two reads a minute, refilled at that pace: the budget is spent by count
     * within the test, never earned back by how long it takes. */
    setenv("OPENCHIME_API_READS_PER_MINUTE", "2", 1);
    setenv("OPENCHIME_API_SEARCHES_PER_MINUTE", "1", 1);
    setenv("OPENCHIME_DEV_SEND_RATE", "2", 1);     /* two sends in the window, a person's or an agent's */
    daemon_t own;
    CHECK(own_begin(&own, "itest_api.db") == 0);
    ocd_dbwriter *dbw2 = own.dbw;
    if (!dbw2) { unsetenv("OPENCHIME_API_READS_PER_MINUTE"); unsetenv("OPENCHIME_API_SEARCHES_PER_MINUTE"); unsetenv("OPENCHIME_DEV_SEND_RATE"); return; }
    CHECK(ocd_dbwriter_register_local(dbw2, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB) != 0);
    static char resp[65536];
    client a;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    uint64_t agent = 0, gone_id = 0;
    char tok[96], narrow[96], gone[96], pace[96], seek[96], want[96];
    api_token(&a, &agent, "Robo", "chat:write channels:history", tok, sizeof tok, NULL);
    api_token(&a, &agent, "narrow", "users:read", narrow, sizeof narrow, NULL);
    api_token(&a, &agent, "gone", "users:read", gone, sizeof gone, &gone_id);
    api_token(&a, &agent, "pace", "users:read", pace, sizeof pace, NULL);
    api_token(&a, &agent, "seek", "channels:history users:read", seek, sizeof seek, NULL);

    /* No token, a token nobody holds, a person's client's, a session's: all
     * invalid_auth, answered 200 as the convention does. */
    CHECK(api_call("POST", "auth.test", NULL, API_FORM, "", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":false,\"error\":\"invalid_auth\"}") != NULL);
    CHECK(api_call("POST", "auth.test", "ocpt_AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", API_FORM, "", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"invalid_auth\"") != NULL);
    CHECK(api_call("POST", "auth.test", "ocpa_AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", API_FORM, "", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"invalid_auth\"") != NULL);
    CHECK(api_call("POST", "auth.test", "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", API_FORM, "", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"invalid_auth\"") != NULL);

    /* Who the token is; the budget's headers on the answer. */
    CHECK(api_call("POST", "auth.test", tok, API_FORM, "", NULL, resp, sizeof resp) == 200);
    snprintf(want, sizeof want, "\"user_id\":\"U%llu\"", (unsigned long long)agent);
    CHECK(strstr(resp, "{\"ok\":true,") && strstr(resp, want) && strstr(resp, "\"url\":\"https://x/\""));
    CHECK(strstr(resp, "RateLimit-Limit: 2\r\n") && strstr(resp, "RateLimit-Remaining: ") && strstr(resp, "RateLimit-Reset: "));
    CHECK(strstr(resp, "Content-Type: application/json") != NULL);

    /* api.test gives its arguments back, from a form, JSON or a GET's query. */
    CHECK(api_call("POST", "api.test", tok, API_FORM, "foo=b%20r&n=1", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"args\":{\"foo\":\"b r\",\"n\":\"1\"}") != NULL);
    CHECK(api_call("POST", "api.test", tok, API_JSON, "{\"foo\":\"x\\u00e9\"}", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"args\":{\"foo\":\"x\xc3\xa9\"}") != NULL);
    CHECK(api_call("GET", "api.test?foo=q", tok, NULL, NULL, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"args\":{\"foo\":\"q\"}") != NULL);
    CHECK(api_call("POST", "api.test", tok, API_FORM, "error=my_error", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":false,\"error\":\"my_error\"}") != NULL);

    /* A body that does not read, a method nobody has, a scope the token lacks. */
    CHECK(api_call("POST", "api.test", tok, API_JSON, "{\"foo\":", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"invalid_json\"") != NULL);
    CHECK(api_call("POST", "api.test", tok, "text/plain", "hello", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"invalid_post_type\"") != NULL);
    CHECK(api_call("POST", "chat.fly", tok, API_FORM, "", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"unknown_method\"") != NULL);
    CHECK(api_call("POST", "chat.postMessage", narrow, API_FORM, "channel=C1&text=hi", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":false,\"error\":\"missing_scope\",\"needed\":\"chat:write\",\"provided\":\"users:read\"}") != NULL);
    CHECK(api_call("POST", "conversations.history", narrow, API_FORM, "channel=C1", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"needed\":\"channels:history,groups:history\"") != NULL);

    /* A revoked token is refused on its next call. */
    CHECK(api_call("POST", "auth.test", gone, API_FORM, "", NULL, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
    {
        ocw_header hdr; ocw_rbuf p; uint8_t buf[256]; ocw_wbuf w;
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_revoke_agent_token rt = { agent, gone_id };
        CHECK(ocw_encode_revoke_agent_token(&w, OCW_PROTOCOL_VERSION, &rt) == OCW_OK && send_frame(&a, buf, w.len) == 0);
        CHECK(read_type(&a, OCW_MSG_AGENT_TOKEN_LIST, &hdr, &p) == 0);
    }
    CHECK(api_call("POST", "auth.test", gone, API_FORM, "", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"invalid_auth\"") != NULL);

    /* Two reads a minute: the third is 429 with Retry-After, and nothing left. */
    CHECK(api_call("POST", "users.list", pace, API_FORM, "", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "RateLimit-Remaining: 1\r\n") != NULL);
    CHECK(api_call("POST", "users.list", pace, API_FORM, "", NULL, resp, sizeof resp) == 200);
    CHECK(api_call("POST", "users.list", pace, API_FORM, "", NULL, resp, sizeof resp) == 429);
    CHECK(strstr(resp, "Retry-After: ") && strstr(resp, "RateLimit-Remaining: 0\r\n") && strstr(resp, "\"error\":\"ratelimited\""));
    /* ...counted apart from posts, which still have theirs (refused here for
     * its scope, after the budget is told). */
    CHECK(api_call("POST", "chat.postMessage", narrow, API_FORM, "channel=C1&text=hi", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "RateLimit-Limit: 60\r\n") != NULL);

    /* One audit row a call, refusals included; a refused token is a security
     * row; none carries a token, or what was sent. */
    {
        sqlite3 *db = NULL;
        CHECK(sqlite3_open_v2(tpath("itest_api.db"), &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
        CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE family=5 AND action LIKE 'api.%';") == 15);
        CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE family=5 AND action='api.auth.test' AND outcome=1"
                             " AND detail LIKE 'token=first%';") == 1);
        CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE family=5 AND action='api.chat.postMessage' AND outcome=0"
                             " AND detail='token=narrow error=missing_scope';") == 2);
        CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE family=5 AND action='api.users.list' AND outcome=0"
                             " AND detail='token=pace error=ratelimited';") == 1);
        CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE family=3 AND action='api.auth_failed';") == 5);
        CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE detail LIKE '%ocpt_%' OR detail LIKE '%b r%'"
                             " OR detail LIKE '%hi%' OR target LIKE '%ocpt_%';") == 0);
        sqlite3_close(db);
    }
    /* Searches have their own budget: one a minute here, the second refused
     * while the same token's reads go on. */
    CHECK(api_call("POST", "search.messages", seek, API_FORM, "query=anything", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"ok\":true") && strstr(resp, "RateLimit-Limit: 1\r\n"));
    CHECK(api_call("POST", "search.messages", seek, API_FORM, "query=anything", NULL, resp, sizeof resp) == 429);
    CHECK(strstr(resp, "\"error\":\"ratelimited\"") != NULL);
    CHECK(api_call("POST", "users.list", seek, API_FORM, "", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"ok\":true") && strstr(resp, "RateLimit-Limit: 2\r\n"));
    /* A post is also one of the agent's sends: within the posts' budget, the
     * third in the send window waits. */
    CHECK(api_call("POST", "chat.postMessage", tok, API_FORM, "channel=C1&text=first", NULL, resp, sizeof resp) == 200);
    CHECK(!strstr(resp, "\"error\":\"ratelimited\""));
    CHECK(api_call("POST", "chat.postMessage", tok, API_FORM, "channel=C1&text=second", NULL, resp, sizeof resp) == 200);
    CHECK(!strstr(resp, "\"error\":\"ratelimited\""));
    CHECK(api_call("POST", "chat.postMessage", tok, API_FORM, "channel=C1&text=third", NULL, resp, sizeof resp) == 429);
    CHECK(strstr(resp, "Retry-After: ") && strstr(resp, "\"error\":\"ratelimited\"") && strstr(resp, "RateLimit-Limit: 60\r\n"));
    client_close(&a);
    unsetenv("OPENCHIME_API_READS_PER_MINUTE");
    unsetenv("OPENCHIME_API_SEARCHES_PER_MINUTE");
    unsetenv("OPENCHIME_DEV_SEND_RATE");
    db_unlink("itest_api.db");
    own_end(&own);
}

/* A person's AI client over the wire (AUTH.md §8.13): the metadata documents
 * and /mcp's challenge; a registration and a metadata document served from a
 * loopback server; the authorize page, the approval in the app by its code,
 * the redirect, the code exchanged once; /mcp as the person -- their DM read,
 * an encrypted DM not listed, a post carrying "via" to another member; refresh
 * rotating; an expired token, a connection past its lifetime, a revoked one and
 * a removed person refused; the lists, one's own and an owner's; and the
 * setting off and on again. */
#define OA_CH  "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM"   /* RFC 7636 appendix B */
#define OA_VER "dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk"
#define OA_CB  "http%3A%2F%2F127.0.0.1%3A4000%2Fcb"
#define OA_RES "https%3A%2F%2Fx%2Fmcp"

/* One HTTP request to the daemon (Host: x): its status, the answer in `out`. */
static int oa_http(const char *verb, const char *path, const char *ctype, const char *body,
                   char *out, size_t cap) {
    client h;
    if (http_seam_open(&h) != 0) return -1;
    char req[4096], ct[96] = "";
    if (ctype) snprintf(ct, sizeof ct, "Content-Type: %s\r\n", ctype);
    int rn = snprintf(req, sizeof req, "%s %s HTTP/1.1\r\nHost: x\r\n%sContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
                      verb, path, ct, body ? strlen(body) : 0, body ? body : "");
    int st = -1;
    out[0] = '\0';
    if (rn > 0 && (size_t)rn < sizeof req && send_frame(&h, (const uint8_t *)req, (size_t)rn) == 0) {
        http_read_response(&h, out, cap);
        if (strncmp(out, "HTTP/1.1 ", 9) == 0) st = atoi(out + 9);
    }
    client_close(&h);
    return st;
}

/* The value after `key` in `s`, up to any of `stop`. */
static void oa_take(const char *s, const char *key, const char *stop, char *out, size_t cap) {
    out[0] = '\0';
    const char *p = s ? strstr(s, key) : NULL;
    if (!p) return;
    p += strlen(key);
    size_t n = strcspn(p, stop);
    if (n >= cap) n = cap - 1;
    memcpy(out, p, n);
    out[n] = '\0';
}

static void oa_pct(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 4 < cap; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' || *p == '.' || *p == '~') out[o++] = (char)*p;
        else o += (size_t)snprintf(out + o, cap - o, "%%%02X", *p);
    }
    out[o] = '\0';
}

/* The authorize page for `client_id`: 200 with its handle and code, or the status. */
static int oa_authorize(const char *client_id, char *request, char *code, char *page, size_t cap) {
    char id[600], path[1200];
    oa_pct(client_id, id, sizeof id);
    snprintf(path, sizeof path, "/oauth/authorize?response_type=code&client_id=%s&redirect_uri=%s"
             "&code_challenge=" OA_CH "&code_challenge_method=S256&state=st%%2042&resource=%s", id, OA_CB, OA_RES);
    int st = oa_http("GET", path, NULL, NULL, page, cap);
    oa_take(page, "request=", "&\"", request, 64);
    oa_take(page, ";code=", "&\"", code, 16);
    return st;
}

/* The person signed in on `pc` approves `code` for `days`. 0, or the ERROR's code. */
static int oa_approve(client *pc, const char *code, int approve, uint32_t days) {
    uint8_t buf[256]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_connection_code cc = { ocw_slice_str(code) };
    if (ocw_encode_connection_code(&w, OCW_PROTOCOL_VERSION, &cc) != OCW_OK || send_frame(pc, buf, w.len) != 0) return -1;
    for (int i = 0; i < 64; i++) {
        if (read_frame_raw(pc, &hdr, &p) != 0) return -1;
        if (hdr.msg_type == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(&p, &e) == OCW_OK ? e.code : -1; }
        if (hdr.msg_type == OCW_MSG_CONNECTION_REQUEST) break;
    }
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_connection_decide cd = { ocw_slice_str(code), (uint8_t)approve, days };
    if (ocw_encode_connection_decide(&w, OCW_PROTOCOL_VERSION, &cd) != OCW_OK || send_frame(pc, buf, w.len) != 0) return -1;
    return read_type(pc, OCW_MSG_CONNECTION_DECIDED, &hdr, &p);
}

/* Exchange an authorization code: the status, the tokens into `access`/`refresh`. */
static int oa_token(const char *form, char *access, char *refresh) {
    char resp[4096];
    int st = oa_http("POST", "/oauth/token", "application/x-www-form-urlencoded", form, resp, sizeof resp);
    if (access) oa_take(resp, "\"access_token\":\"", "\"", access, 64);
    if (refresh) oa_take(resp, "\"refresh_token\":\"", "\"", refresh, 64);
    return st;
}

/* A whole connection, for the person on `pc`: 0 with its tokens. */
static int oa_connect(client *pc, const char *client_id, uint32_t days, char *access, char *refresh) {
    char request[64], code[16], page[8192], path[300], resp[4096], loc[600], authcode[64], form[1200], id[600];
    if (oa_authorize(client_id, request, code, page, sizeof page) != 200 || !code[0]) return -1;
    if (oa_approve(pc, code, 1, days) != 0) return -1;
    snprintf(path, sizeof path, "/oauth/authorize?request=%s&code=%s", request, code);
    if (oa_http("GET", path, NULL, NULL, resp, sizeof resp) != 302) return -1;
    oa_take(resp, "Location: ", "\r", loc, sizeof loc);
    oa_take(loc, "code=", "&", authcode, sizeof authcode);
    oa_pct(client_id, id, sizeof id);
    snprintf(form, sizeof form, "grant_type=authorization_code&code=%s&code_verifier=" OA_VER "&redirect_uri=%s"
             "&client_id=%s&resource=%s", authcode, OA_CB, id, OA_RES);
    return oa_token(form, access, refresh) == 200 && access[0] && refresh[0] ? 0 : -1;
}

/* An app installed by OAuth over the wire (APPS.md §9.2): the authorize page
 * for an app uploaded and waiting, a redirect its manifest does not name
 * refused in place; the owner enters the page's code in the app, sees the
 * app, approves; the page returns with a code; oauth.v2.access, with no token,
 * exchanges it once for a bot token that opens the API. */
#define APP_CB "https%3A%2F%2Fsvc.example%2Fcb"
#define APP_CB_FMT "https%%3A%%2F%%2Fsvc.example%%2Fcb"

static int app_code_frame(client *c, uint8_t op, const char *code) {
    uint8_t buf[128]; ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_app_code m = { op, ocw_slice_str(code) };
    return ocw_encode_app_code(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK ? send_frame(c, buf, w.len) : -1;
}

/* An app's Socket Mode connection to `path` ("/apps/socket?ticket=.."): what
 * it was told first, in `resp`. 0, or -1. */
static int app_ws_open(client *ws, const char *path, char *resp, size_t cap) {
    char up[512];
    int n = snprintf(up, sizeof up, "GET %s HTTP/1.1\r\nHost: chat.test\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                     "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n", path);
    if (http_seam_open(ws) != 0 || send_frame(ws, (const uint8_t *)up, (size_t)n) != 0) return -1;
    return wg_heard(ws, resp, cap) > 0 ? 0 : -1;
}

/* A fresh address from apps.connections.open, its path into `path`. */
static int app_ws_address(const char *app_token, char *path, size_t cap) {
    static char resp[8192];
    char url[400] = "";
    if (api_call("POST", "apps.connections.open", app_token, API_FORM, "", NULL, resp, sizeof resp) != 200) return -1;
    oa_take(resp, "\"url\":\"", "\"", url, sizeof url);
    const char *p = strstr(url, "/apps/socket?ticket=");
    if (strncmp(url, "wss://", 6) != 0 || !p || !strstr(resp, "\"ok\":true")) return -1;
    snprintf(path, cap, "%s", p);
    return 0;
}

static void test_app_oauth_wire(void) {
    daemon_t own;
    CHECK(own_begin(&own, "itest_appoauth.db") == 0);
    if (!own.dbw) return;
    CHECK(ocd_dbwriter_register_local(own.dbw, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB) != 0);
    CHECK(ocd_dbwriter_register_local(own.dbw, "bob", "pw-bob", OCW_ROLE_MEMBER, PW_KIB) != 0);
    CHECK(ocd_apppkg_seam_trust(testpki_leaf_key(1)) == 0);
    client a, b;
    uint64_t ua = 0, ub = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(seam_open(&b) == 0 && do_handshake(&b) == 0 && do_auth(&b, "bob", "pw-bob", &ub) == 0);
    static const char MF[] = "{\"schema\":1,\"id\":\"standup\",\"name\":\"Standup\",\"description\":\"Daily updates.\","
        "\"version\":\"1.0.0\",\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"external\","
        "\"delivery\":\"socket\",\"icon\":\"icon.png\",\"scopes\":[\"chat:write\",\"im:write\",\"im:history\",\"chat:write.customize\"],"
        "\"events\":[\"message\"],\"urls\":{\"redirect\":[\"https://svc.example/cb\"]}}";
    size_t len = 0;
    uint8_t *pkg = app_wire_package(MF, 0, &len);
    CHECK(pkg != NULL);
    if (!pkg) { own_end(&own); return; }
    ocw_header hdr; ocw_rbuf p;
    ocw_app_info info[4]; char keys[4][32];
    send_app_upload(&a, pkg, len);
    /* The app's client secret, for its install page, shown once at upload. */
    char csecret[80] = "";
    CHECK(read_type(&a, OCW_MSG_APP_SECRETS, &hdr, &p) == 0);
    {
        ocw_app_secrets cs;
        CHECK(ocw_decode_app_secrets(&p, &cs) == OCW_OK && cs.client_secret.len == 64 && cs.bot_token.len == 0 &&
              cs.signing_secret.len == 0);
        snprintf(csecret, sizeof csecret, "%.*s", (int)cs.client_secret.len, (const char *)cs.client_secret.ptr);
    }
    CHECK(read_apps(&a, info, 4, keys) == 1 && info[0].pending);
    free(pkg);

    static char resp[65536];
    CHECK(oa_http("GET", "/oauth/v2/authorize?client_id=standup&redirect_uri=https%3A%2F%2Fother.example%2Fcb&code_challenge="
                  OA_CH "&code_challenge_method=S256&state=s1", NULL, NULL, resp, sizeof resp) == 400);
    CHECK(strstr(resp, "Location:") == NULL && strstr(resp, "does not name"));
    CHECK(oa_http("GET", "/oauth/v2/authorize?client_id=standup&redirect_uri=" APP_CB "&code_challenge=" OA_CH
                  "&code_challenge_method=S256&state=s1&scope=chat%3Awrite%2Cim%3Awrite%2Cchat%3Awrite.customize", NULL, NULL, resp, sizeof resp) == 200);
    char request[64], code[16];
    oa_take(resp, "request=", "&\"", request, sizeof request);
    oa_take(resp, ";code=", "&\"", code, sizeof code);
    CHECK(strstr(resp, "Install Standup") && strlen(code) == 8 && strncmp(request, "ocrq_", 5) == 0 &&
          !strstr(resp, "<script") && !strstr(resp, "<form"));

    /* A member may not look it up; the owner sees the app and where it returns. */
    CHECK(app_code_frame(&b, OCW_APP_CODE_FIND, code) == 0);
    CHECK(read_type(&b, OCW_MSG_ERROR, &hdr, &p) == 0);
    ocw_error er; CHECK(ocw_decode_error(&p, &er) == OCW_OK && er.code == OCW_ERR_FORBIDDEN);
    CHECK(app_code_frame(&a, OCW_APP_CODE_FIND, code) == 0);
    CHECK(read_type(&a, OCW_MSG_APP_CODE_INFO, &hdr, &p) == 0);
    ocw_app_code_info ci;
    CHECK(ocw_decode_app_code_info(&p, &ci) == OCW_OK && ci.app.pending && ci.app.name.len == 7 &&
          ci.redirect.len == 22 && memcmp(ci.redirect.ptr, "https://svc.example/cb", 22) == 0 && ci.app.manifest.len > 0);
    char path[300];
    snprintf(path, sizeof path, "/oauth/v2/authorize?request=%s&code=%s", request, code);
    CHECK(oa_http("GET", path, NULL, NULL, resp, sizeof resp) == 200 && strstr(resp, "Install Standup"));   /* still waiting */

    /* Approved: the secrets the approver keeps, but no bot token. */
    CHECK(app_code_frame(&a, OCW_APP_CODE_APPROVE, code) == 0);
    CHECK(read_type(&a, OCW_MSG_APP_SECRETS, &hdr, &p) == 0);
    ocw_app_secrets sec;
    CHECK(ocw_decode_app_secrets(&p, &sec) == OCW_OK && sec.bot_token.len == 0 && sec.signing_secret.len == 64);
    CHECK(read_apps(&a, info, 4, keys) == 1 && !info[0].pending);
    uint64_t bot = info[0].bot_user_id;
    /* Its roster row, marked an app's; then, its icon stored, its picture. */
    {
        CHECK(read_type(&b, OCW_MSG_USER_LIST, &hdr, &p) == 0);
        ocw_user_list_entry ue[4]; uint16_t n = 0;
        CHECK(ocw_decode_user_list(&p, ue, 4, &n) == OCW_OK && n == 1 && ue[0].user_id == bot && (ue[0].flags & OCW_USER_BOT) &&
              !(ue[0].flags & OCW_USER_AGENT) && ue[0].avatar_id == 0);
        CHECK(read_type(&b, OCW_MSG_USER_LIST, &hdr, &p) == 0);
        CHECK(ocw_decode_user_list(&p, ue, 4, &n) == OCW_OK && n == 1 && ue[0].user_id == bot && (ue[0].flags & OCW_USER_BOT) &&
              ue[0].avatar_id != 0);
    }
    char app_token[96] = "";
    snprintf(app_token, sizeof app_token, "%.*s", (int)sec.app_level_token.len, (const char *)sec.app_level_token.ptr);
    CHECK(oa_http("GET", path, NULL, NULL, resp, sizeof resp) == 302);
    char loc[600], authcode[96];
    oa_take(resp, "Location: ", "\r", loc, sizeof loc);
    oa_take(loc, "code=", "&", authcode, sizeof authcode);
    CHECK(strncmp(loc, "https://svc.example/cb?code=ocac_", 33) == 0 && strstr(loc, "&state=s1"));

    /* Exchanged at oauth.v2.access, with no token; once. */
    char form[800], token[96] = "", want[48];
    CHECK(api_call("POST", "oauth.v2.access", NULL, API_FORM, "client_id=standup&grant_type=password", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"ok\":false") && strstr(resp, "\"error\":\"invalid_grant_type\""));
    snprintf(form, sizeof form, "client_id=standup&code=%s&code_verifier=" OA_VER "&redirect_uri=" APP_CB_FMT, authcode);
    CHECK(api_call("POST", "oauth.v2.access", NULL, API_FORM, form, NULL, resp, sizeof resp) == 200);
    oa_take(resp, "\"access_token\":\"", "\"", token, sizeof token);
    snprintf(want, sizeof want, "\"bot_user_id\":\"U%llu\"", (unsigned long long)bot);
    CHECK(strstr(resp, "\"ok\":true") && strstr(resp, "\"token_type\":\"bot\"") && strstr(resp, want) &&
          strncmp(token, "ocpt_", 5) == 0 && !strstr(resp, "refresh_token") && strstr(resp, "Cache-Control: no-store"));
    CHECK(api_call("POST", "oauth.v2.access", NULL, API_FORM, form, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"invalid_code\"") != NULL);
    CHECK(api_call("POST", "auth.test", token, API_FORM, "", NULL, resp, sizeof resp) == 200);
    snprintf(want, sizeof want, "\"user_id\":\"U%llu\"", (unsigned long long)bot);
    CHECK(strstr(resp, "\"ok\":true") && strstr(resp, want));

    /* The bot opens a DM with bob and says something only he sees: it
     * reaches his connection, and nothing is stored. */
    snprintf(form, sizeof form, "users=U%llu", (unsigned long long)ub);
    CHECK(api_call("POST", "conversations.open", token, API_FORM, form, NULL, resp, sizeof resp) == 200);
    const char *d = strstr(resp, "\"id\":\"D");
    uint64_t dm = d ? strtoull(d + 7, NULL, 10) : 0;
    CHECK(strstr(resp, "\"ok\":true") && dm);
    /* bob is given it titled by the bot, not by himself. */
    {
        ocw_channel_info dci;
        CHECK(read_type(&b, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0 && ocw_decode_channel_info(&p, &dci) == OCW_OK &&
              dci.channel_id == dm && dci.peer_id == bot);
    }
    snprintf(form, sizeof form, "channel=D%llu&user=U%llu&text=only%%20you", (unsigned long long)dm, (unsigned long long)ub);
    CHECK(api_call("POST", "chat.postEphemeral", token, API_FORM, form, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"ok\":true") && strstr(resp, "\"message_ts\":\""));
    CHECK(read_type(&b, OCW_MSG_EPHEMERAL, &hdr, &p) == 0);
    ocw_ephemeral eph;
    CHECK(ocw_decode_ephemeral(&p, &eph) == OCW_OK && eph.channel_id == dm && eph.author_id == bot && eph.ephemeral_id &&
          eph.body.len == 8 && memcmp(eph.body.ptr, "only you", 8) == 0 && eph.blocks.len == 0 &&
          eph.author_name.len == 0 && eph.author_icon.len == 0);
    /* Under another name and icon (chat:write.customize): he is given both. */
    snprintf(form, sizeof form, "channel=D%llu&user=U%llu&text=aside&username=Ops%%20Bot&icon_emoji=:fire:",
             (unsigned long long)dm, (unsigned long long)ub);
    CHECK(api_call("POST", "chat.postEphemeral", token, API_FORM, form, NULL, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
    CHECK(read_type(&b, OCW_MSG_EPHEMERAL, &hdr, &p) == 0);
    CHECK(ocw_decode_ephemeral(&p, &eph) == OCW_OK && eph.author_name.len == 7 && memcmp(eph.author_name.ptr, "Ops Bot", 7) == 0 &&
          eph.author_icon.len == 6 && memcmp(eph.author_icon.ptr, ":fire:", 6) == 0);

    /* Its app-level token calls nothing; an agent's opens no DM. */
    CHECK(api_call("POST", "auth.test", app_token, API_FORM, "", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"not_allowed_token_type\"") != NULL);
    {
        uint8_t ab[512]; ocw_wbuf aw;
        ocw_wbuf_init(&aw, ab, sizeof ab);
        ocw_create_agent ca = { ocw_slice_str("Helper"), ocw_slice_str("laptop"), ocw_slice_str("im:write chat:write") };
        CHECK(ocw_encode_create_agent(&aw, OCW_PROTOCOL_VERSION, &ca) == OCW_OK && send_frame(&a, ab, aw.len) == 0);
        CHECK(read_type(&a, OCW_MSG_AGENT_TOKEN, &hdr, &p) == 0);
        ocw_agent_token at;
        CHECK(ocw_decode_agent_token(&p, &at) == OCW_OK && at.token.len > 5);
        char agent_token[96];
        snprintf(agent_token, sizeof agent_token, "%.*s", (int)at.token.len, (const char *)at.token.ptr);
        snprintf(form, sizeof form, "users=U%llu", (unsigned long long)ub);
        CHECK(api_call("POST", "conversations.open", agent_token, API_FORM, form, NULL, resp, sizeof resp) == 200);
        CHECK(strstr(resp, "\"error\":\"not_allowed_token_type\"") != NULL);
    }

    /* Socket Mode (APPS.md §5.3): the app-level token, and only it, gets a
     * single-use address; there the app is told hello, then its events. */
    CHECK(api_call("POST", "apps.connections.open", token, API_FORM, "", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"not_allowed_token_type\"") != NULL);
    char wspath[200] = "";
    CHECK(app_ws_address(app_token, wspath, sizeof wspath) == 0);
    client ws, ws2;
    snprintf(want, sizeof want, "\"app_id\":\"A%llu\"", (unsigned long long)sec.install_id);
    CHECK(app_ws_open(&ws, wspath, resp, sizeof resp) == 0 && strstr(resp, "101 Switching Protocols") &&
          strstr(resp, "{\"type\":\"hello\",\"num_connections\":1,") && strstr(resp, want));
    /* Its address used: another connection to it is turned away and closed. */
    CHECK(app_ws_open(&ws2, wspath, resp, sizeof resp) == 0 && strstr(resp, "\"type\":\"disconnect\"") &&
          strstr(resp, "\"reason\":\"link_disabled\"") && !strstr(resp, "hello"));
    CHECK(send_frame(&ws2, (const uint8_t *)"{}", 2) != 0);
    /* bob writes to the bot: one envelope, its payload the event as HTTP
     * delivery would post it. */
    CHECK(wg_post(&b, dm, 0, 0x71, "hello bot") == 0);
    pass_ms(1100);
    char eid[64] = "";
    CHECK(wg_heard(&ws, resp, sizeof resp) > 0 && strncmp(resp, "{\"envelope_id\":\"", 16) == 0 &&
          strstr(resp, "\"type\":\"events_api\"") && strstr(resp, "\"payload\":{\"type\":\"event_callback\",") &&
          strstr(resp, "\"type\":\"event_callback\"") && strstr(resp, "\"text\":\"hello bot\"") &&
          strstr(resp, "\"channel_type\":\"im\"") && strstr(resp, "\"accepts_response_payload\":false") &&
          strstr(resp, "\"retry_attempt\":0,\"retry_reason\":\"\"}"));
    oa_take(resp, "\"envelope_id\":\"", "\"", eid, sizeof eid);
    CHECK(strlen(eid) == 36);
    /* Not acknowledged within three seconds, and then the connection goes:
     * the next one is sent it again, as a retry, and acknowledges it. */
    pass_ms(OCD_APPSOCK_ACK_MS + 100);
    CHECK(wg_heard(&ws, resp, sizeof resp) == 0);
    client_close(&ws);
    CHECK(app_ws_address(app_token, wspath, sizeof wspath) == 0);
    CHECK(app_ws_open(&ws, wspath, resp, sizeof resp) == 0 && strstr(resp, "\"type\":\"hello\""));
    if (!strstr(resp, "envelope_id")) CHECK(wg_heard(&ws, resp, sizeof resp) > 0);
    char eid2[64] = "";
    oa_take(resp, "\"envelope_id\":\"", "\"", eid2, sizeof eid2);
    CHECK(strlen(eid2) == 36 && strcmp(eid, eid2) != 0 && strstr(resp, "\"text\":\"hello bot\"") &&
          strstr(resp, "\"retry_attempt\":1,\"retry_reason\":\"timeout\"}"));
    char ack[120];
    int an = snprintf(ack, sizeof ack, "{\"envelope_id\":\"%s\"}", eid2);
    CHECK(send_frame(&ws, (const uint8_t *)ack, (size_t)an) == 0);
    pass_ms(10u * 60u * 1000u);                              /* past any retry: nothing more comes */
    CHECK(wg_heard(&ws, resp, sizeof resp) == 0);
    {
        sqlite3 *db = NULL; sqlite3_stmt *st = NULL;
        CHECK(sqlite3_open(tpath("itest_appoauth.db"), &db) == SQLITE_OK &&
              sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM app_deliveries;", -1, &st, NULL) == SQLITE_OK &&
              sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) == 0);
        sqlite3_finalize(st);
        sqlite3_close(db);
    }
    /* Installed again as Bolt's installer does it: no PKCE, no redirect; the
     * code exchanged with the client secret by HTTP Basic, or in the form. */
    {
        CHECK(oa_http("GET", "/oauth/v2/authorize?client_id=standup&scope=chat%3Awrite&state=s2", NULL, NULL, resp, sizeof resp) == 200);
        char req2[64], code2[16], loc2[600], ac2[96], basic[200], hdrs[260], bolt[400], tok2[96] = "";
        oa_take(resp, "request=", "&\"", req2, sizeof req2);
        oa_take(resp, ";code=", "&\"", code2, sizeof code2);
        CHECK(strstr(resp, "Install Standup") && strlen(code2) == 8);
        CHECK(app_code_frame(&a, OCW_APP_CODE_APPROVE, code2) == 0);
        CHECK(read_apps(&a, info, 4, keys) == 1);
        snprintf(path, sizeof path, "/oauth/v2/authorize?request=%s&code=%s", req2, code2);
        CHECK(oa_http("GET", path, NULL, NULL, resp, sizeof resp) == 302);
        oa_take(resp, "Location: ", "\r", loc2, sizeof loc2);
        oa_take(loc2, "code=", "&", ac2, sizeof ac2);
        CHECK(strncmp(loc2, "https://svc.example/cb?code=ocac_", 33) == 0 && strstr(loc2, "&state=s2"));
        /* A wrong secret in the form: refused, the code not spent. */
        snprintf(bolt, sizeof bolt, "client_id=standup&client_secret=%064d&code=%s", 0, ac2);
        CHECK(api_call("POST", "oauth.v2.access", NULL, API_FORM, bolt, NULL, resp, sizeof resp) == 200);
        CHECK(strstr(resp, "\"ok\":false") && strstr(resp, "\"error\":\"bad_client_secret\""));
        char idsec[120];
        int il = snprintf(idsec, sizeof idsec, "standup:%s", csecret);
        size_t bl = 0;
        CHECK(mbedtls_base64_encode((unsigned char *)basic, sizeof basic, &bl, (const unsigned char *)idsec, (size_t)il) == 0);
        snprintf(hdrs, sizeof hdrs, "Authorization: Basic %.*s\r\n", (int)bl, basic);
        snprintf(bolt, sizeof bolt, "code=%s", ac2);
        CHECK(api_call("POST", "oauth.v2.access", NULL, API_FORM, bolt, hdrs, resp, sizeof resp) == 200);
        oa_take(resp, "\"access_token\":\"", "\"", tok2, sizeof tok2);
        CHECK(strstr(resp, "\"ok\":true") && strstr(resp, "\"token_type\":\"bot\"") && strncmp(tok2, "ocpt_", 5) == 0);
        CHECK(api_call("POST", "auth.test", tok2, API_FORM, "", NULL, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
        /* Made anew from Admin > Apps: shown once; the old one refused. */
        uint8_t rb[64]; ocw_wbuf rw;
        ocw_wbuf_init(&rw, rb, sizeof rb);
        ocw_rotate_app_client_secret rot = { sec.install_id };
        CHECK(ocw_encode_rotate_app_client_secret(&rw, OCW_PROTOCOL_VERSION, &rot) == OCW_OK && send_frame(&a, rb, rw.len) == 0);
        CHECK(read_type(&a, OCW_MSG_APP_SECRETS, &hdr, &p) == 0);
        ocw_app_secrets ns;
        CHECK(ocw_decode_app_secrets(&p, &ns) == OCW_OK && ns.install_id == sec.install_id && ns.client_secret.len == 64 &&
              memcmp(ns.client_secret.ptr, csecret, 64) != 0);
        CHECK(read_apps(&a, info, 4, keys) == 1);
        snprintf(bolt, sizeof bolt, "client_id=standup&client_secret=%s&refresh_token=x&grant_type=refresh_token", csecret);
        CHECK(api_call("POST", "oauth.v2.access", NULL, API_FORM, bolt, NULL, resp, sizeof resp) == 200);
        CHECK(strstr(resp, "\"error\":\"bad_client_secret\"") != NULL);
    }
    /* Uninstalled: told so, and closed. */
    {
        uint8_t ub2[64]; ocw_wbuf uw;
        ocw_wbuf_init(&uw, ub2, sizeof ub2);
        ocw_uninstall_app un = { sec.install_id };
        CHECK(ocw_encode_uninstall_app(&uw, OCW_PROTOCOL_VERSION, &un) == OCW_OK && send_frame(&a, ub2, uw.len) == 0);
        CHECK(wg_heard(&ws, resp, sizeof resp) > 0 && strstr(resp, "\"type\":\"disconnect\""));
        CHECK(read_apps(&a, info, 4, keys) == 0);
        CHECK(send_frame(&ws, (const uint8_t *)"{}", 2) != 0);
    }
    client_close(&a);
    client_close(&b);
    db_unlink("itest_appoauth.db");
    own_end(&own);
}

/* One person's grant of `user_scope` to the installed app standup, from the
 * authorize page through their own approval to oauth.v2.access: the answer
 * in `resp`, its user token in `tok`. 0, or -1. */
static int ut_grant(client *c, const char *user_scope, char *tok, size_t cap, char *resp, size_t rcap) {
    char path[600], request[64], code[16], loc[600], authcode[96], form[600];
    ocw_header hdr; ocw_rbuf p;
    tok[0] = '\0';
    snprintf(path, sizeof path, "/oauth/v2/authorize?client_id=standup&redirect_uri=" APP_CB_FMT "&code_challenge=" OA_CH
             "&code_challenge_method=S256&state=u1&user_scope=%s", user_scope);
    if (oa_http("GET", path, NULL, NULL, resp, rcap) != 200) return -1;
    oa_take(resp, "request=", "&\"", request, sizeof request);
    oa_take(resp, ";code=", "&\"", code, sizeof code);
    if (strlen(code) != 8 || app_code_frame(c, OCW_APP_CODE_FIND, code) != 0 || read_type(c, OCW_MSG_APP_CODE_INFO, &hdr, &p) != 0 ||
        app_code_frame(c, OCW_APP_CODE_APPROVE, code) != 0 || read_type(c, OCW_MSG_APPS_END, &hdr, &p) != 0)
        return -1;
    snprintf(path, sizeof path, "/oauth/v2/authorize?request=%s&code=%s", request, code);
    if (oa_http("GET", path, NULL, NULL, resp, rcap) != 302) return -1;
    oa_take(resp, "Location: ", "\r", loc, sizeof loc);
    oa_take(loc, "code=", "&", authcode, sizeof authcode);
    snprintf(form, sizeof form, "client_id=standup&code=%s&code_verifier=" OA_VER "&redirect_uri=" APP_CB_FMT, authcode);
    if (api_call("POST", "oauth.v2.access", NULL, API_FORM, form, NULL, resp, rcap) != 200) return -1;
    const char *au = strstr(resp, "\"authed_user\":");
    if (au) oa_take(au, "\"access_token\":\"", "\"", tok, cap);
    return tok[0] ? 0 : -1;
}

/* The apps acting as the person on `c`: how many, the first's install into `install`. */
static int ut_grants(client *c, uint64_t *install, char *scopes, size_t cap) {
    uint8_t buf[64]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;
    ocw_wbuf_init(&w, buf, sizeof buf);
    if (ocw_encode_app_grants_get(&w, OCW_PROTOCOL_VERSION) != OCW_OK || send_frame(c, buf, w.len) != 0 ||
        read_type(c, OCW_MSG_APP_GRANTS, &hdr, &p) != 0) return -1;
    ocw_app_grant_entry ge[4]; uint16_t n = 0;
    if (ocw_decode_app_grants(&p, ge, 4, &n) != OCW_OK) return -1;
    if (n && install) *install = ge[0].install_id;
    if (n && scopes) snprintf(scopes, cap, "%.*s", (int)ge[0].scopes.len, (const char *)ge[0].scopes.ptr);
    return n;
}

/* An app acting as a person (APPS.md §4, API.md §8.8): installed by the owner,
 * then a member grants it the scopes its manifest asks of a person, alone,
 * and approves that themself; oauth.v2.access gives the app their user token,
 * which acts as them on reminders, to-dos, presence and profile and nowhere
 * else, while the bot's token may not; listed in their Preferences, revoked
 * there, by auth.revoke, and by uninstalling. */
static void test_app_user_tokens_wire(void) {
    daemon_t own;
    CHECK(own_begin(&own, "itest_appuser.db") == 0);
    if (!own.dbw) return;
    CHECK(ocd_dbwriter_register_local(own.dbw, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB) != 0);
    CHECK(ocd_dbwriter_register_local(own.dbw, "bob", "pw-bob", OCW_ROLE_MEMBER, PW_KIB) != 0);
    CHECK(ocd_apppkg_seam_trust(testpki_leaf_key(1)) == 0);
    client a, b;
    uint64_t ua = 0, ub = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(seam_open(&b) == 0 && do_handshake(&b) == 0 && do_auth(&b, "bob", "pw-bob", &ub) == 0);
    static const char MF[] = "{\"schema\":1,\"id\":\"standup\",\"name\":\"Standup\",\"description\":\"Daily updates.\","
        "\"version\":\"1.0.0\",\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"external\","
        "\"delivery\":\"socket\",\"icon\":\"icon.png\",\"scopes\":[\"chat:write\",\"im:history\"],"
        "\"oauth_config\":{\"scopes\":{\"user\":[\"reminders:read\",\"reminders:write\",\"todos:read\",\"todos:write\","
        "\"users:write\",\"users.profile:write\"]}},"
        "\"events\":[\"message\"],\"urls\":{\"redirect\":[\"https://svc.example/cb\"]}}";
    size_t len = 0;
    uint8_t *pkg = app_wire_package(MF, 0, &len);
    CHECK(pkg != NULL);
    if (!pkg) { own_end(&own); return; }
    ocw_header hdr; ocw_rbuf p;
    ocw_app_info info[4]; char keys[4][32];
    send_app_upload(&a, pkg, len);
    free(pkg);
    CHECK(read_type(&a, OCW_MSG_APP_SECRETS, &hdr, &p) == 0);
    CHECK(read_apps(&a, info, 4, keys) == 1 && info[0].pending);
    static char resp[65536];
    char path[600], request[64], code[16], loc[600], authcode[96], form[800], bot[96] = "", want[64];

    /* Before it is installed, a person's scopes alone are the owner's to approve. */
    CHECK(oa_http("GET", "/oauth/v2/authorize?client_id=standup&redirect_uri=" APP_CB "&code_challenge=" OA_CH
                  "&code_challenge_method=S256&state=s&user_scope=reminders%3Awrite", NULL, NULL, resp, sizeof resp) == 200);
    oa_take(resp, ";code=", "&\"", code, sizeof code);
    CHECK(app_code_frame(&b, OCW_APP_CODE_FIND, code) == 0 && read_type(&b, OCW_MSG_ERROR, &hdr, &p) == 0);
    /* A scope its manifest does not ask of a person: refused in place. */
    CHECK(oa_http("GET", "/oauth/v2/authorize?client_id=standup&redirect_uri=" APP_CB "&code_challenge=" OA_CH
                  "&code_challenge_method=S256&state=s&scope=chat%3Awrite&user_scope=channels%3Ahistory", NULL, NULL, resp,
                  sizeof resp) == 400);
    CHECK(strstr(resp, "act as you") != NULL);

    /* The owner installs it, for its bot and for herself. */
    CHECK(oa_http("GET", "/oauth/v2/authorize?client_id=standup&redirect_uri=" APP_CB "&code_challenge=" OA_CH
                  "&code_challenge_method=S256&state=s1&scope=chat%3Awrite&user_scope=todos%3Aread", NULL, NULL, resp, sizeof resp) == 200);
    oa_take(resp, "request=", "&\"", request, sizeof request);
    oa_take(resp, ";code=", "&\"", code, sizeof code);
    CHECK(app_code_frame(&a, OCW_APP_CODE_APPROVE, code) == 0);
    CHECK(read_type(&a, OCW_MSG_APP_SECRETS, &hdr, &p) == 0);
    CHECK(read_apps(&a, info, 4, keys) == 1 && !info[0].pending);
    snprintf(path, sizeof path, "/oauth/v2/authorize?request=%s&code=%s", request, code);
    CHECK(oa_http("GET", path, NULL, NULL, resp, sizeof resp) == 302);
    oa_take(resp, "Location: ", "\r", loc, sizeof loc);
    oa_take(loc, "code=", "&", authcode, sizeof authcode);
    snprintf(form, sizeof form, "client_id=standup&code=%s&code_verifier=" OA_VER "&redirect_uri=" APP_CB_FMT, authcode);
    CHECK(api_call("POST", "oauth.v2.access", NULL, API_FORM, form, NULL, resp, sizeof resp) == 200);
    oa_take(resp, "\"access_token\":\"", "\"", bot, sizeof bot);
    snprintf(want, sizeof want, "\"authed_user\":{\"id\":\"U%llu\"", (unsigned long long)ua);
    CHECK(strstr(resp, "\"ok\":true") && strncmp(bot, "ocpt_", 5) == 0 && strstr(resp, want) &&
          strstr(resp, "\"token_type\":\"user\"") && strstr(resp, "\"access_token\":\"ocpu_"));

    /* bob grants it what it asks of him, and approves that himself. */
    char tok[96] = "", scopes[1024] = "";
    CHECK(ut_grant(&b, "reminders%3Aread%2Creminders%3Awrite%2Ctodos%3Aread%2Ctodos%3Awrite%2Cusers%3Awrite%2Cusers.profile%3Awrite",
                   tok, sizeof tok, resp, sizeof resp) == 0);
    snprintf(want, sizeof want, "\"authed_user\":{\"id\":\"U%llu\"", (unsigned long long)ub);
    CHECK(strncmp(tok, "ocpu_", 5) == 0 && strstr(resp, want) && strstr(resp, "\"scope\":\"reminders:read,reminders:write,"));
    {
        /* Stored hashed: the token itself is nowhere in the database. */
        sqlite3 *db = NULL; sqlite3_stmt *st = NULL;
        int n = -1, plain = -1;
        CHECK(sqlite3_open(tpath("itest_appuser.db"), &db) == SQLITE_OK);
        if (sqlite3_prepare_v2(db, "SELECT count(*), sum(instr(token_hash, ?1) > 0) FROM app_user_tokens;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, tok, -1, SQLITE_STATIC);
            if (sqlite3_step(st) == SQLITE_ROW) { n = sqlite3_column_int(st, 0); plain = sqlite3_column_int(st, 1); }
        }
        sqlite3_finalize(st);
        sqlite3_close(db);
        CHECK(n == 2 && plain == 0);
    }

    /* It acts as bob. */
    CHECK(api_call("POST", "auth.test", tok, API_FORM, "", NULL, resp, sizeof resp) == 200);
    snprintf(want, sizeof want, "\"user_id\":\"U%llu\"", (unsigned long long)ub);
    CHECK(strstr(resp, "\"ok\":true") && strstr(resp, want) && !strstr(resp, "bot_id"));
    CHECK(api_call("POST", "reminders.add", tok, API_FORM, "text=stand%20up&time=600", NULL, resp, sizeof resp) == 200);
    char rid[32] = "";
    oa_take(resp, "\"id\":\"", "\"", rid, sizeof rid);
    CHECK(strstr(resp, "\"ok\":true") && strncmp(rid, "Rm", 2) == 0 && strstr(resp, "\"text\":\"stand up\"") &&
          strstr(resp, "\"recurring\":false"));
    CHECK(api_call("POST", "reminders.add", tok, API_FORM, "text=weekly&time=600&recurrence=weekdays", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"ok\":true") && strstr(resp, "\"recurrence\":\"weekdays\""));
    CHECK(api_call("POST", "reminders.add", tok, API_FORM, "text=x&time=600&recurrence=yearly", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"invalid_arguments\"") != NULL);
    CHECK(api_call("POST", "reminders.list", tok, API_FORM, "", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"ok\":true") && strstr(resp, "\"text\":\"stand up\"") && strstr(resp, "\"text\":\"weekly\""));
    snprintf(form, sizeof form, "reminder=%s", rid);
    CHECK(api_call("POST", "reminders.info", tok, API_FORM, form, NULL, resp, sizeof resp) == 200 && strstr(resp, "\"text\":\"stand up\""));
    CHECK(api_call("POST", "reminders.complete", tok, API_FORM, form, NULL, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
    CHECK(api_call("POST", "reminders.info", tok, API_FORM, form, NULL, resp, sizeof resp) == 200 &&
          strstr(resp, "\"error\":\"not_found\""));
    CHECK(api_call("POST", "todos.add", tok, API_FORM, "text=ship%20it", NULL, resp, sizeof resp) == 200);
    char tid[32] = "";
    oa_take(resp, "\"id\":\"", "\"", tid, sizeof tid);
    CHECK(strstr(resp, "\"ok\":true") && strncmp(tid, "Td", 2) == 0 && strstr(resp, "\"done\":false"));
    snprintf(form, sizeof form, "todo=%s&text=ship%%20it%%20now", tid);
    CHECK(api_call("POST", "todos.edit", tok, API_FORM, form, NULL, resp, sizeof resp) == 200 && strstr(resp, "\"text\":\"ship it now\""));
    snprintf(form, sizeof form, "todo=%s", tid);
    CHECK(api_call("POST", "todos.complete", tok, API_FORM, form, NULL, resp, sizeof resp) == 200 && strstr(resp, "\"done\":true"));
    CHECK(api_call("POST", "todos.list", tok, API_FORM, "", NULL, resp, sizeof resp) == 200 && !strstr(resp, "ship it now"));
    CHECK(api_call("POST", "todos.list", tok, API_FORM, "include_done=true", NULL, resp, sizeof resp) == 200 &&
          strstr(resp, "\"text\":\"ship it now\""));
    CHECK(api_call("POST", "todos.delete", tok, API_FORM, form, NULL, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
    CHECK(api_call("POST", "todos.list", tok, API_FORM, "include_done=true", NULL, resp, sizeof resp) == 200 &&
          strstr(resp, "\"todos\":[]"));
    /* Away, as his own client would set it: alice is told. */
    CHECK(api_call("POST", "users.setPresence", tok, API_FORM, "presence=gone", NULL, resp, sizeof resp) == 200 &&
          strstr(resp, "\"error\":\"invalid_presence\""));
    CHECK(api_call("POST", "users.setPresence", tok, API_FORM, "presence=away", NULL, resp, sizeof resp) == 200 &&
          strstr(resp, "\"ok\":true"));
    {
        int told = 0;
        for (int i = 0; i < 16 && !told; i++) {
            if (read_type(&a, OCW_MSG_PRESENCE_UPDATE, &hdr, &p) != 0) break;
            ocw_presence_update pu;
            told = ocw_decode_presence_update(&p, &pu) == OCW_OK && pu.user_id == ub && pu.status == OCW_PRESENCE_AWAY;
        }
        CHECK(told);
    }
    CHECK(api_call("POST", "users.profile.set", tok, API_FORM, "name=title&value=Chef", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"ok\":true") && strstr(resp, "\"title\":\"Chef\""));
    CHECK(api_call("POST", "users.profile.set", tok, API_FORM,
                   "profile=%7B%22status_text%22%3A%22lunch%22%2C%22status_emoji%22%3A%22%3Ataco%3A%22%7D", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"ok\":true") && strstr(resp, "\"status_text\":\"lunch\"") && strstr(resp, "\"title\":\"Chef\""));
    /* Reading it is another scope, which bob did not grant. */
    CHECK(api_call("POST", "users.profile.get", tok, API_FORM, "", NULL, resp, sizeof resp) == 200 &&
          strstr(resp, "\"error\":\"missing_scope\""));
    /* Nowhere else; and the bot may not act as anyone. */
    CHECK(api_call("POST", "chat.postMessage", tok, API_FORM, "channel=C1&text=hi", NULL, resp, sizeof resp) == 200 &&
          strstr(resp, "\"error\":\"not_allowed_token_type\""));
    CHECK(api_call("POST", "reminders.list", bot, API_FORM, "", NULL, resp, sizeof resp) == 200 &&
          strstr(resp, "\"error\":\"not_allowed_token_type\""));
    CHECK(api_call("POST", "auth.revoke", bot, API_FORM, "", NULL, resp, sizeof resp) == 200 &&
          strstr(resp, "\"error\":\"not_allowed_token_type\""));

    /* In his Preferences: revoked there, refused at once. */
    uint64_t gi = 0;
    CHECK(ut_grants(&b, &gi, scopes, sizeof scopes) == 1 && gi == info[0].id && strstr(scopes, "todos:write"));
    {
        uint8_t buf[64]; ocw_wbuf w;
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_app_grant_revoke rv = { gi };
        CHECK(ocw_encode_app_grant_revoke(&w, OCW_PROTOCOL_VERSION, &rv) == OCW_OK && send_frame(&b, buf, w.len) == 0);
        CHECK(read_type(&b, OCW_MSG_APP_GRANTS, &hdr, &p) == 0);
        ocw_app_grant_entry ge[2]; uint16_t n = 9;
        CHECK(ocw_decode_app_grants(&p, ge, 2, &n) == OCW_OK && n == 0);
    }
    CHECK(api_call("POST", "auth.test", tok, API_FORM, "", NULL, resp, sizeof resp) == 200 && strstr(resp, "\"error\":\"invalid_auth\""));
    /* Granted again, then ended by the app itself. */
    CHECK(ut_grant(&b, "todos%3Aread", tok, sizeof tok, resp, sizeof resp) == 0);
    CHECK(api_call("POST", "auth.revoke", tok, API_FORM, "test=true", NULL, resp, sizeof resp) == 200 && strstr(resp, "\"revoked\":false"));
    CHECK(api_call("POST", "auth.test", tok, API_FORM, "", NULL, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
    CHECK(api_call("POST", "auth.revoke", tok, API_FORM, "", NULL, resp, sizeof resp) == 200 && strstr(resp, "\"revoked\":true"));
    CHECK(api_call("POST", "auth.test", tok, API_FORM, "", NULL, resp, sizeof resp) == 200 && strstr(resp, "\"error\":\"invalid_auth\""));
    CHECK(ut_grants(&b, NULL, NULL, 0) == 0);
    /* Granted again; the app uninstalled: refused. */
    CHECK(ut_grant(&b, "todos%3Aread", tok, sizeof tok, resp, sizeof resp) == 0);
    {
        uint8_t ub2[64]; ocw_wbuf uw;
        ocw_wbuf_init(&uw, ub2, sizeof ub2);
        ocw_uninstall_app un = { info[0].id };
        CHECK(ocw_encode_uninstall_app(&uw, OCW_PROTOCOL_VERSION, &un) == OCW_OK && send_frame(&a, ub2, uw.len) == 0);
        CHECK(read_apps(&a, info, 4, keys) == 0);
    }
    CHECK(api_call("POST", "auth.test", tok, API_FORM, "", NULL, resp, sizeof resp) == 200 && strstr(resp, "\"error\":\"invalid_auth\""));
    {
        /* Each mint and each revocation audited. */
        sqlite3 *db = NULL; sqlite3_stmt *st = NULL;
        int mint = -1, rev = -1;
        CHECK(sqlite3_open(tpath("itest_appuser.db"), &db) == SQLITE_OK);
        if (sqlite3_prepare_v2(db, "SELECT sum(action='app.user_token.mint'), sum(action='app.user_token.revoke') FROM audit_log;",
                               -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) {
            mint = sqlite3_column_int(st, 0);
            rev = sqlite3_column_int(st, 1);
        }
        sqlite3_finalize(st);
        sqlite3_close(db);
        CHECK(mint == 4 && rev == 4);
    }
    client_close(&a);
    client_close(&b);
    db_unlink("itest_appuser.db");
    own_end(&own);
}

/* Ask for the commands in `ch`, or run one (`kind` OCW_APP_RUN_*). */
static int app_cmds_get(client *c, uint64_t ch, ocw_app_command_entry *out, int cap) {
    uint8_t buf[64]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_app_commands_get g = { ch };
    if (ocw_encode_app_commands_get(&w, OCW_PROTOCOL_VERSION, &g) != OCW_OK || send_frame(c, buf, w.len) != 0 ||
        read_type(c, OCW_MSG_APP_COMMANDS, &hdr, &p) != 0) return -1;
    uint64_t got = 0; uint16_t n = 0;
    return ocw_decode_app_commands(&p, &got, out, (size_t)cap, &n) == OCW_OK && got == ch ? (int)n : -1;
}
static int app_run_frame(client *c, uint64_t ch, uint64_t msg, uint64_t install, uint8_t kind, const char *text) {
    uint8_t buf[512]; ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_app_run r = { ch, 0, msg, install, kind, ocw_slice_str(text) };
    return ocw_encode_app_run(&w, OCW_PROTOCOL_VERSION, &r) == OCW_OK ? send_frame(c, buf, w.len) : -1;
}
/* The next thing only `c` sees: from whom, and whether it says `has`. */
static int app_told(client *c, uint64_t from, const char *has) {
    ocw_header hdr; ocw_rbuf p; ocw_ephemeral e;
    if (read_type(c, OCW_MSG_EPHEMERAL, &hdr, &p) != 0 || ocw_decode_ephemeral(&p, &e) != OCW_OK) return 0;
    char body[600];
    snprintf(body, sizeof body, "%.*s", (int)e.body.len, (const char *)e.body.ptr);
    return e.author_id == from && strstr(body, has) != NULL;
}

/* Blocks (APPS.md §7) through the web API: refused with the place named when
 * they are not Block Kit; posted with no text, the message's text is their
 * text form and the blocks follow it, live and in a replay; chat.update with
 * `[]` takes them away; an ephemeral carries them in its one frame. */
static void app_blocks_wire(client *a, const char *bot_token, uint64_t ch, uint64_t bot, uint64_t ua) {
    static char resp[16384];
    static const char BLOCKS[] = "[{\"type\":\"header\",\"text\":{\"type\":\"plain_text\",\"text\":\"Standup\"}},"
        "{\"type\":\"section\",\"text\":{\"type\":\"mrkdwn\",\"text\":\"Yesterday: shipped\"},\"accessory\":{\"type\":\"button\","
        "\"action_id\":\"ok\",\"text\":{\"type\":\"plain_text\",\"text\":\"Approve\"}}}]";
    static const char TEXT_FORM[] = "Standup\nYesterday: shipped\n[Approve]";   /* their text form */
    char body[2048];
    ocw_header hdr; ocw_rbuf p;
    snprintf(body, sizeof body, "{\"channel\":\"C%llu\",\"blocks\":[{\"type\":\"slideshow\"}]}", (unsigned long long)ch);
    CHECK(api_call("POST", "chat.postMessage", bot_token, API_JSON, body, NULL, resp, sizeof resp) == 200 &&
          strstr(resp, "\"error\":\"invalid_blocks\"") && strstr(resp, "blocks[0]: slideshow is not a block"));
    snprintf(body, sizeof body, "{\"channel\":\"C%llu\",\"blocks\":%s}", (unsigned long long)ch, BLOCKS);
    CHECK(api_call("POST", "chat.postMessage", bot_token, API_JSON, body, NULL, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
    ocw_broadcast bc;
    CHECK(read_type(a, OCW_MSG_BROADCAST, &hdr, &p) == 0 && ocw_decode_broadcast(&p, &bc) == OCW_OK && bc.author_id == bot &&
          bc.body.len == strlen(TEXT_FORM) && memcmp(bc.body.ptr, TEXT_FORM, strlen(TEXT_FORM)) == 0);
    const uint64_t mid = bc.message_id;
    ocw_message_blocks mb;
    CHECK(read_type(a, OCW_MSG_MESSAGE_BLOCKS, &hdr, &p) == 0 && ocw_decode_message_blocks(&p, &mb) == OCW_OK &&
          mb.message_id == mid && mb.channel_id == ch && mb.blocks.len == strlen(BLOCKS) && !memcmp(mb.blocks.ptr, BLOCKS, mb.blocks.len));
    char q[200];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM message_blocks WHERE message_id=%llu;", (unsigned long long)mid);
    CHECK(main_db_int(q) == 1);
    /* A page of the channel: the message, and its blocks behind it. */
    {
        uint8_t buf[64]; ocw_wbuf w;
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_history_request hr = { ch, 0, 50 };
        CHECK(ocw_encode_history_request(&w, OCW_PROTOCOL_VERSION, &hr) == OCW_OK && send_frame(a, buf, w.len) == 0);
        int saw = 0;
        for (int i = 0; i < 256; i++) {
            if (read_frame_raw(a, &hdr, &p) != 0 || hdr.msg_type == OCW_MSG_BACKFILL_DONE) break;
            if (hdr.msg_type == OCW_MSG_BROADCAST && ocw_decode_broadcast(&p, &bc) == OCW_OK && bc.message_id == mid) saw = 1;
            else if (hdr.msg_type == OCW_MSG_MESSAGE_BLOCKS && ocw_decode_message_blocks(&p, &mb) == OCW_OK && mb.message_id == mid && saw == 1)
                saw = 2;
        }
        CHECK(saw == 2);
    }
    /* Updated with none: they go, and every reader is told. */
    char ts[OCD_WEBAPI_TS_MAX];
    snprintf(q, sizeof q, "SELECT created_at_ms FROM messages WHERE id=%llu;", (unsigned long long)mid);
    {
        sqlite3 *db = NULL; sqlite3_stmt *st = NULL;
        unsigned long long at = 0;
        if (sqlite3_open(tpath("itest_appcmd.db"), &db) == SQLITE_OK && sqlite3_prepare_v2(db, q, -1, &st, NULL) == SQLITE_OK &&
            sqlite3_step(st) == SQLITE_ROW) at = (unsigned long long)sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
        sqlite3_close(db);
        char tsbuf[OCD_WEBAPI_TS_MAX];
        ocd_webapi_ts(tsbuf, at, mid);
        snprintf(ts, sizeof ts, "%s", tsbuf);
    }
    snprintf(body, sizeof body, "{\"channel\":\"C%llu\",\"ts\":\"%s\",\"text\":\"Done\",\"blocks\":[]}", (unsigned long long)ch, ts);
    CHECK(api_call("POST", "chat.update", bot_token, API_JSON, body, NULL, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true") &&
          strstr(resp, "\"text\":\"Done\""));
    CHECK(read_type(a, OCW_MSG_MSG_EDITED, &hdr, &p) == 0);
    CHECK(read_type(a, OCW_MSG_MESSAGE_BLOCKS, &hdr, &p) == 0 && ocw_decode_message_blocks(&p, &mb) == OCW_OK &&
          mb.message_id == mid && mb.blocks.len == 0);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM message_blocks WHERE message_id=%llu;", (unsigned long long)mid);
    CHECK(main_db_int(q) == 0);
    /* Only to alice: text and blocks in the one frame. */
    snprintf(body, sizeof body, "{\"channel\":\"C%llu\",\"user\":\"U%llu\",\"blocks\":%s}", (unsigned long long)ch,
             (unsigned long long)ua, BLOCKS);
    CHECK(api_call("POST", "chat.postEphemeral", bot_token, API_JSON, body, NULL, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
    ocw_ephemeral eph;
    CHECK(read_type(a, OCW_MSG_EPHEMERAL, &hdr, &p) == 0 && ocw_decode_ephemeral(&p, &eph) == OCW_OK && eph.author_id == bot &&
          eph.body.len == strlen(TEXT_FORM) && eph.blocks.len == strlen(BLOCKS));
    /* Under another name and icon (chat:write.customize): the channel is
     * given both, with the message and with a reply to it. */
    snprintf(body, sizeof body, "{\"channel\":\"C%llu\",\"text\":\"shipped\",\"username\":\"Ops Bot\",\"icon_emoji\":\":fire:\"}",
             (unsigned long long)ch);
    CHECK(api_call("POST", "chat.postMessage", bot_token, API_JSON, body, NULL, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
    CHECK(read_type(a, OCW_MSG_BROADCAST, &hdr, &p) == 0 && ocw_decode_broadcast(&p, &bc) == OCW_OK && bc.author_id == bot &&
          bc.author_name.len == 7 && memcmp(bc.author_name.ptr, "Ops Bot", 7) == 0 &&
          bc.author_icon.len == 6 && memcmp(bc.author_icon.ptr, ":fire:", 6) == 0);
    const char *tsp = strstr(resp, "\"ts\":\"");
    char rts[OCD_WEBAPI_TS_MAX] = "";
    if (tsp) snprintf(rts, sizeof rts, "%.*s", (int)strcspn(tsp + 6, "\""), tsp + 6);
    snprintf(body, sizeof body, "{\"channel\":\"C%llu\",\"thread_ts\":\"%s\",\"text\":\"details\",\"username\":\"Ops Bot\","
             "\"icon_url\":\"https://img.example/i.png\"}", (unsigned long long)ch, rts);
    CHECK(api_call("POST", "chat.postMessage", bot_token, API_JSON, body, NULL, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
    ocw_thread_reply tr;
    CHECK(read_type(a, OCW_MSG_THREAD_REPLY, &hdr, &p) == 0 && ocw_decode_thread_reply(&p, &tr) == OCW_OK && tr.author_id == bot &&
          tr.author_name.len == 7 && memcmp(tr.author_name.ptr, "Ops Bot", 7) == 0 &&
          tr.author_icon.len == 25 && memcmp(tr.author_icon.ptr, "https://img.example/i.png", 25) == 0);
    /* And a page of the channel gives the message back with both. */
    const uint64_t shipped = bc.message_id;
    {
        uint8_t buf[64]; ocw_wbuf w;
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_history_request hr = { ch, 0, 50 };
        CHECK(ocw_encode_history_request(&w, OCW_PROTOCOL_VERSION, &hr) == OCW_OK && send_frame(a, buf, w.len) == 0);
        int saw = 0;
        for (int i = 0; i < 256; i++) {
            if (read_frame_raw(a, &hdr, &p) != 0 || hdr.msg_type == OCW_MSG_BACKFILL_DONE) break;
            if (hdr.msg_type == OCW_MSG_BROADCAST && ocw_decode_broadcast(&p, &bc) == OCW_OK && bc.message_id == shipped)
                saw = bc.author_name.len == 7 && memcmp(bc.author_name.ptr, "Ops Bot", 7) == 0 &&
                      bc.author_icon.len == 6 && memcmp(bc.author_icon.ptr, ":fire:", 6) == 0;
        }
        CHECK(saw);
    }
}

/* The newer blocks through the web API (APPS.md §7.1): every one a message
 * may carry posted at once, its text form the message's text and its blocks
 * sent as given; each kept to the surfaces Slack allows it on, named in the
 * refusal; nesting past two and more than fifty blocks counting those inside
 * others refused; the Home tab published with those it may carry; a message
 * updated to newer ones. */
static int app_view_got(client *c, uint8_t op, uint64_t *view, char *text, size_t cap);   /* below */
static void app_newer_blocks_api(client *a, const char *bot_token, uint64_t ch, uint64_t ua) {
    static char resp[65536], body[32768];
    static const char ALL[] = "[{\"type\":\"layout\",\"label\":\"Overview\",\"rows\":[{\"items\":[{\"block\":{\"type\":\"container\",\"title\":{\"type\":\"plain_text\",\"text\":\"Status\"},\"child_blocks\":[{\"type\":\"section\",\"text\":{\"type\":\"plain_text\",\"text\":\"All good\"}}]}},{\"block\":{\"type\":\"data_table\",\"caption\":\"Load\",\"rows\":[[{\"type\":\"raw_text\",\"text\":\"Host\"},{\"type\":\"raw_text\",\"text\":\"Load\"}],[{\"type\":\"raw_text\",\"text\":\"web1\"},{\"type\":\"raw_number\",\"value\":42,\"text\":\"42\"}]]}}]},{\"items\":[{\"block\":{\"type\":\"data_visualization\",\"title\":\"Share\",\"chart\":{\"type\":\"pie\",\"segments\":[{\"label\":\"Mac\",\"value\":3},{\"label\":\"PC\",\"value\":1}]}},\"width\":\"wide\"}]}]},{\"type\":\"carousel\",\"elements\":[{\"type\":\"card\",\"title\":{\"type\":\"plain_text\",\"text\":\"Printer\"}}]},{\"type\":\"context_actions\",\"elements\":[{\"type\":\"feedback_buttons\",\"action_id\":\"rate\",\"positive_button\":{\"text\":{\"type\":\"plain_text\",\"text\":\"Good\"},\"value\":\"up\"},\"negative_button\":{\"text\":{\"type\":\"plain_text\",\"text\":\"Bad\"},\"value\":\"down\"}}]},{\"type\":\"plan\",\"title\":\"Rollout\",\"tasks\":[{\"task_id\":\"1\",\"title\":\"Build\",\"status\":\"complete\"}]},{\"type\":\"task_card\",\"task_id\":\"2\",\"title\":\"Deploy\",\"status\":\"in_progress\"}]";
    ocw_header hdr; ocw_rbuf p;
    snprintf(body, sizeof body, "{\"channel\":\"C%llu\",\"blocks\":%s}", (unsigned long long)ch, ALL);
    CHECK(api_call("POST", "chat.postMessage", bot_token, API_JSON, body, NULL, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
    ocw_broadcast bc;
    CHECK(read_type(a, OCW_MSG_BROADCAST, &hdr, &p) == 0 && ocw_decode_broadcast(&p, &bc) == OCW_OK);
    char text[2048];
    snprintf(text, sizeof text, "%.*s", (int)bc.body.len, (const char *)bc.body.ptr);
    CHECK(strstr(text, "Status") && strstr(text, "web1") && strstr(text, "Mac: 3 (75%)") && strstr(text, "Printer") &&
          strstr(text, "[+ Good] [- Bad]") && strstr(text, "[complete] Build") && strstr(text, "Deploy"));
    ocw_message_blocks mb;
    CHECK(read_type(a, OCW_MSG_MESSAGE_BLOCKS, &hdr, &p) == 0 && ocw_decode_message_blocks(&p, &mb) == OCW_OK &&
          mb.message_id == bc.message_id && mb.blocks.len == strlen(ALL) && !memcmp(mb.blocks.ptr, ALL, mb.blocks.len));

    /* Refused, the place and the rule named, nothing posted. */
    static const struct { const char *blocks, *says; } BAD[] = {
        { "[{\"type\":\"alert\",\"text\":{\"type\":\"plain_text\",\"text\":\"Careful\"},\"level\":\"warning\"}]",
          "blocks[0]: alert is not allowed in a message" },
        { "[{\"type\":\"layout\",\"label\":\"L\",\"rows\":[{\"items\":[{\"block\":{\"type\":\"container\",\"title\":{\"type\":\"plain_text\",\"text\":\"A\"},\"child_blocks\":[{\"type\":\"container\",\"title\":{\"type\":\"plain_text\",\"text\":\"B\"},\"child_blocks\":[{\"type\":\"divider\"}]}]}}]}]}]",
          "layout and container blocks nest at most two deep" },
        { "[{\"type\":\"container\",\"title\":{\"type\":\"plain_text\",\"text\":\"C0\"},\"child_blocks\":[{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"}]},{\"type\":\"container\",\"title\":{\"type\":\"plain_text\",\"text\":\"C1\"},\"child_blocks\":[{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"}]},{\"type\":\"container\",\"title\":{\"type\":\"plain_text\",\"text\":\"C2\"},\"child_blocks\":[{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"}]},{\"type\":\"container\",\"title\":{\"type\":\"plain_text\",\"text\":\"C3\"},\"child_blocks\":[{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"}]},{\"type\":\"container\",\"title\":{\"type\":\"plain_text\",\"text\":\"C4\"},\"child_blocks\":[{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"}]},{\"type\":\"container\",\"title\":{\"type\":\"plain_text\",\"text\":\"C5\"},\"child_blocks\":[{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"},{\"type\":\"divider\"}]}]",
          "at most 50 blocks, counting those inside others" },
        { "[{\"type\":\"data_table\",\"caption\":\"T\",\"rows\":[[{\"type\":\"raw_text\",\"text\":\"H\"}],[{\"type\":\"raw_text\",\"text\":\"\"}]]}]",
          "blocks[0].rows[1][0].text: must not be empty" },
        { "[{\"type\":\"context_actions\",\"elements\":[{\"type\":\"button\",\"action_id\":\"b\",\"value\":\"v\",\"text\":{\"type\":\"plain_text\",\"text\":\"B\"}}]}]",
          "blocks[0].elements[0]: button is not allowed here" },
    };
    for (size_t i = 0; i < sizeof BAD / sizeof BAD[0]; i++) {
        snprintf(body, sizeof body, "{\"channel\":\"C%llu\",\"blocks\":%s}", (unsigned long long)ch, BAD[i].blocks);
        CHECK(api_call("POST", "chat.postMessage", bot_token, API_JSON, body, NULL, resp, sizeof resp) == 200 &&
              strstr(resp, "\"error\":\"invalid_blocks\"") && strstr(resp, BAD[i].says));
        if (!strstr(resp, BAD[i].says)) printf("    refused %zu: %s\n", i, strstr(resp, "\r\n\r\n") ? strstr(resp, "\r\n\r\n") + 4 : resp);
    }

    /* The Home tab: those it may carry; a plan is a message's alone. */
    static const char HOME[] = "{\"type\":\"home\",\"blocks\":[{\"type\":\"alert\",\"text\":{\"type\":\"plain_text\",\"text\":\"Maintenance at noon\"},\"level\":\"warning\"},{\"type\":\"carousel\",\"elements\":[{\"type\":\"card\",\"title\":{\"type\":\"plain_text\",\"text\":\"Printer\"}}]},{\"type\":\"container\",\"title\":{\"type\":\"plain_text\",\"text\":\"Box\"},\"child_blocks\":[{\"type\":\"divider\"}]},{\"type\":\"data_table\",\"caption\":\"Hosts\",\"rows\":[[{\"type\":\"raw_text\",\"text\":\"Host\"}],[{\"type\":\"raw_text\",\"text\":\"web1\"}]]},{\"type\":\"data_visualization\",\"title\":\"Load\",\"chart\":{\"type\":\"bar\",\"axis_config\":{\"categories\":[\"Mon\"]},\"series\":[{\"name\":\"ms\",\"data\":[{\"label\":\"Mon\",\"value\":3}]}]}},{\"type\":\"layout\",\"label\":\"Row\",\"rows\":[{\"items\":[{\"block\":{\"type\":\"divider\"}}]}]}]}";
    snprintf(body, sizeof body, "{\"user_id\":\"U%llu\",\"view\":%s}", (unsigned long long)ua, HOME);
    CHECK(api_call("POST", "views.publish", bot_token, API_JSON, body, NULL, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
    char vt[8192];
    CHECK(app_view_got(a, OCW_APP_VIEW_HOME, NULL, vt, sizeof vt) && strstr(vt, "Maintenance at noon") && strstr(vt, "\"type\":\"layout\""));
    snprintf(body, sizeof body, "{\"user_id\":\"U%llu\",\"view\":{\"type\":\"home\",\"blocks\":[{\"type\":\"plan\",\"title\":\"P\","
             "\"tasks\":[{\"task_id\":\"1\",\"title\":\"t\",\"status\":\"in_progress\"}]}]}}", (unsigned long long)ua);
    CHECK(api_call("POST", "views.publish", bot_token, API_JSON, body, NULL, resp, sizeof resp) == 200 &&
          strstr(resp, "\"error\":\"invalid_arguments\",\"response_metadata\":{\"messages\":[\"[ERROR] view.blocks[0]: plan is not allowed in the Home tab\"]}"));

    /* A message updated to newer blocks: every reader is sent them. */
    char ts[OCD_WEBAPI_TS_MAX], q[200];
    snprintf(q, sizeof q, "SELECT created_at_ms FROM messages WHERE id=%llu;", (unsigned long long)bc.message_id);
    {
        sqlite3 *db = NULL; sqlite3_stmt *st = NULL;
        uint64_t at = 0;
        if (sqlite3_open(tpath("itest_appcmd.db"), &db) == SQLITE_OK && sqlite3_prepare_v2(db, q, -1, &st, NULL) == SQLITE_OK &&
            sqlite3_step(st) == SQLITE_ROW) at = (uint64_t)sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
        sqlite3_close(db);
        ocd_webapi_ts(ts, at, bc.message_id);
    }
    snprintf(body, sizeof body, "{\"channel\":\"C%llu\",\"ts\":\"%s\",\"blocks\":[{\"type\":\"task_card\",\"task_id\":\"2\","
             "\"title\":\"Deploy\",\"status\":\"complete\"}]}", (unsigned long long)ch, ts);
    CHECK(api_call("POST", "chat.update", bot_token, API_JSON, body, NULL, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
    CHECK(read_type(a, OCW_MSG_MSG_EDITED, &hdr, &p) == 0);
    CHECK(read_type(a, OCW_MSG_MESSAGE_BLOCKS, &hdr, &p) == 0 && ocw_decode_message_blocks(&p, &mb) == OCW_OK &&
          mb.message_id == bc.message_id && memmem(mb.blocks.ptr, mb.blocks.len, "\"status\":\"complete\"", 19) != NULL);
}

/* An APP_ACTION from `c`. */
static int app_act(client *c, uint8_t surface, uint64_t ch, uint64_t mid, uint64_t view, uint16_t block, int16_t el, const char *value) {
    uint8_t buf[1024]; ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_app_action m = { surface, ch, mid, view, block, el, ocw_slice_str(value) };
    return ocw_encode_app_action(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK ? send_frame(c, buf, w.len) : -1;
}
static int app_submit(client *c, uint64_t view, uint8_t closed, const char *values) {
    uint8_t buf[1024]; ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_app_view_submit m = { view, closed, ocw_slice_str(values) };
    return ocw_encode_app_view_submit(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK ? send_frame(c, buf, w.len) : -1;
}
/* The next APP_VIEW `c` is sent: its op and view, and its view or errors text. */
static int app_view_got(client *c, uint8_t op, uint64_t *view, char *text, size_t cap) {
    ocw_header hdr; ocw_rbuf p; ocw_app_view v;
    if (read_type(c, OCW_MSG_APP_VIEW, &hdr, &p) != 0 || ocw_decode_app_view(&p, &v) != OCW_OK) return 0;
    if (view) *view = v.view_id;
    if (text) snprintf(text, cap, "%.*s", (int)(v.errors.len ? v.errors.len : v.view.len),
                       (const char *)(v.errors.len ? v.errors.ptr : v.view.ptr));
    return v.op == op;
}
/* An envelope the app heard acknowledged, with `payload` (JSON, or NULL). */
static void app_ack(client *ws, const char *heard, const char *payload) {
    char eid[64] = "", ack[2048];
    oa_take(heard, "\"envelope_id\":\"", "\"", eid, sizeof eid);
    int an = payload ? snprintf(ack, sizeof ack, "{\"envelope_id\":\"%s\",\"payload\":%s}", eid, payload)
                     : snprintf(ack, sizeof ack, "{\"envelope_id\":\"%s\"}", eid);
    CHECK(send_frame(ws, (const uint8_t *)ack, (size_t)an) == 0);
}

/* An APP_OPTIONS_GET from `c`, and the APP_OPTIONS it is answered with. */
static int app_opts_get(client *c, uint32_t req, uint64_t ch, uint64_t mid, uint64_t view, uint16_t block, int16_t el, const char *q) {
    uint8_t buf[2200]; ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_app_options_get m = { req, view ? OCW_APP_SURFACE_VIEW : OCW_APP_SURFACE_MESSAGE, ch, mid, view, block, el, ocw_slice_str(q) };
    return ocw_encode_app_options_get(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK ? send_frame(c, buf, w.len) : -1;
}
static int app_opts_got(client *c, uint32_t req, char *opts, size_t ocap, char *why, size_t wcap) {
    ocw_header hdr; ocw_rbuf p; ocw_app_options m;
    if (read_type(c, OCW_MSG_APP_OPTIONS, &hdr, &p) != 0 || ocw_decode_app_options(&p, &m) != OCW_OK) return 0;
    snprintf(opts, ocap, "%.*s", (int)m.options.len, (const char *)m.options.ptr);
    snprintf(why, wcap, "%.*s", (int)m.error.len, (const char *)m.error.ptr);
    return m.request == req;
}

/* An external select (APPS.md §7.4): its options asked of the app as
 * block_suggestion, Slack's payload; the app's answer, checked, comes back to
 * the one who asked; a short query, an app that sends nothing it can show or
 * does not answer, each said. */
static void app_options_wire(client *a, client *ws, const char *bot_token, uint64_t ch, uint64_t bot) {
    static char resp[65536], body[4096], heard[65536];
    static const char BLOCKS[] = "[{\"type\":\"actions\",\"block_id\":\"pick\",\"elements\":[{\"type\":\"external_select\","
        "\"action_id\":\"fruit\",\"placeholder\":{\"type\":\"plain_text\",\"text\":\"Fruit\"},\"min_query_length\":2},"
        "{\"type\":\"button\",\"action_id\":\"b\",\"text\":{\"type\":\"plain_text\",\"text\":\"B\"}}]}]";
    ocw_header hdr; ocw_rbuf p;
    (void)bot;
    snprintf(body, sizeof body, "{\"channel\":\"C%llu\",\"text\":\"Pick\",\"blocks\":%s}", (unsigned long long)ch, BLOCKS);
    CHECK(api_call("POST", "chat.postMessage", bot_token, API_JSON, body, NULL, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
    ocw_broadcast bc;
    CHECK(read_type(a, OCW_MSG_BROADCAST, &hdr, &p) == 0 && ocw_decode_broadcast(&p, &bc) == OCW_OK);
    const uint64_t mid = bc.message_id;
    CHECK(read_type(a, OCW_MSG_MESSAGE_BLOCKS, &hdr, &p) == 0);
    (void)wg_heard(ws, heard, sizeof heard);
    char opts[4096], why[300];

    /* Asked: block_suggestion with what was typed; the options passed on. */
    CHECK(app_opts_get(a, 41, ch, mid, 0, 0, 0, "ap") == 0);
    pass_ms(10);
    CHECK(wg_heard(ws, heard, sizeof heard) > 0 && strstr(heard, "\"type\":\"interactive\"") &&
          strstr(heard, "\"accepts_response_payload\":true") &&
          strstr(heard, "\"payload\":{\"type\":\"block_suggestion\"") && strstr(heard, "\"action_id\":\"fruit\"") &&
          strstr(heard, "\"block_id\":\"pick\"") && strstr(heard, "\"value\":\"ap\"") &&
          strstr(heard, "\"container\":{\"type\":\"message\"") && !strstr(heard, "\"trigger_id\"") &&
          !strstr(heard, "\"response_url\""));
    static const char OPTS[] = "{\"options\":[{\"text\":{\"type\":\"plain_text\",\"text\":\"Apple\"},\"value\":\"apple\"}]}";
    app_ack(ws, heard, OPTS);
    CHECK(app_opts_got(a, 41, opts, sizeof opts, why, sizeof why) && strstr(opts, "\"value\":\"apple\"") && !why[0]);
    /* The one chosen is an action, as any select's; a value the app offered is taken. */
    CHECK(app_act(a, OCW_APP_SURFACE_MESSAGE, ch, mid, 0, 0, 0, "apple") == 0);
    pass_ms(10);
    CHECK(wg_heard(ws, heard, sizeof heard) > 0 && strstr(heard, "\"block_actions\"") && strstr(heard, "\"type\":\"external_select\""));
    app_ack(ws, heard, NULL);
    /* A bare acknowledgement: no options. */
    CHECK(app_opts_get(a, 42, ch, mid, 0, 0, 0, "zz") == 0);
    pass_ms(10);
    CHECK(wg_heard(ws, heard, sizeof heard) > 0);
    app_ack(ws, heard, NULL);
    CHECK(app_opts_got(a, 42, opts, sizeof opts, why, sizeof why) && !strcmp(opts, "{\"options\":[]}"));
    /* Options that cannot be shown: said, none passed on. */
    CHECK(app_opts_get(a, 43, ch, mid, 0, 0, 0, "zz") == 0);
    pass_ms(10);
    CHECK(wg_heard(ws, heard, sizeof heard) > 0);
    app_ack(ws, heard, "{\"options\":[{\"value\":\"x\"}]}");
    CHECK(app_opts_got(a, 43, opts, sizeof opts, why, sizeof why) && !opts[0] && !strcmp(why, "Standup sent options that cannot be shown."));
    /* Not answered: said. */
    CHECK(app_opts_get(a, 44, ch, mid, 0, 0, 0, "zz") == 0);
    pass_ms(10);
    CHECK(wg_heard(ws, heard, sizeof heard) > 0);
    pass_ms(OCD_APPSOCK_ACK_MS + 100);
    CHECK(app_opts_got(a, 44, opts, sizeof opts, why, sizeof why) && !strcmp(why, "Standup did not answer in time."));
    /* Shorter than it asks for, or not an external select: refused here, the app not asked. */
    CHECK(app_opts_get(a, 45, ch, mid, 0, 0, 0, "a") == 0);
    CHECK(app_opts_got(a, 45, opts, sizeof opts, why, sizeof why) && !opts[0] && why[0]);
    CHECK(app_opts_get(a, 46, ch, mid, 0, 0, 1, "abc") == 0);
    CHECK(app_opts_got(a, 46, opts, sizeof opts, why, sizeof why) && !strcmp(why, "That has no options to load."));
    CHECK(wg_heard(ws, heard, sizeof heard) == 0);
}

/* Interactions (APPS.md §7.2), over Socket Mode: a button on the bot's
 * message reaches the app as block_actions with a trigger_id and a
 * response_url; the trigger opens a modal once; a submission is checked here
 * first, then sent as view_submission, and the app's answer -- errors,
 * update, push, nothing, clear -- is what the person sees; the response_url
 * replaces the message; the Home tab is published and opened. */
static void app_interactions_wire(client *a, client *ws, const char *bot_token, uint64_t ch, uint64_t bot, uint64_t ua) {
    static char resp[65536], body[4096], heard[65536];
    static const char BLOCKS[] = "[{\"type\":\"section\",\"block_id\":\"top\",\"text\":{\"type\":\"mrkdwn\",\"text\":\"Ready?\"},"
        "\"accessory\":{\"type\":\"button\",\"action_id\":\"go\",\"value\":\"v1\",\"text\":{\"type\":\"plain_text\",\"text\":\"Go\"}}},"
        "{\"type\":\"actions\",\"block_id\":\"acts\",\"elements\":[{\"type\":\"static_select\",\"action_id\":\"team\","
        "\"placeholder\":{\"type\":\"plain_text\",\"text\":\"Team\"},\"options\":[{\"text\":{\"type\":\"plain_text\",\"text\":\"Web\"},\"value\":\"w\"}]}]}]";
    ocw_header hdr; ocw_rbuf p;
    snprintf(body, sizeof body, "{\"channel\":\"C%llu\",\"text\":\"Ready?\",\"blocks\":%s}", (unsigned long long)ch, BLOCKS);
    CHECK(api_call("POST", "chat.postMessage", bot_token, API_JSON, body, NULL, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
    ocw_broadcast bc;
    CHECK(read_type(a, OCW_MSG_BROADCAST, &hdr, &p) == 0 && ocw_decode_broadcast(&p, &bc) == OCW_OK);
    const uint64_t mid = bc.message_id;
    CHECK(read_type(a, OCW_MSG_MESSAGE_BLOCKS, &hdr, &p) == 0);
    (void)wg_heard(ws, heard, sizeof heard);

    /* The button: block_actions, as Slack sends it. */
    CHECK(app_act(a, OCW_APP_SURFACE_MESSAGE, ch, mid, 0, 0, -1, "") == 0);
    pass_ms(10);
    CHECK(wg_heard(ws, heard, sizeof heard) > 0 && strstr(heard, "\"type\":\"interactive\"") &&
          strstr(heard, "\"payload\":{\"type\":\"block_actions\"") && strstr(heard, "\"action_id\":\"go\"") &&
          strstr(heard, "\"block_id\":\"top\"") && strstr(heard, "\"value\":\"v1\"") && strstr(heard, "\"type\":\"button\"") &&
          strstr(heard, "\"container\":{\"type\":\"message\"") && strstr(heard, "\"response_url\":\"https://") &&
          strstr(heard, "\"blocks\":[{\"type\":\"section\""));
    char trig[80] = "", rurl[300] = "";
    oa_take(heard, "\"trigger_id\":\"", "\"", trig, sizeof trig);
    oa_take(heard, "\"response_url\":\"", "\"", rurl, sizeof rurl);
    app_ack(ws, heard, NULL);
    /* The select: its option, or refused when it is none of them. */
    CHECK(app_act(a, OCW_APP_SURFACE_MESSAGE, ch, mid, 0, 1, 0, "w") == 0);
    pass_ms(10);
    CHECK(wg_heard(ws, heard, sizeof heard) > 0 && strstr(heard, "\"selected_option\":{\"text\":{\"type\":\"plain_text\",\"text\":\"Web\""));
    app_ack(ws, heard, NULL);
    CHECK(app_act(a, OCW_APP_SURFACE_MESSAGE, ch, mid, 0, 1, 0, "zz") == 0);
    CHECK(app_told(a, bot, "Standup cannot take that."));

    /* views.open with the trigger: alice's modal; the trigger is spent. */
    static const char MODAL[] = "{\"type\":\"modal\",\"callback_id\":\"note_cb\",\"private_metadata\":\"pm1\","
        "\"title\":{\"type\":\"plain_text\",\"text\":\"Note\"},\"submit\":{\"type\":\"plain_text\",\"text\":\"Save\"},"
        "\"blocks\":[{\"type\":\"input\",\"block_id\":\"note\",\"label\":{\"type\":\"plain_text\",\"text\":\"Note\"},"
        "\"element\":{\"type\":\"plain_text_input\",\"action_id\":\"text\"}}]}";
    snprintf(body, sizeof body, "{\"trigger_id\":\"%s\",\"view\":%s}", trig, MODAL);
    CHECK(api_call("POST", "views.open", bot_token, API_JSON, body, NULL, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true") &&
          strstr(resp, "\"view\":{\"id\":\"V") && strstr(resp, "\"callback_id\":\"note_cb\"") && strstr(resp, "\"hash\":\""));
    uint64_t v1 = 0;
    char vt[4096];
    CHECK(app_view_got(a, OCW_APP_VIEW_OPEN, &v1, vt, sizeof vt) && v1 && strstr(vt, "\"callback_id\":\"note_cb\""));
    /* Used again: told it was, as the convention names it; one never made,
     * or made for another app, invalid. */
    CHECK(api_call("POST", "views.open", bot_token, API_JSON, body, NULL, resp, sizeof resp) == 200 &&
          strstr(resp, "\"error\":\"exchanged_trigger_id\""));
    snprintf(body, sizeof body, "{\"trigger_id\":\"1.2.0000000000000000\",\"view\":%s}", MODAL);
    CHECK(api_call("POST", "views.push", bot_token, API_JSON, body, NULL, resp, sizeof resp) == 200 &&
          strstr(resp, "\"error\":\"invalid_trigger_id\""));
    /* Submitted empty: told here, the app not asked. */
    CHECK(app_submit(a, v1, 0, "") == 0);
    CHECK(app_view_got(a, OCW_APP_VIEW_ERRORS, NULL, vt, sizeof vt) && strstr(vt, "\"note\":\"Please fill this in.\""));
    CHECK(wg_heard(ws, heard, sizeof heard) == 0);
    /* Submitted: view_submission with its state; the app's errors shown. */
    CHECK(app_submit(a, v1, 0, "0\x1f" "0\x1f" "hi") == 0);
    pass_ms(10);
    CHECK(wg_heard(ws, heard, sizeof heard) > 0 && strstr(heard, "\"payload\":{\"type\":\"view_submission\"") &&
          strstr(heard, "\"accepts_response_payload\":true") &&
          strstr(heard, "\"state\":{\"values\":{\"note\":{\"text\":{\"type\":\"plain_text_input\",\"value\":\"hi\"}}}}") &&
          strstr(heard, "\"private_metadata\":\"pm1\""));
    app_ack(ws, heard, "{\"response_action\":\"errors\",\"errors\":{\"note\":\"Say more\"}}");
    CHECK(app_view_got(a, OCW_APP_VIEW_ERRORS, NULL, vt, sizeof vt) && strstr(vt, "\"note\":\"Say more\""));
    /* update, then push, then nothing (the pushed one closes), then clear. */
    CHECK(app_submit(a, v1, 0, "0\x1f" "0\x1f" "hello there") == 0);
    pass_ms(10);
    CHECK(wg_heard(ws, heard, sizeof heard) > 0);
    snprintf(body, sizeof body, "{\"response_action\":\"update\",\"view\":%s}", MODAL);
    app_ack(ws, heard, body);
    uint64_t got = 0;
    CHECK(app_view_got(a, OCW_APP_VIEW_UPDATE, &got, NULL, 0) && got == v1);
    CHECK(app_submit(a, v1, 0, "0\x1f" "0\x1f" "hello there") == 0);
    pass_ms(10);
    CHECK(wg_heard(ws, heard, sizeof heard) > 0);
    snprintf(body, sizeof body, "{\"response_action\":\"push\",\"view\":%s}", MODAL);
    app_ack(ws, heard, body);
    uint64_t v2 = 0;
    CHECK(app_view_got(a, OCW_APP_VIEW_PUSH, &v2, NULL, 0) && v2 && v2 != v1);
    CHECK(app_submit(a, v2, 0, "0\x1f" "0\x1f" "pushed") == 0);
    pass_ms(10);
    CHECK(wg_heard(ws, heard, sizeof heard) > 0 && strstr(heard, "\"previous_view_id\":\"V"));
    app_ack(ws, heard, NULL);
    CHECK(app_view_got(a, OCW_APP_VIEW_CLOSE, &got, NULL, 0) && got == v2);
    CHECK(app_submit(a, v1, 0, "0\x1f" "0\x1f" "done") == 0);
    pass_ms(10);
    CHECK(wg_heard(ws, heard, sizeof heard) > 0);
    app_ack(ws, heard, "{\"response_action\":\"clear\"}");
    CHECK(app_view_got(a, OCW_APP_VIEW_CLEAR, NULL, NULL, 0));
    CHECK(main_db_int("SELECT COUNT(*) FROM app_views WHERE type='modal';") == 0);

    /* The response_url replaces the message whole: its text, its blocks gone. */
    const char *rp = strstr(rurl, "/apps/response/");
    CHECK(rp && oa_http("POST", rp, "application/json", "{\"replace_original\":true,\"text\":\"Done\"}", resp, sizeof resp) == 200);
    CHECK(read_type(a, OCW_MSG_MSG_EDITED, &hdr, &p) == 0);
    char q[200];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM message_blocks WHERE message_id=%llu;", (unsigned long long)mid);
    CHECK(main_db_int(q) == 0);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE id=%llu AND CAST(body AS TEXT)='Done';", (unsigned long long)mid);
    CHECK(main_db_int(q) == 1);

    /* The Home tab: published for alice, shown; opened, the same; a stale hash refused. */
    static const char HOME[] = "{\"type\":\"home\",\"blocks\":[{\"type\":\"section\",\"text\":{\"type\":\"mrkdwn\",\"text\":\"Welcome\"}}]}";
    snprintf(body, sizeof body, "{\"user_id\":\"U%llu\",\"view\":%s}", (unsigned long long)ua, HOME);
    CHECK(api_call("POST", "views.publish", bot_token, API_JSON, body, NULL, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true") &&
          strstr(resp, "\"type\":\"home\""));
    uint64_t home = 0;
    CHECK(app_view_got(a, OCW_APP_VIEW_HOME, &home, vt, sizeof vt) && home && strstr(vt, "Welcome"));
    {
        uint8_t buf[64]; ocw_wbuf w;
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_app_home_get hg = { bot };
        CHECK(ocw_encode_app_home_get(&w, OCW_PROTOCOL_VERSION, &hg) == OCW_OK && send_frame(a, buf, w.len) == 0);
        uint64_t again = 0;
        CHECK(app_view_got(a, OCW_APP_VIEW_HOME, &again, vt, sizeof vt) && again == home && strstr(vt, "Welcome"));
    }
    snprintf(body, sizeof body, "{\"view_id\":\"V%llu\",\"hash\":\"stale\",\"view\":%s}", (unsigned long long)home, HOME);
    CHECK(api_call("POST", "views.update", bot_token, API_JSON, body, NULL, resp, sizeof resp) == 200 &&
          strstr(resp, "\"error\":\"hash_conflict\""));
    /* A button on the Home tab: block_actions from the view, no response_url. */
    static const char HOME2[] = "{\"type\":\"home\",\"blocks\":[{\"type\":\"actions\",\"elements\":[{\"type\":\"button\",\"action_id\":\"refresh\","
        "\"text\":{\"type\":\"plain_text\",\"text\":\"Refresh\"}}]}]}";
    snprintf(body, sizeof body, "{\"view_id\":\"V%llu\",\"view\":%s}", (unsigned long long)home, HOME2);
    CHECK(api_call("POST", "views.update", bot_token, API_JSON, body, NULL, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
    CHECK(app_view_got(a, OCW_APP_VIEW_HOME, NULL, NULL, 0));
    CHECK(app_act(a, OCW_APP_SURFACE_VIEW, 0, 0, home, 0, 0, "") == 0);
    pass_ms(10);
    CHECK(wg_heard(ws, heard, sizeof heard) > 0 && strstr(heard, "\"container\":{\"type\":\"view\"") &&
          strstr(heard, "\"action_id\":\"refresh\"") && !strstr(heard, "\"response_url\""));
    app_ack(ws, heard, NULL);
    /* The replaced message has nothing left to act on. */
    CHECK(app_act(a, OCW_APP_SURFACE_MESSAGE, ch, mid, 0, 0, -1, "") == 0);
    CHECK(app_told(a, 0, "That message has nothing to act on."));
}

/* The newer blocks' interactions (APPS.md §7.1): a card's button inside a
 * carousel reaches the app with its card's block_id; feedback buttons give
 * the value of the one pressed, and an icon button its own, each refused
 * for a value that is not theirs; an icon button shown only to some is
 * refused for anyone else; a rich text input reaches view_submission as
 * rich_text_value. */
static void app_newer_blocks_wire(client *a, client *ws, const char *bot_token, uint64_t ch, uint64_t bot, uint64_t ua) {
    static char resp[65536], body[8192], heard[65536];
    char blocks[4096];
    snprintf(blocks, sizeof blocks, "[{\"type\":\"carousel\",\"elements\":["
        "{\"type\":\"card\",\"block_id\":\"c1\",\"title\":{\"type\":\"plain_text\",\"text\":\"One\"},"
        " \"actions\":[{\"type\":\"button\",\"action_id\":\"open1\",\"value\":\"1\",\"text\":{\"type\":\"plain_text\",\"text\":\"Open\"}}]},"
        "{\"type\":\"card\",\"block_id\":\"c2\",\"title\":{\"type\":\"plain_text\",\"text\":\"Two\"},"
        " \"actions\":[{\"type\":\"button\",\"action_id\":\"open2\",\"value\":\"2\",\"text\":{\"type\":\"plain_text\",\"text\":\"Open\"}}]}]},"
        "{\"type\":\"context_actions\",\"block_id\":\"fb\",\"elements\":["
        "{\"type\":\"feedback_buttons\",\"action_id\":\"rate\",\"positive_button\":{\"text\":{\"type\":\"plain_text\",\"text\":\"Good\"},\"value\":\"up\"},"
        " \"negative_button\":{\"text\":{\"type\":\"plain_text\",\"text\":\"Bad\"},\"value\":\"down\"}},"
        "{\"type\":\"icon_button\",\"action_id\":\"del\",\"icon\":\"trash\",\"value\":\"d1\",\"text\":{\"type\":\"plain_text\",\"text\":\"Delete\"},"
        " \"visible_to_user_ids\":[\"U%llu\"]},"
        "{\"type\":\"icon_button\",\"action_id\":\"del2\",\"icon\":\"trash\",\"value\":\"d2\",\"text\":{\"type\":\"plain_text\",\"text\":\"Delete\"},"
        " \"visible_to_user_ids\":[\"U999999\"]}]}]", (unsigned long long)ua);
    ocw_header hdr; ocw_rbuf p;
    snprintf(body, sizeof body, "{\"channel\":\"C%llu\",\"text\":\"Pick\",\"blocks\":%s}", (unsigned long long)ch, blocks);
    CHECK(api_call("POST", "chat.postMessage", bot_token, API_JSON, body, NULL, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
    ocw_broadcast bc;
    CHECK(read_type(a, OCW_MSG_BROADCAST, &hdr, &p) == 0 && ocw_decode_broadcast(&p, &bc) == OCW_OK);
    const uint64_t mid = bc.message_id;
    CHECK(read_type(a, OCW_MSG_MESSAGE_BLOCKS, &hdr, &p) == 0);
    (void)wg_heard(ws, heard, sizeof heard);

    /* The second card's button: the carousel's second element, its card's id. */
    CHECK(app_act(a, OCW_APP_SURFACE_MESSAGE, ch, mid, 0, 0, 1, "") == 0);
    pass_ms(10);
    CHECK(wg_heard(ws, heard, sizeof heard) > 0 && strstr(heard, "\"payload\":{\"type\":\"block_actions\"") &&
          strstr(heard, "\"type\":\"button\",\"action_id\":\"open2\",\"block_id\":\"c2\",\"value\":\"2\""));
    char trig[80] = "";
    oa_take(heard, "\"trigger_id\":\"", "\"", trig, sizeof trig);
    app_ack(ws, heard, NULL);
    /* Feedback: the value of the button pressed; one not theirs refused. */
    CHECK(app_act(a, OCW_APP_SURFACE_MESSAGE, ch, mid, 0, 1, 0, "down") == 0);
    pass_ms(10);
    CHECK(wg_heard(ws, heard, sizeof heard) > 0 &&
          strstr(heard, "\"type\":\"feedback_buttons\",\"action_id\":\"rate\",\"block_id\":\"fb\",\"value\":\"down\""));
    app_ack(ws, heard, NULL);
    CHECK(app_act(a, OCW_APP_SURFACE_MESSAGE, ch, mid, 0, 1, 0, "sideways") == 0);
    CHECK(app_told(a, bot, "Standup cannot take that."));
    CHECK(wg_heard(ws, heard, sizeof heard) == 0);
    /* The icon button shown to alice: its value. Another value, refused. */
    CHECK(app_act(a, OCW_APP_SURFACE_MESSAGE, ch, mid, 0, 1, 1, "") == 0);
    pass_ms(10);
    CHECK(wg_heard(ws, heard, sizeof heard) > 0 && strstr(heard, "\"type\":\"icon_button\",\"action_id\":\"del\",\"block_id\":\"fb\",\"value\":\"d1\""));
    app_ack(ws, heard, NULL);
    CHECK(app_act(a, OCW_APP_SURFACE_MESSAGE, ch, mid, 0, 1, 1, "d2") == 0);
    CHECK(app_told(a, bot, "Standup cannot take that."));
    /* The one shown only to someone else: refused, the app not asked. */
    CHECK(app_act(a, OCW_APP_SURFACE_MESSAGE, ch, mid, 0, 1, 2, "") == 0);
    CHECK(app_told(a, bot, "Standup cannot take that."));
    CHECK(wg_heard(ws, heard, sizeof heard) == 0);

    /* Inside a layout: a button in a container's actions, and a data table's
     * action cell, counted in reading order; each reaches the app with the
     * block that holds it. */
    static const char NESTED[] = "[{\"type\":\"layout\",\"block_id\":\"lay\",\"label\":\"Hosts\",\"rows\":[{\"items\":[{\"block\":{\"type\":\"container\",\"block_id\":\"box\",\"title\":{\"type\":\"plain_text\",\"text\":\"Box\"},\"child_blocks\":[{\"type\":\"actions\",\"block_id\":\"deep\",\"elements\":[{\"type\":\"button\",\"action_id\":\"deep_go\",\"value\":\"g\",\"text\":{\"type\":\"plain_text\",\"text\":\"Go\"}}]}]}},{\"block\":{\"type\":\"data_table\",\"block_id\":\"tbl\",\"caption\":\"Hosts\",\"rows\":[[{\"type\":\"raw_text\",\"text\":\"Host\"},{\"type\":\"raw_text\",\"text\":\"Act\"}],[{\"type\":\"raw_text\",\"text\":\"web1\"},{\"type\":\"action_cell\",\"element\":{\"type\":\"button\",\"action_id\":\"row_open\",\"value\":\"r1\",\"text\":{\"type\":\"plain_text\",\"text\":\"Open\"}}}]]}}]}]}]";
    snprintf(body, sizeof body, "{\"channel\":\"C%llu\",\"text\":\"Nested\",\"blocks\":%s}", (unsigned long long)ch, NESTED);
    CHECK(api_call("POST", "chat.postMessage", bot_token, API_JSON, body, NULL, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
    CHECK(read_type(a, OCW_MSG_BROADCAST, &hdr, &p) == 0 && ocw_decode_broadcast(&p, &bc) == OCW_OK);
    const uint64_t nid = bc.message_id;
    CHECK(read_type(a, OCW_MSG_MESSAGE_BLOCKS, &hdr, &p) == 0);
    (void)wg_heard(ws, heard, sizeof heard);
    CHECK(app_act(a, OCW_APP_SURFACE_MESSAGE, ch, nid, 0, 0, 0, "") == 0);
    pass_ms(10);
    CHECK(wg_heard(ws, heard, sizeof heard) > 0 && strstr(heard, "\"type\":\"button\",\"action_id\":\"deep_go\",\"block_id\":\"deep\",\"value\":\"g\""));
    app_ack(ws, heard, NULL);
    CHECK(app_act(a, OCW_APP_SURFACE_MESSAGE, ch, nid, 0, 0, 1, "") == 0);
    pass_ms(10);
    CHECK(wg_heard(ws, heard, sizeof heard) > 0 && strstr(heard, "\"type\":\"button\",\"action_id\":\"row_open\",\"block_id\":\"tbl\",\"value\":\"r1\""));
    char nurl[300] = "";
    oa_take(heard, "\"response_url\":\"", "\"", nurl, sizeof nurl);
    app_ack(ws, heard, NULL);
    /* Past the last element counted: nothing there, the app not asked. */
    CHECK(app_act(a, OCW_APP_SURFACE_MESSAGE, ch, nid, 0, 0, 2, "") == 0);
    CHECK(app_told(a, bot, "Standup cannot take that."));
    CHECK(wg_heard(ws, heard, sizeof heard) == 0);
    /* Its response_url replaces it with newer blocks: every reader is sent them. */
    {
        static const char TASKS[] = "{\"replace_original\":true,\"text\":\"Opened\",\"blocks\":[{\"type\":\"task_card\",\"task_id\":\"t1\","
            "\"title\":\"Open web1\",\"status\":\"complete\"}]}";
        const char *np = strstr(nurl, "/apps/response/");
        CHECK(np && oa_http("POST", np, "application/json", TASKS, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
        ocw_message_blocks mb;
        CHECK(read_type(a, OCW_MSG_MSG_EDITED, &hdr, &p) == 0);
        CHECK(read_type(a, OCW_MSG_MESSAGE_BLOCKS, &hdr, &p) == 0 && ocw_decode_message_blocks(&p, &mb) == OCW_OK && mb.message_id == nid &&
              memmem(mb.blocks.ptr, mb.blocks.len, "\"type\":\"task_card\"", 18) != NULL);
    }

    /* A rich text input in a modal: its words as a rich text block. */
    static const char MODAL[] = "{\"type\":\"modal\",\"callback_id\":\"rt_cb\",\"title\":{\"type\":\"plain_text\",\"text\":\"Notes\"},"
        "\"submit\":{\"type\":\"plain_text\",\"text\":\"Save\"},\"blocks\":[{\"type\":\"input\",\"block_id\":\"notes\","
        "\"label\":{\"type\":\"plain_text\",\"text\":\"Notes\"},\"element\":{\"type\":\"rich_text_input\",\"action_id\":\"rt\"}}]}";
    snprintf(body, sizeof body, "{\"trigger_id\":\"%s\",\"view\":%s}", trig, MODAL);
    CHECK(api_call("POST", "views.open", bot_token, API_JSON, body, NULL, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
    uint64_t v = 0;
    char vt[4096];
    CHECK(app_view_got(a, OCW_APP_VIEW_OPEN, &v, vt, sizeof vt) && v);
    CHECK(app_submit(a, v, 0, "0\x1f" "0\x1f" "Hello *there*") == 0);
    pass_ms(10);
    CHECK(wg_heard(ws, heard, sizeof heard) > 0 && strstr(heard, "\"payload\":{\"type\":\"view_submission\"") &&
          strstr(heard, "\"state\":{\"values\":{\"notes\":{\"rt\":{\"type\":\"rich_text_input\",\"rich_text_value\":{\"type\":\"rich_text\","
                        "\"elements\":[{\"type\":\"rich_text_section\",\"elements\":[{\"type\":\"text\",\"text\":\"Hello *there*\"}]}]}}}}}"));
    app_ack(ws, heard, "{\"response_action\":\"clear\"}");
    CHECK(app_view_got(a, OCW_APP_VIEW_CLEAR, NULL, NULL, 0));
}

/* ---- an in-workspace app, run here (APPS.md §10, §11) ------------------- */

/* Its outbound requests, recorded and answered in place. */
static char g_rt_sent[2][600];
static int  g_rt_nsent;
static int rt_sender(void *ctx, const char *method, const char *url, const char *ctype, const char *body, size_t len,
                     const char *headers, int timeout_ms, int *status, char **out_ctype, char **out, size_t *out_len) {
    (void)ctx; (void)ctype; (void)headers; (void)timeout_ms;
    snprintf(g_rt_sent[g_rt_nsent & 1], sizeof g_rt_sent[0], "%s %s %.*s", method, url, (int)len, body ? body : "");
    g_rt_nsent++;
    *status = 200;
    *out_ctype = strdup("application/json");
    *out = strdup(strstr(url, "/token") ? "{\"access_token\":\"tok-abc\",\"refresh_token\":\"ref-1\",\"expires_in\":3600}"
                                        : "{\"on_call\":\"dana\"}");
    *out_len = strlen(*out);
    return 0;
}

/* Until the app's workers are idle for a moment: what they asked done. */
static void rt_settle(void) {
    for (int i = 0; i < 200 && ocd_netloop_seam_apprt_wait(g_d->t, 300); i++) { /* while they keep calling */ }
}
/* Until `sql` answers `want`, the workers' calls served meanwhile. */
static int rt_until(const char *sql, int want) {
    for (int i = 0; i < 100; i++) {
        if (main_db_int(sql) == want) return 1;
        (void)ocd_netloop_seam_apprt_wait(g_d->t, 100);
    }
    return main_db_int(sql) == want;
}
/* An HTTP request whose answer the app gives: its status, the answer in `out`. */
static int rt_http(const char *verb, const char *path, const char *ctype, const char *body, char *out, size_t cap) {
    client h;
    if (http_seam_open(&h) != 0) return -1;
    char req[2048], ct[96] = "";
    if (ctype) snprintf(ct, sizeof ct, "Content-Type: %s\r\n", ctype);
    int rn = snprintf(req, sizeof req, "%s %s HTTP/1.1\r\nHost: x\r\n%sContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
                      verb, path, ct, body ? strlen(body) : 0, body ? body : "");
    int st = -1;
    out[0] = '\0';
    if (rn > 0 && (size_t)rn < sizeof req && send_frame(&h, (const uint8_t *)req, (size_t)rn) == 0) {
        for (int i = 0; i < 100 && !http_read_response(&h, out, cap); i++) (void)ocd_netloop_seam_apprt_wait(g_d->t, 100);
        if (strncmp(out, "HTTP/1.1 ", 9) == 0) st = atoi(out + 9);
    }
    client_close(&h);
    return st;
}

static uint8_t *inws_package(const char *mf, const char *js, size_t *len) {
    int fd = memfd_create("pkg", MFD_CLOEXEC), out = memfd_create("signed", MFD_CLOEXEC);
    ocd_tgz *t = ocd_tgz_create(fd, 0);
    ocd_tgz_file(t, "manifest.json", strlen(mf));
    ocd_tgz_data(t, mf, strlen(mf));
    ocd_tgz_file(t, "main.js", strlen(js));
    ocd_tgz_data(t, js, strlen(js));
    ocd_tgz_finish(t);
    ocd_tgz_free(t);
    lseek(fd, 0, SEEK_SET);
    ocd_apppkg p;
    uint8_t *b = NULL;
    if (ocd_apppkg_read(fd, &p, NULL, 0) == 0) {
        if (ocd_apppkg_write_signed(out, &p, testpki_leaf_key(1), NULL, 0) == 0) {
            off_t n = lseek(out, 0, SEEK_END);
            b = malloc((size_t)n);
            lseek(out, 0, SEEK_SET);
            *len = b ? (size_t)read(out, b, (size_t)n) : 0;
        }
        ocd_apppkg_free(&p);
    }
    close(fd); close(out);
    return b;
}

static int set_secret_frame(client *c, uint64_t install, const char *name, const char *value) {
    uint8_t buf[512]; ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_app_secret m = { install, ocw_slice_str(name), ocw_slice_str(value) };
    return ocw_encode_set_app_secret(&w, OCW_PROTOCOL_VERSION, &m) == OCW_OK ? send_frame(c, buf, w.len) : -1;
}

/* An in-workspace app installed and run here: loaded once approved; its
 * command answered and its posts made as its bot; a message in a channel
 * reaching its listener, the delivery done; its store and secret; an
 * outbound request to its host; its inbound webhook; its schedule; a person
 * connecting an account to it through the daemon's pages, its token then the
 * app's to use, and the connection listed and ended over the wire. */
static void test_inws_app_wire(void) {
    char cfgerr[160], mode_was[32];
    const char *was = getenv("OPENCHIME_MODE");
    snprintf(mode_was, sizeof mode_was, "%s", was ? was : "");
    setenv("OPENCHIME_MODE", "development", 1);
    setenv("OPENCHIME_DEV_HARNESS_RESOLVE", "api.pager.example=93.184.216.34,pager.example=93.184.216.36", 1);
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    ocd_apphost *host = ocd_apphost_new(ocd_netloop_apprt_loop, NULL);
    ocd_apprt_limits l;
    ocd_apprt_limits_default(&l, 1);
    ocd_apprt_host ah = { host, ocd_apphost_call, ocd_netloop_apprt_quarantined, ocd_netloop_apprt_done, ocd_apprt_prelude(), ocd_apprt_prelude_python() };
    ocd_apprt *rt = host ? ocd_apprt_new(&l, &ah) : NULL;
    CHECK(rt != NULL);
    if (!rt) { ocd_apphost_free(host); return; }
    ocd_apphost_set_sender(host, rt_sender, NULL);
    ocd_netloop_set_apprt(rt, host);
    daemon_t own;
    CHECK(own_begin(&own, "itest_inws.db") == 0);
    if (!own.dbw) { ocd_netloop_set_apprt(NULL, NULL); ocd_apprt_free(rt); ocd_apphost_free(host); return; }
    uint8_t fk[OCD_FACTOR_KEY_LEN];
    memset(fk, 0x5a, sizeof fk);
    ocd_dbwriter_set_factor_key(own.dbw, fk);
    CHECK(ocd_dbwriter_register_local(own.dbw, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB) != 0);
    CHECK(ocd_apppkg_seam_trust(testpki_leaf_key(1)) == 0);
    client a;
    uint64_t ua = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    static const char MF[] = "{\"schema\":1,\"id\":\"pager\",\"name\":\"Pager\",\"description\":\"Pages whoever is on call.\","
        "\"version\":\"1.0.0\",\"developer\":{\"name\":\"Ops\",\"email\":\"ops@example.org\"},\"type\":\"in-workspace\","
        "\"scopes\":[\"chat:write\",\"chat:write.public\",\"commands\",\"channels:history\"],\"events\":[\"message\"],"
        "\"commands\":[{\"name\":\"page\",\"description\":\"Page someone\",\"scope\":\"workspace\"},"
        "{\"name\":\"connect\",\"description\":\"Connect Pager\",\"scope\":\"workspace\"}],"
        "\"entry\":\"main.js\",\"outbound_hosts\":[\"api.pager.example\"],"
        "\"secrets\":[{\"name\":\"PAGER_KEY\",\"description\":\"The paging service's key\"}],"
        "\"schedules\":[{\"name\":\"tick\",\"every\":60}],\"inbound_webhook\":true,"
        "\"auth_providers\":[{\"id\":\"pager\",\"name\":\"Pager\",\"authorize_url\":\"https://pager.example/auth\","
        "\"token_url\":\"https://pager.example/token\",\"scopes\":[\"read\"]}]}";
    static const char JS[] =
        "app.command('/page', async ({ command, ack, client }) => {\n"
        "  const key = await app.secrets.get('PAGER_KEY');\n"
        "  const r = await app.fetch('https://api.pager.example/v1/oncall', { method: 'POST', body: 'key-length=' + key.length });\n"
        "  const who = (await r.json()).on_call;\n"
        "  const n = ((await app.store.get('pages')) || 0) + 1;\n"
        "  await app.store.set('pages', n);\n"
        "  await client.chat.postMessage({ channel: command.channel_id, text: 'Paged ' + who + ' (' + n + ')' });\n"
        "  await ack('Paging ' + command.text);\n"
        "});\n"
        "app.command('/connect', async ({ command, ack }) => {\n"
        "  let t = null;\n"
        "  try { t = await app.oauth.token({ user: command.user_id, provider: 'pager' }); } catch (e) {}\n"
        "  if (t) { await ack('Connected: ' + t.accessToken); return; }\n"
        "  await ack('Connect here: ' + await app.oauth.connectUrl({ user: command.user_id, provider: 'pager' }));\n"
        "});\n"
        "app.message('ping', async ({ say }) => { await say('pong'); });\n"
        "app.webhook(async ({ request }) => ({ status: 201, body: { got: JSON.parse(request.body).x } }));\n"
        "app.schedule('tick', async ({ client }) => { await client.chat.postMessage({ channel: 'C" "%s', text: 'tick' }); });\n";
    const uint64_t ch = sc_channel(&a, "oncall", 1);
    char js[sizeof JS + 32];
    char chs[24];
    snprintf(chs, sizeof chs, "%llu", (unsigned long long)ch);
    snprintf(js, sizeof js, JS, chs);
    size_t len = 0;
    uint8_t *pkg = inws_package(MF, js, &len);
    CHECK(pkg != NULL && ch != 0);
    ocw_header hdr; ocw_rbuf p;
    ocw_app_info info[4]; char keys[4][32];
    if (pkg) send_app_upload(&a, pkg, len);
    free(pkg);
    CHECK(read_apps(&a, info, 4, keys) == 1 && info[0].pending);
    uint8_t buf[128]; ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_decide_app d = { info[0].id, 1 };
    CHECK(ocw_encode_decide_app(&w, OCW_PROTOCOL_VERSION, &d) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_apps(&a, info, 4, keys) == 1 && !info[0].pending && info[0].runtime_on);
    const uint64_t install = info[0].id, bot = info[0].bot_user_id;
    /* Loaded on a worker once approved. */
    for (int i = 0; i < 50 && !ocd_apprt_loaded(rt, install); i++) (void)ocd_netloop_seam_apprt_wait(g_d->t, 100);
    CHECK(ocd_apprt_loaded(rt, install));

    /* Its secret, set over the wire: listed by name, never its value. */
    CHECK(set_secret_frame(&a, install, "PAGER_KEY", "k-12345") == 0);
    CHECK(read_apps(&a, info, 4, keys) == 1 && info[0].secrets_set.len == 9 && !memcmp(info[0].secrets_set.ptr, "PAGER_KEY", 9));
    CHECK(set_secret_frame(&a, install, "NOT_DECLARED", "x") == 0);
    CHECK(read_type(&a, OCW_MSG_APP_REFUSED, &hdr, &p) == 0);

    /* The command: the app reads its secret, asks its host, keeps a count,
     * posts as its bot in the channel, and its ack is what alice is told. */
    g_rt_nsent = 0;
    CHECK(app_run_frame(&a, ch, 0, 0, OCW_APP_RUN_COMMAND, "/page dana") == 0);
    rt_settle();
    CHECK(app_told(&a, bot, "Paging dana"));
    CHECK(g_rt_nsent == 1 && !strcmp(g_rt_sent[0], "POST https://api.pager.example/v1/oncall key-length=7"));
    char q[400];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE channel_id=%llu AND author_id=%llu AND CAST(body AS TEXT)='Paged dana (1)';",
             (unsigned long long)ch, (unsigned long long)bot);
    CHECK(rt_until(q, 1));
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM app_kv WHERE install_id=%llu AND key='pages' AND CAST(value AS TEXT)='1';", (unsigned long long)install);
    CHECK(main_db_int(q) == 1);

    /* A message in the channel the bot is in: its listener says pong, and the
     * delivery is done. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send sm = {0}; sm.channel_id = ch; memset(sm.idem, 0x61, OCW_IDEM_SIZE); sm.body = ocw_slice_str("ping");
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &sm) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    tick();
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE channel_id=%llu AND author_id=%llu AND CAST(body AS TEXT)='pong';",
             (unsigned long long)ch, (unsigned long long)bot);
    for (int i = 0; i < 20 && main_db_int(q) != 1; i++) { pass_ms(1000); rt_settle(); }
    CHECK(main_db_int(q) == 1);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM app_deliveries WHERE install_id=%llu;", (unsigned long long)install);
    /* Done once its outcome is written, which may want a step of the clock as
     * the reply above did: stepped, never waited out on the machine's. */
    for (int i = 0; i < 20 && main_db_int(q) != 0; i++) { rt_settle(); if (main_db_int(q) != 0) pass_ms(1000); }
    CHECK(main_db_int(q) == 0);

    /* Its inbound webhook: made over the wire, shown once; a post to it is
     * the app's to answer; a wrong address is nobody's. */
    {
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_rotate_app_hook rh = { install };
        CHECK(ocw_encode_rotate_app_hook(&w, OCW_PROTOCOL_VERSION, &rh) == OCW_OK && send_frame(&a, buf, w.len) == 0);
        CHECK(read_type(&a, OCW_MSG_APP_HOOK, &hdr, &p) == 0);
        ocw_app_hook hk;
        char path[200] = "";
        CHECK(ocw_decode_app_hook(&p, &hk) == OCW_OK && hk.install_id == install);
        const char *hp = hk.url.ptr ? memmem(hk.url.ptr, hk.url.len, "/hooks/", 7) : NULL;
        if (hp) snprintf(path, sizeof path, "%.*s", (int)(hk.url.len - (size_t)(hp - (const char *)hk.url.ptr)), hp);
        CHECK(strlen(path) == 7 + 48);
        static char resp[4096];
        CHECK(rt_http("POST", path, "application/json", "{\"x\":3}", resp, sizeof resp) == 201 && strstr(resp, "{\"got\":3}"));
        CHECK(rt_http("POST", "/hooks/00112233445566778899aabbccddeeff0011223344556677", "application/json", "{}", resp, sizeof resp) == 404);
        /* A query after the address is no part of it; an address cut short is nobody's. */
        char asked[220];
        snprintf(asked, sizeof asked, "%s?from=ci", path);
        CHECK(rt_http("POST", asked, "application/json", "{\"x\":3}", resp, sizeof resp) == 201 && strstr(resp, "{\"got\":3}"));
        CHECK(rt_http("POST", "/hooks/", NULL, NULL, resp, sizeof resp) == 404);
        CHECK(rt_http("POST", "/hooks/?", NULL, NULL, resp, sizeof resp) == 404);
    }

    /* Its schedule: not on first sight; once its interval has passed, run. */
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE channel_id=%llu AND author_id=%llu AND CAST(body AS TEXT)='tick';",
             (unsigned long long)ch, (unsigned long long)bot);
    pass_ms(31000);
    rt_settle();
    CHECK(main_db_int(q) == 0);
    pass_ms(61000);
    rt_settle();
    CHECK(rt_until(q, 1));

    /* A person's account: the app's link, the daemon's pages to the
     * provider and back, the code exchanged; then the app has its token. */
    CHECK(set_secret_frame(&a, install, "PAGER_CLIENT_ID", "client-1") == 0 && read_apps(&a, info, 4, keys) == 1);
    CHECK(set_secret_frame(&a, install, "PAGER_CLIENT_SECRET", "shh") == 0 && read_apps(&a, info, 4, keys) == 1);
    CHECK(app_run_frame(&a, ch, 0, 0, OCW_APP_RUN_COMMAND, "/connect") == 0);
    rt_settle();
    ocw_ephemeral e;
    char told[600] = "", state[64] = "";
    if (read_type(&a, OCW_MSG_EPHEMERAL, &hdr, &p) == 0 && ocw_decode_ephemeral(&p, &e) == OCW_OK)
        snprintf(told, sizeof told, "%.*s", (int)e.body.len, (const char *)e.body.ptr);
    oa_take(told, "/apps/connect/", " \"", state, sizeof state);
    CHECK(strstr(told, "Connect here: https://") && strlen(state) == 48);
    static char resp[8192];
    char path[200];
    snprintf(path, sizeof path, "/apps/connect/%s?from=mail", state);   /* a query is no part of the link */
    CHECK(rt_http("GET", path, NULL, NULL, resp, sizeof resp) == 302);
    CHECK(rt_http("GET", "/apps/connect/", NULL, NULL, resp, sizeof resp) == 404);
    snprintf(path, sizeof path, "/apps/connect/%s", state);
    CHECK(rt_http("GET", path, NULL, NULL, resp, sizeof resp) == 302);
    char loc[600] = "";
    oa_take(resp, "Location: ", "\r", loc, sizeof loc);
    CHECK(!strncmp(loc, "https://pager.example/auth?response_type=code&client_id=client-1&redirect_uri=https%3A%2F%2F", 87) &&
          strstr(loc, "%2Fapps%2Fconnect%2Freturn&state=") && strstr(loc, state) && strstr(loc, "&scope=read") && !strstr(loc, "shh"));
    snprintf(path, sizeof path, "/apps/connect/return?code=c0de&state=%s", state);
    g_rt_nsent = 0;
    CHECK(rt_http("GET", path, NULL, NULL, resp, sizeof resp) == 200 && strstr(resp, "Your Pager account is connected to Pager."));
    CHECK(g_rt_nsent == 1 && strstr(g_rt_sent[0], "POST https://pager.example/token grant_type=authorization_code&code=c0de&") &&
          strstr(g_rt_sent[0], "client_id=client-1&client_secret=shh"));
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM app_links WHERE install_id=%llu AND user_id=%llu AND provider='pager';",
             (unsigned long long)install, (unsigned long long)ua);
    CHECK(rt_until(q, 1));
    CHECK(rt_http("GET", path, NULL, NULL, resp, sizeof resp) == 404);   /* its state used once */
    CHECK(app_run_frame(&a, ch, 0, 0, OCW_APP_RUN_COMMAND, "/connect") == 0);
    rt_settle();
    CHECK(app_told(&a, bot, "Connected: tok-abc"));
    /* Listed, and ended, over the wire. */
    {
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_app_links_get lg = { 0 };
        CHECK(ocw_encode_app_links_get(&w, OCW_PROTOCOL_VERSION, &lg) == OCW_OK && send_frame(&a, buf, w.len) == 0);
        CHECK(read_type(&a, OCW_MSG_APP_LINKS, &hdr, &p) == 0);
        ocw_app_link_entry le[4]; uint8_t all = 1; uint16_t n = 0;
        CHECK(ocw_decode_app_links(&p, &all, le, 4, &n) == OCW_OK && n == 1 && !all && le[0].install_id == install && le[0].user_id == ua);
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_app_link_revoke lr = { install, ua, ocw_slice_str("pager") };
        CHECK(ocw_encode_app_link_revoke(&w, OCW_PROTOCOL_VERSION, &lr) == OCW_OK && send_frame(&a, buf, w.len) == 0);
        CHECK(read_type(&a, OCW_MSG_APP_LINKS, &hdr, &p) == 0 && ocw_decode_app_links(&p, &all, le, 4, &n) == OCW_OK && n == 0);
        CHECK(main_db_int(q) == 0);
    }

    /* Turned off: its commands are no longer anyone's. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_app_runtime off = { install, 0 };
    CHECK(ocw_encode_set_app_runtime(&w, OCW_PROTOCOL_VERSION, &off) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_apps(&a, info, 4, keys) == 1 && !info[0].runtime_on);
    rt_settle();
    CHECK(app_run_frame(&a, ch, 0, 0, OCW_APP_RUN_COMMAND, "/page dana") == 0);
    rt_settle();
    CHECK(app_told(&a, 0, "No app has the command /page."));

    client_close(&a);
    own_end(&own);
    ocd_netloop_set_apprt(NULL, NULL);
    ocd_apprt_free(rt);
    ocd_apphost_free(host);
    unsetenv("OPENCHIME_DEV_HARNESS_RESOLVE");
    if (mode_was[0]) setenv("OPENCHIME_MODE", mode_was, 1); else unsetenv("OPENCHIME_MODE");
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
}

/* An app's slash commands and shortcuts (APPS.md §6), over Socket Mode: the
 * commands usable in a conversation, "/name" where one app alone has it; a
 * run reaching the app as Slack's slash_commands envelope, its answer
 * posted by the bot in a public channel; its response_url good five times;
 * silence past three seconds told to the person; a channel-scoped command
 * only where the bot is; a global shortcut as an "interactive" envelope. */
static void test_app_commands_wire(void) {
    daemon_t own;
    CHECK(own_begin(&own, "itest_appcmd.db") == 0);
    if (!own.dbw) return;
    CHECK(ocd_dbwriter_register_local(own.dbw, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB) != 0);
    CHECK(ocd_apppkg_seam_trust(testpki_leaf_key(1)) == 0);
    client a;
    uint64_t ua = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    static const char MF[] = "{\"schema\":1,\"id\":\"standup\",\"name\":\"Standup\",\"description\":\"Daily updates.\","
        "\"version\":\"1.0.0\",\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"external\","
        "\"delivery\":\"socket\",\"scopes\":[\"chat:write\",\"chat:write.public\",\"commands\",\"chat:write.customize\"],"
        "\"commands\":[{\"name\":\"standup\",\"description\":\"Post an update\",\"usage_hint\":\"[today]\",\"scope\":\"workspace\"},"
        "{\"name\":\"deploy\",\"description\":\"Ship it\",\"scope\":\"channel\"},"
        "{\"name\":\"me\",\"description\":\"Not yours\",\"scope\":\"workspace\"}],"
        "\"shortcuts\":[{\"callback_id\":\"new_update\",\"name\":\"New update\",\"description\":\"Start one\",\"type\":\"global\"}]}";
    size_t len = 0;
    uint8_t *pkg = app_wire_package(MF, 0, &len);
    CHECK(pkg != NULL);
    if (!pkg) { own_end(&own); return; }
    ocw_header hdr; ocw_rbuf p;
    ocw_app_info info[4]; char keys[4][32];
    send_app_upload(&a, pkg, len);
    free(pkg);
    CHECK(read_apps(&a, info, 4, keys) == 1 && info[0].pending);
    uint8_t buf[128]; ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_decide_app d = { info[0].id, 1 };
    CHECK(ocw_encode_decide_app(&w, OCW_PROTOCOL_VERSION, &d) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_APP_SECRETS, &hdr, &p) == 0);
    ocw_app_secrets sec;
    CHECK(ocw_decode_app_secrets(&p, &sec) == OCW_OK && sec.app_level_token.len > 5);
    const uint64_t install = sec.install_id;
    char app_token[96], bot_token[96];
    snprintf(bot_token, sizeof bot_token, "%.*s", (int)sec.bot_token.len, (const char *)sec.bot_token.ptr);
    snprintf(app_token, sizeof app_token, "%.*s", (int)sec.app_level_token.len, (const char *)sec.app_level_token.ptr);
    CHECK(read_apps(&a, info, 4, keys) == 1);
    const uint64_t bot = info[0].bot_user_id;
    const uint64_t ch = sc_channel(&a, "updates", 1);
    CHECK(ch != 0 && bot != 0);

    /* Listed here: /standup by its name, /me only as /standup/me, and no
     * /deploy while the bot is not in it; the shortcut beside them. */
    static ocw_app_command_entry ce[8];
    int n = app_cmds_get(&a, ch, ce, 8);
    int seen = 0;
    for (int i = 0; i < n; i++) {
        char nm[64]; snprintf(nm, sizeof nm, "%.*s", (int)ce[i].name.len, (const char *)ce[i].name.ptr);
        if (ce[i].kind == OCW_APP_RUN_COMMAND && !strcmp(nm, "standup"))
            seen |= (ce[i].alias && ce[i].install_id == install && ce[i].bot_user_id == bot && ce[i].usage_hint.len == 7) ? 1 : 0x100;
        if (ce[i].kind == OCW_APP_RUN_COMMAND && !strcmp(nm, "me")) seen |= ce[i].alias ? 0x100 : 2;
        if (ce[i].kind == OCW_APP_RUN_COMMAND && !strcmp(nm, "deploy")) seen |= 0x100;
        if (ce[i].kind == OCW_APP_RUN_GLOBAL && ce[i].callback_id.len == 10) seen |= 4;
    }
    CHECK(n == 3 && seen == 7);

    static char resp[65536];
    char wspath[200] = "";
    CHECK(app_ws_address(app_token, wspath, sizeof wspath) == 0);
    client ws;
    CHECK(app_ws_open(&ws, wspath, resp, sizeof resp) == 0 && strstr(resp, "\"type\":\"hello\""));

    /* Nothing by that name; and a channel-scoped one where the bot is not. */
    CHECK(app_run_frame(&a, ch, 0, 0, OCW_APP_RUN_COMMAND, "/nothing here") == 0);
    CHECK(app_told(&a, 0, "No app has the command /nothing."));
    CHECK(app_run_frame(&a, ch, 0, 0, OCW_APP_RUN_COMMAND, "/me waves") == 0);
    CHECK(app_told(&a, 0, "/me is a message's own"));
    CHECK(app_run_frame(&a, ch, 0, 0, OCW_APP_RUN_COMMAND, "/deploy web") == 0);
    CHECK(app_told(&a, bot, "/deploy works only where Standup is a member."));
    CHECK(wg_heard(&ws, resp, sizeof resp) == 0);

    /* Run: the app hears it as Slack sends a slash command. */
    CHECK(app_run_frame(&a, ch, 0, 0, OCW_APP_RUN_COMMAND, "/standup today went well") == 0);
    pass_ms(10);
    char want[80], eid[64] = "", rurl[300] = "", trig[80] = "";
    snprintf(want, sizeof want, "\"channel_id\":\"C%llu\"", (unsigned long long)ch);
    CHECK(wg_heard(&ws, resp, sizeof resp) > 0 && strstr(resp, "\"type\":\"slash_commands\"") &&
          strstr(resp, "\"accepts_response_payload\":true") && strstr(resp, "\"command\":\"/standup\"") &&
          strstr(resp, "\"text\":\"today went well\"") && strstr(resp, want) && strstr(resp, "\"channel_name\":\"updates\"") &&
          strstr(resp, "\"user_name\":\"alice\""));
    oa_take(resp, "\"envelope_id\":\"", "\"", eid, sizeof eid);
    oa_take(resp, "\"response_url\":\"", "\"", rurl, sizeof rurl);
    oa_take(resp, "\"trigger_id\":\"", "\"", trig, sizeof trig);
    const char *rp = strstr(rurl, "/apps/response/");
    CHECK(strlen(eid) == 36 && strncmp(rurl, "https://", 8) == 0 && rp && strlen(rp) == 15 + 48 && strchr(trig, '.'));
    /* Its answer, in the channel: posted by the bot, which joins it. */
    char ack[300];
    int an = snprintf(ack, sizeof ack, "{\"envelope_id\":\"%s\",\"payload\":{\"text\":\"Update posted\",\"response_type\":\"in_channel\"}}", eid);
    CHECK(send_frame(&ws, (const uint8_t *)ack, (size_t)an) == 0);
    char q[300];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE channel_id=%llu AND author_id=%llu AND CAST(body AS TEXT)='Update posted';",
             (unsigned long long)ch, (unsigned long long)bot);
    CHECK(main_db_int(q) == 1);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM channel_members WHERE channel_id=%llu AND user_id=%llu;",
             (unsigned long long)ch, (unsigned long long)bot);
    CHECK(main_db_int(q) == 1);
    /* Its trigger, used too late: expired_trigger_id. */
    {
        char vb[600];
        pass_ms(OCD_APP_TRIGGER_MS + 100);
        snprintf(vb, sizeof vb, "{\"trigger_id\":\"%s\",\"view\":{\"type\":\"modal\",\"title\":{\"type\":\"plain_text\","
                 "\"text\":\"Late\"},\"blocks\":[]}}", trig);
        CHECK(api_call("POST", "views.open", bot_token, API_JSON, vb, NULL, resp, sizeof resp) == 200 &&
              strstr(resp, "\"error\":\"expired_trigger_id\""));
    }
    /* Its response_url: five more, each only to alice; then expired. */
    if (rp) {
        for (int k = 0; k < 5; k++) {
            char body[80];
            snprintf(body, sizeof body, "{\"text\":\"later %d\"}", k);
            CHECK(oa_http("POST", rp, "application/json", body, resp, sizeof resp) == 200 && strstr(resp, "\"ok\":true"));
            snprintf(body, sizeof body, "later %d", k);
            CHECK(app_told(&a, bot, body));
        }
        CHECK(oa_http("POST", rp, "application/json", "{\"text\":\"once more\"}", resp, sizeof resp) == 404 &&
              strstr(resp, "\"error\":\"expired_url\""));
        CHECK(oa_http("POST", "/apps/response/00112233445566778899aabbccddeeff0011223344556677", "application/json",
                      "{\"text\":\"x\"}", resp, sizeof resp) == 404);
    }
    /* In it now, /deploy is listed, and runs. */
    n = app_cmds_get(&a, ch, ce, 8);
    CHECK(n == 4);
    /* Unanswered for three seconds: alice is told, from the app. */
    CHECK(app_run_frame(&a, ch, 0, 0, OCW_APP_RUN_COMMAND, "/standup/deploy web") == 0);
    pass_ms(10);
    CHECK(wg_heard(&ws, resp, sizeof resp) > 0 && strstr(resp, "\"command\":\"/deploy\"") && strstr(resp, "\"text\":\"web\""));
    pass_ms(OCD_APPSOCK_ACK_MS + 100);
    CHECK(app_told(&a, bot, "Standup did not answer in time."));
    app_options_wire(&a, &ws, bot_token, ch, bot);
    /* The global shortcut: an interaction, with a trigger and no channel. */
    CHECK(app_run_frame(&a, ch, 0, install, OCW_APP_RUN_GLOBAL, "new_update") == 0);
    pass_ms(10);
    CHECK(wg_heard(&ws, resp, sizeof resp) > 0 && strstr(resp, "\"type\":\"interactive\"") &&
          strstr(resp, "\"payload\":{\"type\":\"shortcut\",") && strstr(resp, "\"callback_id\":\"new_update\"") &&
          strstr(resp, "\"trigger_id\":\"") && strstr(resp, "\"accepts_response_payload\":false"));
    CHECK(app_run_frame(&a, ch, 0, install, OCW_APP_RUN_GLOBAL, "gone_one") == 0);
    CHECK(app_told(&a, 0, "That shortcut is no longer there."));
    app_interactions_wire(&a, &ws, bot_token, ch, bot, ua);
    app_newer_blocks_wire(&a, &ws, bot_token, ch, bot, ua);
    /* The shortcut never acknowledged, its connection gone: alice is told. */
    client_close(&ws);
    pass_ms(100);
    CHECK(app_told(&a, bot, "Standup could not be reached."));
    /* Not connected: said so at once. */
    CHECK(app_run_frame(&a, ch, 0, 0, OCW_APP_RUN_COMMAND, "/standup") == 0);
    CHECK(app_told(&a, bot, "Standup is not connected."));
    app_blocks_wire(&a, bot_token, ch, bot, ua);
    app_newer_blocks_api(&a, bot_token, ch, ua);
    client_close(&a);
    db_unlink("itest_appcmd.db");
    own_end(&own);
}

static void test_oauth_wire(void) {
    setenv("OPENCHIME_MCP", "on", 1);
    unsetenv("OPENCHIME_MCP_CONNECTIONS");
    char cfgerr[256];
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    ocd_netloop_seam_oauth_documents(1);
    daemon_t own;
    CHECK(own_begin(&own, "itest_oauth.db") == 0);
    ocd_dbwriter *dbw = own.dbw;
    if (!dbw) { unsetenv("OPENCHIME_MCP"); return; }
    CHECK(ocd_dbwriter_register_local(dbw, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB) != 0);
    CHECK(ocd_dbwriter_register_local(dbw, "bob", "pw-bob", OCW_ROLE_MEMBER, PW_KIB) != 0);
    CHECK(ocd_dbwriter_register_local(dbw, "carol", "pw-carol", OCW_ROLE_MEMBER, PW_KIB) != 0);
    static char resp[65536];
    char access[64] = "", refresh[64] = "";

    /* The documents, and the challenge that points to them. */
    CHECK(oa_http("GET", "/.well-known/oauth-protected-resource", NULL, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"resource\":\"https://x/mcp\"") && strstr(resp, "\"authorization_servers\":[\"https://x\"]"));   /* contract: RFC 9728 */
    CHECK(oa_http("GET", "/.well-known/oauth-protected-resource/mcp", NULL, NULL, resp, sizeof resp) == 200);
    CHECK(oa_http("GET", "/.well-known/oauth-authorization-server", NULL, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"issuer\":\"https://x\"") && strstr(resp, "\"code_challenge_methods_supported\":[\"S256\"]") &&
          strstr(resp, "\"token_endpoint\":\"https://x/oauth/token\"") &&
          strstr(resp, "\"client_id_metadata_document_supported\":true"));   /* contract: RFC 8414 and the MCP revision */
    CHECK(mcp_call("POST", NULL, "tools/list", NULL, "", resp, sizeof resp) == 401);
    CHECK(strstr(resp, "WWW-Authenticate: Bearer resource_metadata=\"https://x/.well-known/oauth-protected-resource\"") != NULL);   /* contract: RFC 9728 §5.1 */

    /* A registration. */
    CHECK(oa_http("POST", "/oauth/register", "application/json",
                  "{\"client_name\":\"Desk AI\",\"redirect_uris\":[\"http://evil.example/cb\"]}", resp, sizeof resp) == 400);
    CHECK(oa_http("POST", "/oauth/register", "application/json",
                  "{\"client_name\":\"Desk AI\",\"redirect_uris\":[\"http://127.0.0.1:4000/cb\"],\"token_endpoint_auth_method\":\"none\"}",
                  resp, sizeof resp) == 201);
    char client_id[64] = "";
    oa_take(resp, "\"client_id\":\"", "\"", client_id, sizeof client_id);
    CHECK(strncmp(client_id, "occl_", 5) == 0);

    /* The page refuses what is wrong in place, never redirecting. */
    CHECK(oa_http("GET", "/oauth/authorize?response_type=code&client_id=occl_x&redirect_uri=" OA_CB
                  "&code_challenge=" OA_CH "&code_challenge_method=S256&state=s&resource=https%3A%2F%2Felsewhere%2Fmcp",
                  NULL, NULL, resp, sizeof resp) == 400);
    CHECK(strstr(resp, "Location:") == NULL && strstr(resp, "<script") == NULL);
    CHECK(oa_http("GET", "/oauth/authorize?response_type=code&client_id=occl_nobody&redirect_uri=" OA_CB
                  "&code_challenge=" OA_CH "&code_challenge_method=S256&state=s&resource=" OA_RES,
                  NULL, NULL, resp, sizeof resp) == 400);
    CHECK(strstr(resp, "Location:") == NULL);

    /* bob, alice and carol signed in; alice and bob share a DM; bob and carol an encrypted one. */
    client a, b, cc;
    uint64_t ua = 0, ub = 0, uc = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(seam_open(&b) == 0 && do_handshake(&b) == 0 && do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(seam_open(&cc) == 0 && do_handshake(&cc) == 0 && do_auth(&cc, "carol", "pw-carol", &uc) == 0);
    uint8_t buf[512]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_open_dm od = { ub };
    CHECK(ocw_encode_open_dm(&w, OCW_PROTOCOL_VERSION, &od) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    ocw_channel_info ci; CHECK(ocw_decode_channel_info(&p, &ci) == OCW_OK);
    uint64_t dm = ci.channel_id;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s = {0}; s.channel_id = dm; memset(s.idem, 0x61, OCW_IDEM_SIZE); s.body = ocw_slice_str("hi bob, from alice");
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_BROADCAST, &hdr, &p) == 0);
    sqlite3 *db = NULL;
    CHECK(sqlite3_open_v2(tpath("itest_oauth.db"), &db, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK);
    sqlite3_busy_timeout(db, 5000);
    char q[400];
    snprintf(q, sizeof q, "INSERT INTO channels(id,kind,is_public,created_at_ms,dm_key,e2e) VALUES(9301,'dm',0,1,'e2e-test',1);"
             "INSERT INTO channel_members(channel_id,user_id,joined_at_ms) VALUES(9301,%llu,1),(9301,%llu,1);",
             (unsigned long long)ub, (unsigned long long)uc);
    CHECK(sqlite3_exec(db, q, NULL, NULL, NULL) == SQLITE_OK);

    /* The flow: the page names the client and a code; bob approves it in the
     * app; the page sends him back with a code and the state; it is exchanged once. */
    char request[64], code[16], page[8192];
    CHECK(oa_authorize(client_id, request, code, page, sizeof page) == 200);
    CHECK(strstr(page, "Desk AI") && strlen(code) == 8 && strncmp(request, "ocrq_", 5) == 0);
    CHECK(strstr(page, "http-equiv=\"refresh\" content=\"3;") && !strstr(page, "<script") && !strstr(page, "<form"));   /* contract: HTML's refresh, no script, no form */
    snprintf(q, sizeof q, "/oauth/authorize?request=%s&code=%s", request, code);
    CHECK(oa_http("GET", q, NULL, NULL, resp, sizeof resp) == 200);   /* still waiting */
    CHECK(strstr(resp, "Desk AI") != NULL);
    CHECK(oa_approve(&b, "BBBB-BBBB", 1, 30) == OCW_ERR_UNKNOWN_CODE);
    CHECK(oa_approve(&b, code, 1, 30) == 0);
    CHECK(oa_http("GET", q, NULL, NULL, resp, sizeof resp) == 302);
    char loc[600], authcode[64];
    oa_take(resp, "Location: ", "\r", loc, sizeof loc);
    oa_take(loc, "code=", "&", authcode, sizeof authcode);
    CHECK(strncmp(loc, "http://127.0.0.1:4000/cb?code=ocac_", 35) == 0 && strstr(loc, "&state=st%2042") &&
          strstr(loc, "&iss=https%3A%2F%2Fx"));   /* contract: RFC 6749 §4.1.2, RFC 9207 */
    char form[1200];
    snprintf(form, sizeof form, "grant_type=authorization_code&code=%s&code_verifier=" OA_VER "x&redirect_uri=%s"
             "&client_id=%s&resource=%s", authcode, OA_CB, client_id, OA_RES);
    CHECK(oa_token(form, NULL, NULL) == 400);                          /* the wrong verifier spends it */
    snprintf(form, sizeof form, "grant_type=authorization_code&code=%s&code_verifier=" OA_VER "&redirect_uri=%s"
             "&client_id=%s&resource=%s", authcode, OA_CB, client_id, OA_RES);
    CHECK(oa_token(form, NULL, NULL) == 400);
    CHECK(oa_connect(&b, client_id, 30, access, refresh) == 0);
    CHECK(strncmp(access, "ocpa_", 5) == 0 && strncmp(refresh, "ocpr_", 5) == 0);   /* contract: the prefixes */
    /* A person's own AI client's token is not an agent's: the Pulse API refuses it. */
    CHECK(api_call("POST", "auth.test", access, API_FORM, "", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"ok\":false") && strstr(resp, "\"error\":\"invalid_auth\""));

    /* As bob: his channels and his DM by the other's handle, never the encrypted DM. */
    CHECK(mcp_call("POST", access, "tools/list", NULL, "", resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"#general\"") && strstr(resp, "\"@alice\"") && !strstr(resp, "\"@carol\""));
    CHECK(mcp_call("POST", access, "tools/call", "read_history",
                   "\"name\":\"read_history\",\"arguments\":{\"channel\":\"@alice\"}", resp, sizeof resp) == 200);
    CHECK(strstr(resp, "hi bob, from alice") != NULL);   /* contract: the message alice sent */
    CHECK(mcp_call("POST", access, "tools/call", "read_history",
                   "\"name\":\"read_history\",\"arguments\":{\"channel\":\"@carol\"}", resp, sizeof resp) == 200);
    CHECK(strstr(resp, "no such conversation") != NULL);   /* contract: the same words whether it exists or not */
    CHECK(mcp_call("POST", access, "tools/call", "post",
                   "\"name\":\"post\",\"arguments\":{\"channel\":\"@alice\",\"text\":\"drafted for bob\"}", resp, sizeof resp) == 200);
    CHECK(read_type(&a, OCW_MSG_BROADCAST, &hdr, &p) == 0);
    ocw_broadcast bc; CHECK(ocw_decode_broadcast(&p, &bc) == OCW_OK);
    CHECK(bc.author_id == ub && bc.via.len == 7 && memcmp(bc.via.ptr, "Desk AI", 7) == 0);   /* contract: the approved name */
    CHECK(mcp_call("POST", access, "tools/call", "read_history",
                   "\"name\":\"read_history\",\"arguments\":{\"channel\":\"@alice\"}", resp, sizeof resp) == 200);
    CHECK(strstr(resp, "drafted for bob") != NULL);
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE family=5 AND detail LIKE 'client=Desk AI%'") >= 4);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM audit_log WHERE family=5 AND actor_id=%llu AND detail LIKE '%%ocp%%';", (unsigned long long)ub);
    CHECK(mcp_scalar(db, q) == 0);

    /* Refresh: a new pair; the old refresh token, once used, is refused. */
    char access2[64] = "", refresh2[64] = "";
    snprintf(form, sizeof form, "grant_type=refresh_token&refresh_token=%s&client_id=%s", refresh, client_id);
    CHECK(oa_token(form, access2, refresh2) == 200 && access2[0] && strcmp(refresh2, refresh) != 0);
    CHECK(oa_token(form, NULL, NULL) == 400);
    /* An access token past its hour. */
    CHECK(sqlite3_exec(db, "UPDATE mcp_access_tokens SET expires_at_ms=1;", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(mcp_call("POST", access2, "tools/list", NULL, "", resp, sizeof resp) == 401);
    snprintf(form, sizeof form, "grant_type=refresh_token&refresh_token=%s&client_id=%s", refresh2, client_id);
    CHECK(oa_token(form, access2, refresh2) == 200);
    CHECK(mcp_call("POST", access2, "tools/list", NULL, "", resp, sizeof resp) == 200);

    /* bob's list, and his revoke: the client's next request is refused. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_list_connections lc = { 0 };
    CHECK(ocw_encode_list_connections(&w, OCW_PROTOCOL_VERSION, &lc) == OCW_OK && send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_CONNECTION_LIST, &hdr, &p) == 0);
    ocw_connection_entry ents[8]; uint16_t n = 0; uint8_t all = 0;
    CHECK(ocw_decode_connection_list(&p, &all, ents, 8, &n) == OCW_OK && n == 1 && ents[0].user_id == ub &&
          ents[0].lifetime_days == 30 && ents[0].last_used_at_ms > 0);
    uint64_t bob_conn = n ? ents[0].connection_id : 0;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_revoke_connection rv = { bob_conn, 0 };
    CHECK(ocw_encode_revoke_connection(&w, OCW_PROTOCOL_VERSION, &rv) == OCW_OK && send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_CONNECTION_LIST, &hdr, &p) == 0);
    CHECK(ocw_decode_connection_list(&p, &all, ents, 8, &n) == OCW_OK && n == 0);
    CHECK(mcp_call("POST", access2, "tools/list", NULL, "", resp, sizeof resp) == 401);

    /* A connection past its lifetime. */
    CHECK(oa_connect(&b, client_id, 90, access, refresh) == 0);
    CHECK(mcp_call("POST", access, "tools/list", NULL, "", resp, sizeof resp) == 200);
    CHECK(sqlite3_exec(db, "UPDATE mcp_connections SET expires_at_ms=2 WHERE lifetime_days=90;", NULL, NULL, NULL) == SQLITE_OK);
    CHECK(mcp_call("POST", access, "tools/list", NULL, "", resp, sizeof resp) == 401);

    /* The owner's view: everyone's; and carol, removed, is refused. A member asking for everyone's is not. */
    char caccess[64] = "", crefresh[64] = "";
    CHECK(oa_connect(&cc, client_id, 0, caccess, crefresh) == 0);
    CHECK(mcp_call("POST", caccess, "tools/list", NULL, "", resp, sizeof resp) == 200);
    CHECK(oa_connect(&b, client_id, 365, access, refresh) == 0);
    ocw_wbuf_init(&w, buf, sizeof buf);
    lc.all = 1;
    CHECK(ocw_encode_list_connections(&w, OCW_PROTOCOL_VERSION, &lc) == OCW_OK && send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_ERROR, &hdr, &p) == 0);
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_list_connections(&w, OCW_PROTOCOL_VERSION, &lc) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_CONNECTION_LIST, &hdr, &p) == 0);
    CHECK(ocw_decode_connection_list(&p, &all, ents, 8, &n) == OCW_OK && all == 1 && n == 2);
    uint64_t bob365 = 0;
    for (uint16_t i = 0; i < n; i++) if (ents[i].user_id == ub) bob365 = ents[i].connection_id;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_revoke_connection rv2 = { bob365, 1 };
    CHECK(ocw_encode_revoke_connection(&w, OCW_PROTOCOL_VERSION, &rv2) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_CONNECTION_LIST, &hdr, &p) == 0);
    CHECK(ocw_decode_connection_list(&p, &all, ents, 8, &n) == OCW_OK && n == 1);
    CHECK(mcp_call("POST", access, "tools/list", NULL, "", resp, sizeof resp) == 401);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_remove_user ru = { uc };
    CHECK(ocw_encode_remove_user(&w, OCW_PROTOCOL_VERSION, &ru) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(mcp_call("POST", caccess, "tools/list", NULL, "", resp, sizeof resp) == 401);
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE action='mcp.connection_revoke' AND family=1;") == 1);
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE action='mcp.connection_revoke' AND family=2;") == 1);

    /* A client known by its metadata document, served at a loopback address by
     * the outgoing-request hook: fetched once, by its own URL. */
    static fake_http docs;
    const char *docid = "http://127.0.0.1:8/client.json";
    static char doc[600];
    snprintf(doc, sizeof doc, "{\"client_id\":\"%s\",\"client_name\":\"Notes Helper\",\"redirect_uris\":[\"http://127.0.0.1:4000/cb\"]}", docid);
    fake_http_answer served = { 200, "Content-Type: application/json\r\n", doc };
    fake_http_install(&docs, &served, 1, (fake_http_answer){ 404, NULL, "no" });
    CHECK(oa_authorize(docid, request, code, page, sizeof page) == 200);
    CHECK(strstr(page, "Notes Helper") != NULL && strlen(code) == 8);   /* contract: the document's own name */
    CHECK(docs.seen == 1 && !strcmp(docs.method[0], "GET") && !strcmp(docs.url[0], docid));
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM oauth_clients WHERE kind='document' AND client_id='%s';", docid);
    CHECK(mcp_scalar(db, q) == 1);
    fake_http_remove();

    /* Off: the pages say so, the app is refused, and every connection is refused; on again, they work. */
    char baccess[64] = "", brefresh[64] = "";
    CHECK(oa_connect(&b, client_id, 30, baccess, brefresh) == 0);
    setenv("OPENCHIME_MCP_CONNECTIONS", "off", 1);
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    CHECK(oa_authorize(client_id, request, code, page, sizeof page) == 403);
    CHECK(strstr(page, "AI clients are off") != NULL);   /* contract: the page's own heading */
    CHECK(oa_http("POST", "/oauth/register", "application/json",
                  "{\"redirect_uris\":[\"http://127.0.0.1:4000/cb\"]}", resp, sizeof resp) == 403);
    CHECK(mcp_call("POST", baccess, "tools/list", NULL, "", resp, sizeof resp) == 401);
    CHECK(oa_approve(&b, "BCDF-GHJK", 1, 30) == OCW_ERR_CONNECTIONS_OFF);
    unsetenv("OPENCHIME_MCP_CONNECTIONS");
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    CHECK(mcp_call("POST", baccess, "tools/list", NULL, "", resp, sizeof resp) == 200);
    CHECK(oa_authorize(client_id, request, code, page, sizeof page) == 200);

    sqlite3_close(db);
    client_close(&a);
    client_close(&b);
    client_close(&cc);
    ocd_netloop_seam_oauth_documents(0);
    unsetenv("OPENCHIME_MCP");
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    db_unlink("itest_oauth.db");
    own_end(&own);
}

/* A webhook central forwarded (hookfwd.h) is handled exactly as one posted
 * directly: it posts, a member hears it, and the answer central gets is the
 * direct one's; a wrong token is 404; past the token's rate limit, 429. */
static int fwd_answer(fakecentral *f, char *m, size_t cap) {
    for (int i = 0; i < 200; i++) {
        if (g_d) ocd_netloop_seam_pump(g_d->t);
        if (fc_recv_text(f, m, cap, 20) == 0) return 0;
    }
    return -1;
}

static void test_hookfwd_vertical(void) {
    client a;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0);
    uint64_t ua = 0; CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    ocw_header hdr; ocw_rbuf p; uint8_t buf[256]; ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_webhook cw = { OCD_DEFAULT_CHANNEL, ocw_slice_str("relay") };
    CHECK(ocw_encode_create_webhook(&w, OCW_PROTOCOL_VERSION, &cw) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_WEBHOOK_INFO);
    ocw_webhook_info wi; CHECK(ocw_decode_webhook_info(&p, &wi) == OCW_OK && wi.token.len == 64);
    char hex[65], path[96];
    memcpy(hex, wi.token.ptr, 64); hex[64] = '\0';

    /* Central's stand-in, and the worker holding a connection to it. */
    char key[2048], aud[128], url[64], m[8192];
    fakecentral f;
    CHECK(ocd_enroll_generate(key, sizeof key, aud, sizeof aud) == 0 && fc_listen(&f) == 0);
    snprintf(url, sizeof url, "http://127.0.0.1:%d", f.port);
    ocd_hookfwd *h = ocd_hookfwd_start(url, aud, key);
    CHECK(h && fc_accept(&f, 3000, NULL, 0) == 0);
    CHECK(fc_text(&f, "{\"type\":\"challenge\",\"nonce\":\"n0\"}") == 0 && fc_recv_text(&f, m, sizeof m, 3000) == 0);
    CHECK(fc_text(&f, "{\"type\":\"ready\"}") == 0);
    CHECK(ocd_hookfwd_wait_state(h, OCD_HOOKFWD_READY, NULL, 5000));
    ocd_netloop_set_hookfwd(h);

    /* Posted, as a direct post is: alice hears it; central gets 200 and its id. */
    snprintf(path, sizeof path, "/webhook/%s?source=ci", hex);
    CHECK(fc_request(&f, "f1", "POST", path, "application/json", "{\"text\":\"through central\"}") == 0);
    CHECK(fwd_answer(&f, m, sizeof m) == 0 && strstr(m, "\"id\":\"f1\"") && strstr(m, "\"status\":200"));
    char body[128];
    CHECK(fc_answer_body(m, body, sizeof body) == 0 && strstr(body, "\"ok\":true") && strstr(body, "\"message_id\":"));
    CHECK(read_type(&a, OCW_MSG_BROADCAST, &hdr, &p) == 0);
    ocw_broadcast bc;
    CHECK(ocw_decode_broadcast(&p, &bc) == OCW_OK && bc.body.len == 15 && !memcmp(bc.body.ptr, "through central", 15));
    /* A wrong token: 404. */
    CHECK(fc_request(&f, "f2", "POST", "/webhook/00000000000000000000000000000000000000000000000000000000000000ff",
                     "application/json", "{\"text\":\"x\"}") == 0);
    CHECK(fwd_answer(&f, m, sizeof m) == 0 && strstr(m, "\"id\":\"f2\"") && strstr(m, "\"status\":404"));
    /* An empty message: 400, as directly. */
    CHECK(fc_request(&f, "f3", "POST", path, "application/json", "{}") == 0);
    CHECK(fwd_answer(&f, m, sizeof m) == 0 && strstr(m, "\"status\":400"));
    /* Past the token's limit: 429. */
    int limited = 0;
    for (int i = 0; i < 70 && !limited; i++) {
        char id[16];
        snprintf(id, sizeof id, "L%d", i);
        CHECK(fc_request(&f, id, "POST", path, "text/plain", "again") == 0);
        if (fwd_answer(&f, m, sizeof m) != 0) break;
        limited = strstr(m, "\"status\":429") != NULL;
    }
    CHECK(limited);

    ocd_netloop_set_hookfwd(NULL);
    ocd_hookfwd_stop(h);
    fc_close(&f);
    client_close(&a);
}

static void test_webhook_vertical(void) {
    client a;
    CHECK(seam_open(&a) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0; CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);

    ocw_header hdr; ocw_rbuf p; uint8_t buf[256]; ocw_wbuf w;

    /* Mint a webhook for the default channel. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_webhook cw = { OCD_DEFAULT_CHANNEL, ocw_slice_str("ci") };
    CHECK(ocw_encode_create_webhook(&w, OCW_PROTOCOL_VERSION, &cw) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_WEBHOOK_INFO);
    ocw_webhook_info wi; CHECK(ocw_decode_webhook_info(&p, &wi) == OCW_OK);
    /* Hex, and usable in the URL as-is: /webhook/<hex-token> is what the HTTP
     * endpoint has always parsed, so handing a client raw bytes meant the value
     * it showed could never have worked. This test used to do the conversion
     * itself, which is precisely the step no real frontend performed. */
    CHECK(wi.channel_id == OCD_DEFAULT_CHANNEL && wi.token.len == 64);
    char hex[65];
    memcpy(hex, wi.token.ptr, 64); hex[64] = '\0';

    /* POST to the webhook over a non-oc/1 (HTTP) connection. */
    client h;
    CHECK(http_seam_open(&h) == 0);
    const char *body = "{\"text\":\"from webhook\"}";
    char req[512];
    int rn = snprintf(req, sizeof req,
        "POST /webhook/%s HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
        "Content-Length: %zu\r\nConnection: close\r\n\r\n%s", hex, strlen(body), body);
    CHECK(send_frame(&h, (const uint8_t *)req, (size_t)rn) == 0);

    /* alice (a member) receives the posted message as a BROADCAST authored by
     * the webhook's creator. */
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_BROADCAST);
    ocw_broadcast bc; CHECK(ocw_decode_broadcast(&p, &bc) == OCW_OK);
    CHECK(bc.channel_id == OCD_DEFAULT_CHANNEL && bc.author_id == ua);
    CHECK(bc.body.len == 12 && memcmp(bc.body.ptr, "from webhook", 12) == 0);   /* contract: the test's own input, echoed */
    CHECK(bc.author_name.len == 2 && memcmp(bc.author_name.ptr, "ci", 2) == 0);  /* label override */
    CHECK(bc.broadcast_stored == 0);   /* no broadcast in it */

    /* The sender gets a 200. */
    char resp[512];
    http_read_response(&h, resp, sizeof resp);
    CHECK(strncmp(resp, "HTTP/1.1 200", 12) == 0);
    client_close(&h);

    /* A webhook's post is stored without mentions, so its @channel notifies
     * nobody (REQ-221): the frame says no row was stored, live and replayed. */
    CHECK(http_seam_open(&h) == 0);
    body = "{\"text\":\"@channel deploy done\"}";
    rn = snprintf(req, sizeof req,
        "POST /webhook/%s HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
        "Content-Length: %zu\r\nConnection: close\r\n\r\n%s", hex, strlen(body), body);
    CHECK(send_frame(&h, (const uint8_t *)req, (size_t)rn) == 0);
    CHECK(read_type(&a, OCW_MSG_BROADCAST, &hdr, &p) == 0);
    CHECK(ocw_decode_broadcast(&p, &bc) == OCW_OK);
    CHECK(bc.body.len == 20 && memcmp(bc.body.ptr, "@channel deploy done", 20) == 0);
    CHECK(bc.broadcast_stored == 0);
    uint64_t held_id = bc.message_id;
    http_read_response(&h, resp, sizeof resp);
    CHECK(strncmp(resp, "HTTP/1.1 200", 12) == 0);
    client_close(&h);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_cursor cur = { OCD_DEFAULT_CHANNEL, 0 };
    ocw_backfill_request bq = { 1, &cur };
    CHECK(ocw_encode_backfill_request(&w, OCW_PROTOCOL_VERSION, &bq) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    int replayed = -1;
    for (int i = 0; i < 3000; i++) {
        if (read_frame(&a, &hdr, &p) != 0) { CHECK(0 /* the connection ended */); break; }
        if (hdr.msg_type == OCW_MSG_BACKFILL_DONE) break;
        if (hdr.msg_type != OCW_MSG_BROADCAST) continue;
        ocw_broadcast bx; CHECK(ocw_decode_broadcast(&p, &bx) == OCW_OK);
        if (bx.message_id == held_id) replayed = bx.broadcast_stored;
    }
    CHECK(replayed == 0);

    /* An unknown token gets a 404. */
    client h2;
    CHECK(http_seam_open(&h2) == 0);
    rn = snprintf(req, sizeof req,
        "POST /webhook/%064d HTTP/1.1\r\nHost: x\r\nContent-Type: text/plain\r\n"
        "Content-Length: 2\r\nConnection: close\r\n\r\nhi", 0);
    CHECK(send_frame(&h2, (const uint8_t *)req, (size_t)rn) == 0);
    http_read_response(&h2, resp, sizeof resp);
    CHECK(strncmp(resp, "HTTP/1.1 404", 12) == 0);
    client_close(&h2);

    /* Management: the channel lists its webhook, then a delete removes it. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_list_webhooks lw = { OCD_DEFAULT_CHANNEL };
    CHECK(ocw_encode_list_webhooks(&w, OCW_PROTOCOL_VERSION, &lw) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_WEBHOOK_LIST);
    ocw_webhook_list_entry ents[8]; uint16_t nents = 0;
    CHECK(ocw_decode_webhook_list(&p, ents, 8, &nents) == OCW_OK && nents == 1);
    CHECK(ents[0].webhook_id == wi.webhook_id);
    CHECK(ents[0].label.len == 2 && memcmp(ents[0].label.ptr, "ci", 2) == 0);

    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_delete_webhook dw = { wi.webhook_id };
    CHECK(ocw_encode_delete_webhook(&w, OCW_PROTOCOL_VERSION, &dw) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_WEBHOOK_DELETED);
    ocw_webhook_deleted wdd; CHECK(ocw_decode_webhook_deleted(&p, &wdd) == OCW_OK);
    CHECK(wdd.webhook_id == wi.webhook_id);

    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_list_webhooks(&w, OCW_PROTOCOL_VERSION, &lw) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_WEBHOOK_LIST);
    CHECK(ocw_decode_webhook_list(&p, ents, 8, &nents) == OCW_OK && nents == 0);

    client_close(&a);
}

/* Notification preferences sync across a user's devices (REQ-130/131): setting a
 * channel level or DND on one connection pushes a fresh NOTIFY_PREFS snapshot to
 * all of the same user's connections. */
/* One request answers with ALL of a user's notification state, in a fixed order:
 * NOTIFY_PREFS, then the pause, the schedule, the alert lists (REQ-135/136/278),
 * whom I have muted, whom I block, what my search leaves out and my email.
 * A test that read only the first would pass while three frames piled up in the
 * stream and desynchronised everything after it — which is exactly what happened. */
static void read_notify_tail(client *c) {
    ocw_header hdr; ocw_rbuf p;
    CHECK(read_frame(c, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_SNOOZE);
    { ocw_snooze sn; CHECK(ocw_decode_snooze(&p, &sn) == OCW_OK); }
    CHECK(read_frame(c, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_SCHEDULE);
    { ocw_schedule sc; ocw_schedule_day days[OCW_SCHEDULE_DAYS];
      CHECK(ocw_decode_schedule(&p, &sc, days) == OCW_OK); }
    CHECK(read_frame(c, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_ALERT_PREFS);
    { ocw_slice t[OCW_MAX_KEYWORDS]; uint8_t nt = 0; uint64_t pe[OCW_MAX_PRIORITY]; uint8_t np = 0;
      CHECK(ocw_decode_alert_prefs(&p, t, OCW_MAX_KEYWORDS, &nt, pe, OCW_MAX_PRIORITY, &np) == OCW_OK); }
    CHECK(read_frame(c, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_MUTED_USERS);
    { uint64_t ids[OCW_MAX_MUTED_USERS]; uint16_t n = 0;
      CHECK(ocw_decode_muted_users(&p, ids, &n) == OCW_OK); }
    CHECK(read_frame(c, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_BLOCKS);
    { uint64_t ids[OCW_MAX_BLOCKS]; uint16_t n = 0; uint8_t priv = 0;
      CHECK(ocw_decode_blocks(&p, &priv, ids, &n) == OCW_OK); }
    CHECK(read_frame(c, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_SEARCH_EXCLUDED);   /* 56 */
    { uint64_t ids[OCW_MAX_SEARCH_EXCLUDED]; uint16_t n = 0;
      CHECK(ocw_decode_search_excluded(&p, ids, &n) == OCW_OK); }
    CHECK(read_frame(c, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_EMAIL_PREFS);       /* 99 */
    { ocw_email_prefs ep; CHECK(ocw_decode_email_prefs(&p, &ep) == OCW_OK); }
}

static void test_notify_prefs_vertical(void) {
    client a1, a2;                       /* same user, two devices */
    CHECK(seam_open(&a1) == 0); CHECK(do_handshake(&a1) == 0);
    CHECK(seam_open(&a2) == 0); CHECK(do_handshake(&a2) == 0);
    uint64_t ua = 0, ua2 = 0;
    CHECK(do_auth(&a1, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&a2, "alice", "pw-alice", &ua2) == 0);
    CHECK(ua == ua2);

    ocw_header hdr; ocw_rbuf p; uint8_t buf[128]; ocw_wbuf w;
    ocw_notify_pref_entry ents[16]; uint16_t n;

    /* Set a channel level on device 1 -> both devices get the snapshot. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_notify_pref sp = { OCD_DEFAULT_CHANNEL, OCW_NOTIFY_MENTIONS };
    CHECK(ocw_encode_set_notify_pref(&w, OCW_PROTOCOL_VERSION, &sp) == OCW_OK);
    CHECK(send_frame(&a1, buf, w.len) == 0);
    client *devs[2] = { &a1, &a2 };
    for (int d = 0; d < 2; d++) {
        CHECK(read_frame(devs[d], &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_NOTIFY_PREFS);
        CHECK(ocw_decode_notify_prefs(&p, ents, 16, &n, NULL) == OCW_OK && n == 1);
        CHECK(ents[0].channel_id == OCD_DEFAULT_CHANNEL && ents[0].level == OCW_NOTIFY_MENTIONS);
        /* The rest of the notification state travels with it, each in its own
         * frame — asserted rather than skipped, because "the snapshot arrived"
         * and "the snapshot arrived complete" are different claims. */
        read_notify_tail(devs[d]);
    }

    /* Set the SCHEDULE on device 2 -> both devices get it, in its own frame
     * (REQ-136). The window states the hours notifications are ALLOWED, which is
     * the opposite sense from the window it replaced — the reason SET_DND was
     * retired rather than redefined. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_schedule_day cust[2] = { { 1, 1, 540, 1020 }, { 5, 0, 0, 0 } };  /* Mon 09:00-17:00, Fri off */
    ocw_schedule sc_in = { OCW_DND_CUSTOM, -300, 480, 1320, 2, cust };
    CHECK(ocw_encode_set_schedule(&w, OCW_PROTOCOL_VERSION, &sc_in) == OCW_OK);
    CHECK(send_frame(&a2, buf, w.len) == 0);
    for (int d = 0; d < 2; d++) {
        ocw_schedule sc; ocw_schedule_day days[OCW_SCHEDULE_DAYS];
        CHECK(read_frame(devs[d], &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_SCHEDULE);
        CHECK(ocw_decode_schedule(&p, &sc, days) == OCW_OK);
        CHECK(sc.mode == OCW_DND_CUSTOM && sc.tz_offset_min == -300);
        CHECK(sc.start_min == 480 && sc.end_min == 1320 && sc.count == 2);
        CHECK(days[0].weekday == 1 && days[0].enabled == 1 &&
              days[0].start_min == 540 && days[0].end_min == 1020);
        CHECK(days[1].weekday == 5 && days[1].enabled == 0);
    }

    /* The global default (REQ-134) rides the same snapshot and syncs the same way:
     * a client must never have to infer what "no per-channel row" means. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_notify_default nd = { OCW_NOTIFY_NONE };
    CHECK(ocw_encode_set_notify_default(&w, OCW_PROTOCOL_VERSION, &nd) == OCW_OK);
    CHECK(send_frame(&a1, buf, w.len) == 0);
    for (int d = 0; d < 2; d++) {
        uint8_t dflt = 0xFF;
        CHECK(read_frame(devs[d], &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_NOTIFY_PREFS);
        CHECK(ocw_decode_notify_prefs(&p, ents, 16, &n, &dflt) == OCW_OK);
        CHECK(dflt == OCW_NOTIFY_NONE);
        /* ... and the per-channel override is still there, untouched. */
        CHECK(n == 1 && ents[0].level == OCW_NOTIFY_MENTIONS);
        read_notify_tail(devs[d]);
    }

    /* A mute for a set time (REQ-137): set on one device, its end reaches both,
     * the same instant; unmuted again, both hear that it has none. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_mute tm = { OCD_DEFAULT_CHANNEL, 1, 30 };
    CHECK(ocw_encode_set_mute(&w, OCW_PROTOCOL_VERSION, &tm) == OCW_OK);
    CHECK(send_frame(&a1, buf, w.len) == 0);
    uint64_t mute_until = 0;
    for (int d = 0; d < 2; d++) {
        CHECK(read_frame(devs[d], &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_NOTIFY_PREFS);
        CHECK(ocw_decode_notify_prefs(&p, ents, 16, &n, NULL) == OCW_OK && n == 1);
        CHECK(ents[0].muted == 1 && ents[0].muted_until_ms > 0);
        if (d == 0) mute_until = ents[0].muted_until_ms; else CHECK(ents[0].muted_until_ms == mute_until);
        read_notify_tail(devs[d]);
    }
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_mute um = { OCD_DEFAULT_CHANNEL, 0, 0 };
    CHECK(ocw_encode_set_mute(&w, OCW_PROTOCOL_VERSION, &um) == OCW_OK);
    CHECK(send_frame(&a2, buf, w.len) == 0);
    for (int d = 0; d < 2; d++) {
        CHECK(read_frame(devs[d], &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_NOTIFY_PREFS);
        CHECK(ocw_decode_notify_prefs(&p, ents, 16, &n, NULL) == OCW_OK && n == 1);
        CHECK(ents[0].muted == 0 && ents[0].muted_until_ms == 0);
        read_notify_tail(devs[d]);
    }

    /* --- pausing (REQ-278) ----------------------------------------
     * The pause is the OTHER mechanism, and the vertical is what proves they
     * are separate: setting one must not disturb the other, both of the user's
     * devices learn the instant, and the other user learns only the fact. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_snooze ss = { 30 };
    CHECK(ocw_encode_set_snooze(&w, OCW_PROTOCOL_VERSION, &ss) == OCW_OK);
    CHECK(send_frame(&a1, buf, w.len) == 0);
    uint64_t until = 0;
    for (int d = 0; d < 2; d++) {
        CHECK(read_frame(devs[d], &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_SNOOZE);
        ocw_snooze sn; CHECK(ocw_decode_snooze(&p, &sn) == OCW_OK);
        CHECK(sn.until_ms > 0);
        if (d == 0) until = sn.until_ms; else CHECK(sn.until_ms == until);
    }

    /* Ending it early is the same op with 0 minutes — and the schedule set
     * above is untouched by either act, which is the whole point of naming the
     * two mechanisms apart. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_snooze off = { 0 };
    CHECK(ocw_encode_set_snooze(&w, OCW_PROTOCOL_VERSION, &off) == OCW_OK);
    CHECK(send_frame(&a2, buf, w.len) == 0);
    for (int d = 0; d < 2; d++) {
        CHECK(read_frame(devs[d], &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_SNOOZE);
        ocw_snooze sn; CHECK(ocw_decode_snooze(&p, &sn) == OCW_OK && sn.until_ms == 0);
    }
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_list_notify_prefs(&w, OCW_PROTOCOL_VERSION) == OCW_OK);
    CHECK(send_frame(&a1, buf, w.len) == 0);
    CHECK(read_frame(&a1, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_NOTIFY_PREFS);
    CHECK(ocw_decode_notify_prefs(&p, ents, 16, &n, NULL) == OCW_OK);
    /* The snapshot carries the schedule beside it, still as it was set: a pause
     * and a schedule are two mechanisms, and neither act touched the other. */
    { ocw_schedule sc; ocw_schedule_day days[OCW_SCHEDULE_DAYS];
      CHECK(read_frame(&a1, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_SNOOZE);
      { ocw_snooze sn0; CHECK(ocw_decode_snooze(&p, &sn0) == OCW_OK && sn0.until_ms == 0); }
      CHECK(read_frame(&a1, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_SCHEDULE);
      CHECK(ocw_decode_schedule(&p, &sc, days) == OCW_OK);
      CHECK(sc.mode == OCW_DND_CUSTOM && sc.count == 2 && sc.tz_offset_min == -300);
      CHECK(read_frame(&a1, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_ALERT_PREFS); }

    /* Email settings changed on one device reach the other (REQ-365): past
     * any snapshot still unread, the change itself. */
    { ocw_email_prefs ep = { 0, 1, 60, 1, 0x3E, 480, 1 };
      ocw_wbuf_init(&w, buf, sizeof buf);
      CHECK(ocw_encode_set_email_prefs(&w, OCW_PROTOCOL_VERSION, &ep) == OCW_OK && send_frame(&a1, buf, w.len) == 0);
      for (int d = 0; d < 2; d++) {
          ocw_email_prefs got; memset(&got, 0, sizeof got);
          for (int k = 0; k < 3 && got.delay_min != 60; k++)
              CHECK(read_type(devs[d], OCW_MSG_EMAIL_PREFS, &hdr, &p) == 0 && ocw_decode_email_prefs(&p, &got) == OCW_OK);
          CHECK(got.mentions == 1 && got.delay_min == 60 && got.digest == 1 && got.digest_days == 0x3E && got.digest_min == 480);
      } }

    client_close(&a1);
    client_close(&a2);
}

/* The next frame of `type`, passing over anything else the daemon sends meanwhile
 * (CALL_STATE fan-outs, presence, a missed-call BROADCAST). */
static int read_type(client *c, uint16_t type, ocw_header *hdr, ocw_rbuf *p) {
    for (int i = 0; i < 64; i++) {
        if (read_frame_raw(c, hdr, p) != 0) return -1;
        if (hdr->msg_type == type) return 0;
    }
    return -1;
}

/* Send a CALL_START (CALLS.md §1): `subject`, from conversation `from` (0 for
 * none), `key` filling the device key, `inv` whom it asks. */
static int call_start(client *c, uint64_t from, const char *subject, uint8_t key,
                      const uint64_t *inv, uint16_t ninv) {
    uint8_t buf[768]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_start cs = { from, ocw_slice_str(subject), {0}, OCW_CALL_CODEC_VP9, ninv, inv, 0 };
    memset(cs.device_key, key, OCW_CALL_DEVICE_KEY_LEN);
    if (ocw_encode_call_start(&w, OCW_PROTOCOL_VERSION, &cs) != OCW_OK) return -1;
    return send_frame(c, buf, w.len);
}

/* Send a CALL_JOIN for `call_id`. */
static int call_join(client *c, uint64_t call_id, uint8_t key) {
    uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_join cj = { call_id, {0}, OCW_CALL_CODEC_VP9 };
    memset(cj.device_key, key, OCW_CALL_DEVICE_KEY_LEN);
    if (ocw_encode_call_join(&w, OCW_PROTOCOL_VERSION, &cj) != OCW_OK) return -1;
    return send_frame(c, buf, w.len);
}

static int call_subject(client *c, uint64_t call_id, const char *subject) {
    uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_subject su = { call_id, ocw_slice_str(subject) };
    if (ocw_encode_call_subject(&w, OCW_PROTOCOL_VERSION, &su) != OCW_OK) return -1;
    return send_frame(c, buf, w.len);
}

static int call_simple(client *c, uint16_t type, uint64_t call_id) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_result rc = OCW_E_MALFORMED;
    if (type == OCW_MSG_CALL_LEAVE)   { ocw_call_leave m = { call_id };   rc = ocw_encode_call_leave(&w, OCW_PROTOCOL_VERSION, &m); }
    if (type == OCW_MSG_CALL_DECLINE) { ocw_call_decline m = { call_id }; rc = ocw_encode_call_decline(&w, OCW_PROTOCOL_VERSION, &m); }
    if (type == OCW_MSG_CALL_END)     { ocw_call_end m = { call_id };     rc = ocw_encode_call_end(&w, OCW_PROTOCOL_VERSION, &m); }
    return rc == OCW_OK ? send_frame(c, buf, w.len) : -1;
}

static int call_invite(client *c, uint64_t call_id, const uint64_t *users, uint16_t n) {
    uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_invite ci = { call_id, n, users };
    if (ocw_encode_call_invite(&w, OCW_PROTOCOL_VERSION, &ci) != OCW_OK) return -1;
    return send_frame(c, buf, w.len);
}

/* Start a call, as call_start, and take the CALL_JOINED that puts its starter
 * in it: the call's id, 0 when none came. */
static uint64_t start_call(client *c, uint64_t from, uint8_t key, const uint64_t *inv, uint16_t ninv,
                           ocw_call_joined *jd, ocw_call_part *parts) {
    ocw_header hdr; ocw_rbuf p;
    if (call_start(c, from, "standup", key, inv, ninv) != 0) return 0;
    if (read_type(c, OCW_MSG_CALL_JOINED, &hdr, &p) != 0) return 0;
    return ocw_decode_call_joined(&p, jd, parts, 32) == OCW_OK ? jd->call_id : 0;
}

/* Join `call_id` and take the CALL_JOINED; 0 on success. */
static int join_call(client *c, uint64_t call_id, uint8_t key, ocw_call_joined *jd, ocw_call_part *parts) {
    ocw_header hdr; ocw_rbuf p;
    if (call_join(c, call_id, key) != 0 || read_type(c, OCW_MSG_CALL_JOINED, &hdr, &p) != 0) return -1;
    return ocw_decode_call_joined(&p, jd, parts, 32) == OCW_OK && jd->call_id == call_id ? 0 : -1;
}

static int read_state(client *c, ocw_call_state *st, uint64_t *parts, uint64_t *inv) {
    ocw_header hdr; ocw_rbuf p;
    if (read_type(c, OCW_MSG_CALL_STATE, &hdr, &p) != 0) return -1;
    return ocw_decode_call_state(&p, st, parts, 32, inv, 32) == OCW_OK ? 0 : -1;
}

static int read_error(client *c, uint16_t *code) {
    ocw_header hdr; ocw_rbuf p; ocw_error er;
    if (read_type(c, OCW_MSG_ERROR, &hdr, &p) != 0 || ocw_decode_error(&p, &er) != OCW_OK) return -1;
    *code = er.code;
    return 0;
}

/* The daemon's critical failures on the wire (REQ-263): an owner signing in is
 * told the counts at once, and told again as they change; the entries are read
 * and acknowledged; a member is told nothing, and may ask for nothing. */
static int read_summary(client *c, ocw_alerts_summary *sm) {
    ocw_header hdr; ocw_rbuf p;
    if (read_type(c, OCW_MSG_ALERTS_SUMMARY, &hdr, &p) != 0) return -1;
    return ocw_decode_alerts_summary(&p, sm) == OCW_OK ? 0 : -1;
}
/* A change made to the current daemon's database from outside it, as an operator's tool would. */
static void main_db_exec(const char *sql) {
    sqlite3 *db = NULL;
    if (!g_d) return;
    ocd_netloop_seam_pump(g_d->t);
    if (sqlite3_open_v2(tpath(g_d->db), &db, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK) {
        sqlite3_busy_timeout(db, 5000);
        sqlite3_exec(db, sql, NULL, NULL, NULL);
    }
    sqlite3_close(db);
}
/* One integer a query of the current daemon's database answers, once what was
 * submitted to it has run; -1 if none. */
static int main_db_int(const char *sql) {
    sqlite3 *db = NULL;
    int v = -1;
    if (!g_d) return -1;
    ocd_netloop_seam_pump(g_d->t);   /* what was submitted, run */
    if (sqlite3_open_v2(tpath(g_d->db), &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK) {
        sqlite3_busy_timeout(db, 5000);
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
            v = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    return v;
}

/* A display name past its cap is refused, not cut (REQ-240, PROTOCOL.md):
 * 49 bytes, and 47 bytes and a two-byte character whose 48-byte cut would fall
 * inside it, are each FORBIDDEN, the connection open and the stored name
 * unchanged; 48 bytes is taken whole. carol's own name is put back after. */
static int set_name(client *c, const char *name) {
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_display_name sn = { ocw_slice_str(name) };
    return ocw_encode_set_display_name(&w, OCW_PROTOCOL_VERSION, &sn) == OCW_OK ? send_frame(c, buf, w.len) : -1;
}
static void test_display_name_limits(void) {
    client c;
    uint64_t uc = 0;
    CHECK(seam_open(&c) == 0 && do_handshake(&c) == 0 && do_auth(&c, "carol", "pw", &uc) == 0);
    char same[128], whole[160];
    snprintf(same, sizeof same, "SELECT display_name = 'carol' FROM users WHERE id = %llu;", (unsigned long long)uc);
    snprintf(whole, sizeof whole, "SELECT length(display_name) = 48 AND display_name GLOB 'z*' FROM users WHERE id = %llu;",
             (unsigned long long)uc);
    CHECK(main_db_int(same) == 1);
    char n49[50], n47u[50], n48[49];
    memset(n49, 'x', 49); n49[49] = '\0';
    memset(n47u, 'y', 47); memcpy(n47u + 47, "\xC3\xA9", 2); n47u[49] = '\0';   /* ...e-acute, bytes 48 and 49 */
    memset(n48, 'z', 48); n48[48] = '\0';
    const char *const refused[] = { n49, n47u };
    for (int i = 0; i < 2; i++) {
        uint16_t code = 0;
        CHECK(set_name(&c, refused[i]) == 0);
        CHECK(read_error(&c, &code) == 0 && code == OCW_ERR_FORBIDDEN);
        CHECK(main_db_int(same) == 1);
    }
    /* Still open, and 48 bytes is a name. */
    CHECK(set_name(&c, n48) == 0);
    ocw_header hdr; ocw_rbuf p; ocw_profile_updated pu;
    CHECK(read_type(&c, OCW_MSG_PROFILE_UPDATED, &hdr, &p) == 0 && ocw_decode_profile_updated(&p, &pu) == OCW_OK);
    CHECK(pu.user_id == uc && pu.display_name.len == 48 && memcmp(pu.display_name.ptr, n48, 48) == 0);
    CHECK(main_db_int(whole) == 1);
    CHECK(set_name(&c, "carol") == 0);
    CHECK(read_type(&c, OCW_MSG_PROFILE_UPDATED, &hdr, &p) == 0);
    CHECK(main_db_int(same) == 1);
    client_close(&c);
}

static void test_alerts_wire(void) {
    ocd_dbwriter *dbw = g_d->dbw;
    ocd_dbwriter_alert(dbw, "test.wire", "a thing the daemon cannot fix alone");
    /* stored, and told to nobody signed in */
    CHECK(main_db_int("SELECT COUNT(*) FROM alerts WHERE key='test.wire' AND current=1;") == 1);
    client a, b;
    uint64_t ua = 0, ub = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    ocw_alerts_summary sm = g_auth_alerts;
    CHECK(sm.unacked >= 1 && sm.current >= 1);                                      /* at sign-in */
    uint32_t before = sm.unacked;

    /* bob, a member: no summary at sign-in, and a refusal when he asks. */
    CHECK(seam_open(&b) == 0 && do_handshake(&b) == 0 && do_auth(&b, "bob", "pw-bob", &ub) == 0);
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_alerts_list(&w, OCW_PROTOCOL_VERSION) == OCW_OK && send_frame(&b, buf, w.len) == 0);
    ocw_header hdr; ocw_rbuf p; int told = 0, refused = 0;
    for (int i = 0; i < 64 && !refused; i++) {
        if (read_frame_raw(&b, &hdr, &p) != 0) break;
        if (hdr.msg_type == OCW_MSG_ALERTS_SUMMARY || hdr.msg_type == OCW_MSG_ALERTS) told = 1;
        if (hdr.msg_type == OCW_MSG_ERROR) { ocw_error er; refused = ocw_decode_error(&p, &er) == OCW_OK && er.code == OCW_ERR_FORBIDDEN; }
    }
    CHECK(refused && !told);

    /* alice reads them, newest first, and acknowledges this one. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_alerts_list(&w, OCW_PROTOCOL_VERSION) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_ALERTS, &hdr, &p) == 0);
    static ocw_alert got[OCW_MAX_ALERTS]; ocw_alerts al = { 0, NULL };
    CHECK(ocw_decode_alerts(&p, &al, got, OCW_MAX_ALERTS) == OCW_OK && al.count >= 1);
    uint64_t id = 0;
    for (uint16_t i = 0; i < al.count; i++)
        if (got[i].key.len == 9 && !memcmp(got[i].key.ptr, "test.wire", 9) && got[i].current && !got[i].acked) id = got[i].id;
    CHECK(id != 0);
    ocw_alert_ack ack = { id };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_alert_ack(&w, OCW_PROTOCOL_VERSION, &ack) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_summary(&a, &sm) == 0 && sm.unacked == before - 1);

    /* A change reaches her unasked; it ends as it began. */
    ocd_dbwriter_alert_clear(dbw, "test.wire");
    CHECK(read_summary(&a, &sm) == 0 && sm.current == 0);
    client_close(&b);
    client_close(&a);
}

/* A delete taken back, over the wire (REQ-052): carol deletes, alice sees the
 * tombstone; carol restores, alice is sent the message whole again; alice may
 * not restore what carol deleted, owner though she is. */
static void test_restore_wire(void) {
    client a, b;
    uint64_t ua = 0, ub = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "carol", "pw", &ua) == 0);
    CHECK(seam_open(&b) == 0 && do_handshake(&b) == 0 && do_auth(&b, "alice", "pw-alice", &ub) == 0);
    ocw_header hdr; ocw_rbuf p;
    /* A room of their own, public, that alice joins: what earlier tests did to
     * #general's membership is not this test's business. */
    uint64_t room = 0;
    {
        uint8_t cb[128]; ocw_wbuf cw; ocw_wbuf_init(&cw, cb, sizeof cb);
        ocw_create_channel cc = { ocw_slice_str("undo-room"), 1, {0}, {0} };
        CHECK(ocw_encode_create_channel(&cw, OCW_PROTOCOL_VERSION, &cc) == OCW_OK && send_frame(&a, cb, cw.len) == 0);
        ocw_channel_info ci;
        CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0 && ocw_decode_channel_info(&p, &ci) == OCW_OK);
        room = ci.channel_id;
        ocw_channel_ref jr = { room };
        ocw_wbuf_init(&cw, cb, sizeof cb);
        CHECK(ocw_encode_join_channel(&cw, OCW_PROTOCOL_VERSION, &jr) == OCW_OK && send_frame(&b, cb, cw.len) == 0);
        CHECK(read_type(&b, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    }
    uint64_t mid = 0;
    {
        uint8_t sb[512]; ocw_wbuf sw; ocw_wbuf_init(&sw, sb, sizeof sb);
        ocw_send sm = {0};
        sm.channel_id = room;
        memset(sm.idem, 0x5A, OCW_IDEM_SIZE);   /* used by no other send here: a repeat is a replay, acknowledged and not sent */
        sm.body = ocw_slice_str("taking this back");
        CHECK(ocw_encode_send(&sw, OCW_PROTOCOL_VERSION, &sm) == OCW_OK && send_frame(&a, sb, sw.len) == 0);
        ocw_send_ack ack;
        CHECK(read_type(&a, OCW_MSG_SEND_ACK, &hdr, &p) == 0 && ocw_decode_send_ack(&p, &ack) == OCW_OK);
        mid = ack.message_id;
    }
    CHECK(mid != 0);
    CHECK(read_type(&b, OCW_MSG_BROADCAST, &hdr, &p) == 0);
    uint8_t buf[64]; ocw_wbuf w;
    ocw_delete d = { room, mid };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_delete(&w, OCW_PROTOCOL_VERSION, &d) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_MSG_DELETED, &hdr, &p) == 0);
    /* bob cannot take back alice's delete. */
    ocw_restore rs = { room, mid };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_restore(&w, OCW_PROTOCOL_VERSION, &rs) == OCW_OK && send_frame(&b, buf, w.len) == 0);
    uint16_t code = 0;
    CHECK(read_error(&b, &code) == 0 && code == OCW_ERR_FORBIDDEN);
    /* alice can; bob is sent it whole. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_restore(&w, OCW_PROTOCOL_VERSION, &rs) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_MSG_RESTORED, &hdr, &p) == 0);
    ocw_broadcast back;
    CHECK(ocw_decode_broadcast(&p, &back) == OCW_OK && back.message_id == mid && back.author_id == ua &&
          back.body.len == 16 && !memcmp(back.body.ptr, "taking this back", 16));   /* contract: the test's own input, echoed */
    client_close(&b);
    client_close(&a);
}

/* A person's own file folders over the wire (REQ-143): the list goes to the
 * connection that asks; a change goes to every connection of theirs; a refusal
 * to the asker alone, and the connection goes on; a folder's files are listed
 * as a channel's are. */
static void test_file_folders_vertical(void) {
    client a, b;
    uint64_t ua = 0, ub = 0;
    CHECK(seam_open(&a) == 0); CHECK(do_handshake(&a) == 0); CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(seam_open(&b) == 0); CHECK(do_handshake(&b) == 0); CHECK(do_auth(&b, "alice", "pw-alice", &ub) == 0);
    ocw_header hdr; ocw_rbuf p; uint8_t buf[512]; ocw_wbuf w;
    ocw_file_folder_entry e[OCW_MAX_FOLDER_ROWS]; uint16_t n = 99;

    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_list_file_folders(&w, OCW_PROTOCOL_VERSION) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame_raw(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_FILE_FOLDERS &&
          ocw_decode_file_folders(&p, e, OCW_MAX_FILE_FOLDERS, &n) == OCW_OK && n == 0);

    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_file_folder sf = { OCW_FOLDER_CREATE, 0, ocw_slice_str("Wire folder"), 0 };
    CHECK(ocw_encode_set_file_folder(&w, OCW_PROTOCOL_VERSION, &sf) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    for (int k = 0; k < 2; k++) {
        client *t = k ? &b : &a;
        n = 0;
        CHECK(read_frame_raw(t, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_FILE_FOLDERS &&
              ocw_decode_file_folders(&p, e, OCW_MAX_FILE_FOLDERS, &n) == OCW_OK && n == 1 &&
              e[0].name.len == 11 && !memcmp(e[0].name.ptr, "Wire folder", 11) && e[0].count == 0);
    }
    const uint64_t fid = n ? e[0].folder_id : 0;

    /* No such file: refused, to a, and a goes on. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_file_folder_item fi = { OCW_FOLDER_ITEM_ADD, fid, 987654 };
    CHECK(ocw_encode_file_folder_item(&w, OCW_PROTOCOL_VERSION, &fi) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    uint16_t code = 0;
    CHECK(read_error(&a, &code) == 0 && code == OCW_ERR_UNKNOWN_ATTACHMENT);

    /* The folder's files: none, and the answer ends as a channel's does. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_list_files lf = { 0, 0, 0, {0}, fid, 0 };
    CHECK(ocw_encode_list_files(&w, OCW_PROTOCOL_VERSION, &lf) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    ocw_files fl;
    CHECK(read_frame_raw(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_FILES && ocw_decode_files(&p, &fl) == OCW_OK &&
          fl.count == 0 && fl.more == 0);

    /* Deleted, from b: both are told. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_file_folder del = { OCW_FOLDER_DELETE, fid, ocw_slice_str(""), 0 };
    CHECK(ocw_encode_set_file_folder(&w, OCW_PROTOCOL_VERSION, &del) == OCW_OK && send_frame(&b, buf, w.len) == 0);
    for (int k = 0; k < 2; k++) {
        client *t = k ? &b : &a;
        n = 99;
        CHECK(read_frame_raw(t, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_FILE_FOLDERS &&
              ocw_decode_file_folders(&p, e, OCW_MAX_FILE_FOLDERS, &n) == OCW_OK && n == 0);
    }
    client_close(&b);
    client_close(&a);
}

/* A start overtaken before its row is made (CALLS.md §1): the writer is held,
 * and alice sends a START, then a LEAVE. Released, the start's answer finds it
 * overtaken: nobody is put in that call, its row is ended at once as left, and
 * an invitation from alice is refused -- she is in no call. Her next start is
 * the one she is in: its CALL_JOINED carries that start's key. */
static void test_call_start_overtaken(void) {
    ocd_dbwriter *dbw = g_d->dbw;
    client a;
    uint64_t ua = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    ocw_call_part parts[32]; ocw_call_joined jd;

    ocd_dbwriter_hold(dbw, OCD_DBW_HOLD_WRITER);
    CHECK(call_start(&a, 0, "overtaken", 0xA1, NULL, 0) == 0);
    CHECK(call_simple(&a, OCW_MSG_CALL_LEAVE, 0) == 0);
    /* An invitation is answered by the loop alone: its refusal says the leave
     * before it was read before the writer is let go. */
    uint64_t someone[1] = { ua + 1 };
    CHECK(call_invite(&a, 1, someone, 1) == 0);
    uint16_t code = 0;
    CHECK(read_error(&a, &code) == 0 && code == OCW_ERR_NOT_IN_CALL);
    CHECK(ocd_dbwriter_jobs_waiting(dbw, OCD_JOB_CALL_START) == 1);
    ocd_dbwriter_hold(dbw, 0);
    ocd_netloop_seam_pump(g_d->t);        /* what was held, run */
    CHECK((main_db_int("SELECT COUNT(*) FROM calls WHERE subject='overtaken' AND end_reason='left' "
                                 "AND NOT EXISTS(SELECT 1 FROM call_participants p WHERE p.call_id=calls.id);") == 1));
    CHECK(call_invite(&a, 1, someone, 1) == 0);
    CHECK(read_error(&a, &code) == 0 && code == OCW_ERR_NOT_IN_CALL);   /* no call: the start was void */

    uint64_t id = start_call(&a, 0, 0xA2, NULL, 0, &jd, parts);
    CHECK(id != 0 && jd.count == 1 && parts[0].user_id == ua);
    CHECK(parts[0].device_key[0] == 0xA2);                             /* this start's */
    CHECK(call_simple(&a, OCW_MSG_CALL_LEAVE, id) == 0);
    client_close(&a);
}

/* Calls over the wire (REQ-150-152, REQ-301-305): a start with invitations,
 * joining, the roster with slots, keys and epochs, sealed keys forwarded only
 * between participants for the current epoch, the cap, declining, ending, the
 * missed-call line, one call per connection, and a non-member refused. */
/* Private DMs (PRIVATE-DM.md) through the daemon: opened to a person, shown to
 * their devices, taken by the first that answers, carried byte for byte both
 * ways, closed to anyone else, queued while a side is away, and ended. The bytes
 * here stand in for the handshake and the ciphertext: the daemon cannot tell. */
static int count_frames(client *c, uint16_t type, uint16_t code, uint64_t from_user,
                        uint8_t *last_status, int fence, int max);
static int pdm_frame_send(client *c, uint16_t type, uint64_t id, uint8_t fill, size_t len) {
    uint8_t buf[OCW_MAX_FRAME_SIZE]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    uint8_t bytes[OCW_PDM_MAX_HS], hdr[OCW_PDM_HEADER_LEN];
    memset(bytes, fill, sizeof bytes); memset(hdr, fill ^ 0x55, sizeof hdr);
    ocw_result rc = OCW_E_MALFORMED;
    if (type == OCW_MSG_PDM_OPEN) { ocw_pdm_open m = { id, { bytes, len } }; rc = ocw_encode_pdm_open(&w, OCW_PROTOCOL_VERSION, &m); }
    if (type == OCW_MSG_PDM_HS)   { ocw_pdm_hs m = { id, { bytes, len } };   rc = ocw_encode_pdm_hs(&w, OCW_PROTOCOL_VERSION, type, &m); }
    if (type == OCW_MSG_PDM_SEND) { ocw_pdm_msg m = { id, { hdr, sizeof hdr }, { bytes, len } };
                                   rc = ocw_encode_pdm_msg(&w, OCW_PROTOCOL_VERSION, type, &m); }
    if (type == OCW_MSG_PDM_END)  { ocw_pdm_end m = { id, (uint8_t)len }; rc = ocw_encode_pdm_end(&w, OCW_PROTOCOL_VERSION, &m); }
    return rc == OCW_OK ? send_frame(c, buf, w.len) : -1;
}

static int bytes_are(ocw_slice s, uint8_t fill, size_t len) {
    if (s.len != len) return 0;
    for (size_t i = 0; i < len; i++) if (s.ptr[i] != fill) return 0;
    return 1;
}

/* A SEND of `body` into `ch` from `c`. */
static int pdm_say(client *c, uint64_t ch, const char *body, uint8_t idem_fill) {
    uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s = {0};
    s.channel_id = ch;
    memset(s.idem, idem_fill, sizeof s.idem);
    s.body = ocw_slice_str(body);
    return ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK ? send_frame(c, buf, w.len) : -1;
}

/* The next BROADCAST `c` is sent, its body in `out`. */
static int pdm_heard(client *c, char *out, size_t cap) {
    ocw_header hdr; ocw_rbuf p; ocw_broadcast b;
    if (read_type(c, OCW_MSG_BROADCAST, &hdr, &p) != 0 || ocw_decode_broadcast(&p, &b) != OCW_OK) return -1;
    size_t n = b.body.len < cap - 1 ? b.body.len : cap - 1;
    memcpy(out, b.body.ptr, n); out[n] = '\0';
    return 0;
}

/* Encrypted DMs through the daemon (PRIVATE-DM.md): the handshake relayed
 * byte for byte; the conversation an ordinary DM channel marked e2e, whose
 * messages reach its two devices only and whose bodies the daemon keeps as
 * given and reads for nothing; no file in it; and closed when it ends. */
static void test_pdm_relay(void) {
    client a, b1, b2, c;
    CHECK(seam_open(&a) == 0);  CHECK(do_handshake(&a) == 0);
    CHECK(seam_open(&b1) == 0); CHECK(do_handshake(&b1) == 0);
    CHECK(seam_open(&b2) == 0); CHECK(do_handshake(&b2) == 0);
    CHECK(seam_open(&c) == 0);  CHECK(do_handshake(&c) == 0);
    uint64_t ua = 0, ub = 0, ub2 = 0, uc = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b1, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&b2, "bob", "pw-bob", &ub2) == 0);   /* bob's second device */
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    ocw_header hdr; ocw_rbuf p;
    uint16_t code = 0;
    char said[256];

    /* Not to oneself: refused, with no DM made. */
    CHECK(pdm_frame_send(&a, OCW_MSG_PDM_OPEN, ua, 0x11, 32) == 0);
    CHECK(read_type(&a, OCW_MSG_PDM_END, &hdr, &p) == 0);
    { ocw_pdm_end e; CHECK(ocw_decode_pdm_end(&p, &e) == OCW_OK && e.pdm_id == 0 && e.reason == OCW_PDM_END_REFUSED); }

    /* alice opens one to bob: she learns its id, then is given its channel, a
     * DM with bob marked e2e; both of bob's devices are invited. */
    CHECK(pdm_frame_send(&a, OCW_MSG_PDM_OPEN, ub, 0x11, 32) == 0);
    CHECK(read_type(&a, OCW_MSG_PDM_OPENED, &hdr, &p) == 0);
    ocw_pdm_opened op; CHECK(ocw_decode_pdm_opened(&p, &op) == OCW_OK && op.peer == ub && op.pdm_id != 0);
    uint64_t id = op.pdm_id;
    CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    { ocw_channel_info ci; CHECK(ocw_decode_channel_info(&p, &ci) == OCW_OK);
      CHECK(ci.channel_id == id && ci.kind == OCW_CHANNEL_KIND_DM && ci.e2e == 1 && ci.peer_id == ub && !ci.archived); }
    for (int i = 0; i < 2; i++) {
        client *b = i ? &b2 : &b1;
        CHECK(read_type(b, OCW_MSG_PDM_INVITE, &hdr, &p) == 0);
        ocw_pdm_invite inv; CHECK(ocw_decode_pdm_invite(&p, &inv) == OCW_OK);
        CHECK(inv.pdm_id == id && inv.from == ua && bytes_are(inv.hs, 0x11, 32));
    }

    /* bob's first device answers: it takes the DM and is given the channel,
     * the other is told it was taken, and alice gets the answer as sent. */
    CHECK(pdm_frame_send(&b1, OCW_MSG_PDM_HS, id, 0x22, 96) == 0);
    CHECK(read_type(&b1, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    { ocw_channel_info ci; CHECK(ocw_decode_channel_info(&p, &ci) == OCW_OK);
      CHECK(ci.channel_id == id && ci.e2e == 1 && ci.peer_id == ua); }
    CHECK(read_type(&b2, OCW_MSG_PDM_END, &hdr, &p) == 0);
    { ocw_pdm_end e; CHECK(ocw_decode_pdm_end(&p, &e) == OCW_OK && e.pdm_id == id && e.reason == OCW_PDM_END_TAKEN); }
    CHECK(read_type(&a, OCW_MSG_PDM_HS_FOR, &hdr, &p) == 0);
    { ocw_pdm_hs h; CHECK(ocw_decode_pdm_hs(&p, &h) == OCW_OK && h.pdm_id == id && bytes_are(h.hs, 0x22, 96)); }
    CHECK(pdm_frame_send(&a, OCW_MSG_PDM_HS, id, 0x33, 64) == 0);
    CHECK(read_type(&b1, OCW_MSG_PDM_HS_FOR, &hdr, &p) == 0);
    { ocw_pdm_hs h; CHECK(ocw_decode_pdm_hs(&p, &h) == OCW_OK && bytes_are(h.hs, 0x33, 64)); }
    /* The opener's first ratchet message goes the handshake's way. */
    CHECK(pdm_frame_send(&a, OCW_MSG_PDM_SEND, id, 0x44, 16) == 0);
    CHECK(read_type(&b1, OCW_MSG_PDM_MSG, &hdr, &p) == 0);
    { ocw_pdm_msg m; CHECK(ocw_decode_pdm_msg(&p, &m) == OCW_OK && m.pdm_id == id && bytes_are(m.ct, 0x44, 16)); }

    /* Messages as in any DM, kept and sent on as given (here a stand-in for
     * ciphertext), to the two devices only. */
    CHECK(pdm_say(&a, id, "oc-e2e:1:c2VhbGVkIHplYnJhZmlzaCBodHRwOi8vZXhhbXBsZS5jb20=", 0x51) == 0);
    CHECK(pdm_heard(&b1, said, sizeof said) == 0);
    CHECK(strcmp(said, "oc-e2e:1:c2VhbGVkIHplYnJhZmlzaCBodHRwOi8vZXhhbXBsZS5jb20=") == 0);
    CHECK(pdm_heard(&a, said, sizeof said) == 0);
    CHECK(pdm_say(&b1, id, "oc-e2e:1:YW5zd2Vy", 0x52) == 0);
    CHECK(pdm_heard(&a, said, sizeof said) == 0 && strcmp(said, "oc-e2e:1:YW5zd2Vy") == 0);

    /* Nobody else gets in: bob's other device is refused and sent nothing,
     * carol is not a member. */
    CHECK(pdm_say(&b2, id, "plain text from elsewhere", 0x53) == 0);
    CHECK(read_error(&b2, &code) == 0 && code == OCW_ERR_FORBIDDEN);
    /* Sent nothing: behind its fence (answered, so it is served) no message. */
    CHECK(count_frames(&b2, OCW_MSG_BROADCAST, 0, 0, NULL, 1, 0) == 0);
    CHECK(pdm_say(&c, id, "carol", 0x54) == 0);
    CHECK(read_error(&c, &code) == 0 && code != 0);

    /* No file in it. */
    {
        uint8_t fbuf[256]; ocw_wbuf w; ocw_wbuf_init(&w, fbuf, sizeof fbuf);
        ocw_upload_begin ub = { id, {0}, ocw_slice_str("x.bin"), ocw_slice_str("application/octet-stream"), 10, 0, {0} };
        memset(ub.idem, 0x55, OCW_IDEM_SIZE);
        CHECK(ocw_encode_upload_begin(&w, OCW_PROTOCOL_VERSION, &ub) == OCW_OK && send_frame(&a, fbuf, w.len) == 0);
        CHECK(read_error(&a, &code) == 0 && code == OCW_ERR_FORBIDDEN);
    }

    /* Its body is read for nothing: no preview in the list. */
    {
        uint8_t lbuf[64]; ocw_wbuf w; ocw_wbuf_init(&w, lbuf, sizeof lbuf);
        CHECK(ocw_encode_list_channels(&w, OCW_PROTOCOL_VERSION) == OCW_OK && send_frame(&a, lbuf, w.len) == 0);
        CHECK(read_type(&a, OCW_MSG_CHANNEL_LIST, &hdr, &p) == 0);
        static ocw_channel_list_entry ents[OCW_CHANNEL_LIST_PAGE]; uint16_t n = 0;
        CHECK(ocw_decode_channel_list(&p, ents, OCW_CHANNEL_LIST_PAGE, &n) == OCW_OK);
        int found = 0;
        for (uint16_t i = 0; i < n && i < OCW_CHANNEL_LIST_PAGE; i++)
            if (ents[i].channel_id == id) { found = 1; CHECK(ents[i].e2e == 1 && ents[i].preview.len == 0); }
        CHECK(found);
    }

    /* alice ends it: bob's device hears; the channel is closed, so nothing
     * more is taken in it. */
    CHECK(pdm_frame_send(&a, OCW_MSG_PDM_END, id, 0, OCW_PDM_END_CLOSED) == 0);
    CHECK(read_type(&b1, OCW_MSG_PDM_END, &hdr, &p) == 0);
    { ocw_pdm_end e; CHECK(ocw_decode_pdm_end(&p, &e) == OCW_OK && e.pdm_id == id && e.reason == OCW_PDM_END_CLOSED); }
    /* No wait: the loop takes alice's frames in order, so her END is done
     * before her next SEND is looked at. */
    CHECK(pdm_say(&a, id, "oc-e2e:1:bGF0ZQ==", 0x56) == 0);
    CHECK(read_error(&a, &code) == 0 && code == OCW_ERR_CHANNEL_ARCHIVED);

    /* A declined invitation: alice hears it, bob's other device stops showing it. */
    CHECK(pdm_frame_send(&a, OCW_MSG_PDM_OPEN, ub, 0x12, 32) == 0);
    CHECK(read_type(&a, OCW_MSG_PDM_OPENED, &hdr, &p) == 0);
    CHECK(ocw_decode_pdm_opened(&p, &op) == OCW_OK);
    CHECK(op.pdm_id != id);                             /* a new conversation each time */
    CHECK(read_type(&b1, OCW_MSG_PDM_INVITE, &hdr, &p) == 0);
    CHECK(read_type(&b2, OCW_MSG_PDM_INVITE, &hdr, &p) == 0);
    CHECK(pdm_frame_send(&b2, OCW_MSG_PDM_END, op.pdm_id, 0, OCW_PDM_END_DECLINED) == 0);
    CHECK(read_type(&a, OCW_MSG_PDM_END, &hdr, &p) == 0);
    { ocw_pdm_end e; CHECK(ocw_decode_pdm_end(&p, &e) == OCW_OK && e.pdm_id == op.pdm_id && e.reason == OCW_PDM_END_DECLINED); }
    CHECK(read_type(&b1, OCW_MSG_PDM_END, &hdr, &p) == 0);
    { ocw_pdm_end e; CHECK(ocw_decode_pdm_end(&p, &e) == OCW_OK && e.pdm_id == op.pdm_id); }

    /* A side away: what is said reaches neither its other sessions nor
     * anyone else. bob's device goes; alice speaks; a fresh sign-in by bob is
     * another session and is sent nothing of it. */
    CHECK(pdm_frame_send(&a, OCW_MSG_PDM_OPEN, ub, 0x13, 32) == 0);
    CHECK(read_type(&a, OCW_MSG_PDM_OPENED, &hdr, &p) == 0);
    CHECK(ocw_decode_pdm_opened(&p, &op) == OCW_OK);
    CHECK(read_type(&b1, OCW_MSG_PDM_INVITE, &hdr, &p) == 0);
    CHECK(pdm_frame_send(&b1, OCW_MSG_PDM_HS, op.pdm_id, 0x23, 96) == 0);
    CHECK(read_type(&a, OCW_MSG_PDM_HS_FOR, &hdr, &p) == 0);
    client_close(&b1);
    CHECK(!ocd_netloop_seam_is_open(g_d->t, b1.id));   /* bob's side is away */
    CHECK(pdm_say(&a, op.pdm_id, "oc-e2e:1:YXdheQ==", 0x57) == 0);
    client b3;
    CHECK(seam_open(&b3) == 0); CHECK(do_handshake(&b3) == 0);
    uint64_t ub3 = 0; CHECK(do_auth(&b3, "bob", "pw-bob", &ub3) == 0);
    CHECK(count_frames(&b3, OCW_MSG_BROADCAST, 0, 0, NULL, 1, 0) == 0);   /* fenced: served, and sent none of it */

    client_close(&a); client_close(&b2); client_close(&b3); client_close(&c);
}

/* The participant count of the next CALL_ROSTER `c` is sent; -1 if none. */
static int next_roster_count(client *c) {
    ocw_header hdr; ocw_rbuf p; ocw_call_part parts[32]; ocw_call_roster ro;
    if (read_type(c, OCW_MSG_CALL_ROSTER, &hdr, &p) != 0 || ocw_decode_call_roster(&p, &ro, parts, 32) != OCW_OK) return -1;
    return ro.count;
}

/* A call started from a conversation (CALLS.md §1): one message there, of the
 * call kind, naming the call and readable as its subject; its members who were
 * not asked see that and nothing of the call, and may not join it; when the
 * call ends the message says so. A start from a conversation its starter
 * cannot read is refused. */
/* A call from a thread (REQ-304): its card a reply there, as THREAD_REPLY
 * with the call, and nothing in the main scroll; a root of another
 * conversation, or a reply, is refused and makes no call. */
static int call_start_thread(client *c, uint64_t from, uint64_t root, const char *subject, uint8_t key) {
    uint8_t buf[768]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_start cs = { from, ocw_slice_str(subject), {0}, OCW_CALL_CODEC_VP9, 0, NULL, root };
    memset(cs.device_key, key, OCW_CALL_DEVICE_KEY_LEN);
    if (ocw_encode_call_start(&w, OCW_PROTOCOL_VERSION, &cs) != OCW_OK) return -1;
    return send_frame(c, buf, w.len);
}

static void test_call_from_thread(void) {
    client a, c;
    CHECK(seam_open(&a) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(seam_open(&c) == 0); CHECK(do_handshake(&c) == 0);
    uint64_t ua = 0, uc = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    ocw_header hdr; ocw_rbuf p;
    const uint64_t ch = OCD_DEFAULT_CHANNEL;
    uint8_t buf[512]; ocw_wbuf w;
    ocw_send sm; memset(&sm, 0, sizeof sm);
    sm.channel_id = ch; memset(sm.idem, 0x5A, OCW_IDEM_SIZE);
    sm.body = ocw_slice_str("the launch plan");
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &sm) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    ocw_send_ack ack; memset(&ack, 0, sizeof ack);
    CHECK(read_type(&a, OCW_MSG_SEND_ACK, &hdr, &p) == 0 && ocw_decode_send_ack(&p, &ack) == OCW_OK);
    const uint64_t root = ack.message_id;
    CHECK(root != 0);
    char q[256];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM calls;");
    long long calls0 = main_db_int(q);
    /* From the thread: carol gets a reply, a call's card, under the root. */
    CHECK(call_start_thread(&a, ch, root, "launch plan", 0xA1) == 0);
    ocw_thread_reply tr; memset(&tr, 0, sizeof tr);
    CHECK(read_type(&c, OCW_MSG_THREAD_REPLY, &hdr, &p) == 0 && ocw_decode_thread_reply(&p, &tr) == OCW_OK);
    CHECK(tr.parent_id == root && tr.channel_id == ch && tr.kind == OCW_MSG_KIND_CALL && tr.call_id != 0 && tr.author_id == ua);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE call_id=%llu AND kind=1 AND parent_id=%llu;",
             (unsigned long long)tr.call_id, (unsigned long long)root);
    CHECK(main_db_int(q) == 1);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE call_id=%llu AND parent_id IS NULL;", (unsigned long long)tr.call_id);
    CHECK(main_db_int(q) == 0);                                                  /* none in the main scroll */
    CHECK(call_simple(&a, OCW_MSG_CALL_END, tr.call_id) == 0);
    /* A reply is no root; nor is a root of another conversation. */
    uint16_t code = 0;
    CHECK(call_start_thread(&a, ch, tr.message_id, "again", 0xA2) == 0);
    CHECK(read_error(&a, &code) == 0 && code == OCW_ERR_UNKNOWN_MESSAGE);
    CHECK(call_start_thread(&a, ch, 987654321ull, "nowhere", 0xA3) == 0);
    CHECK(read_error(&a, &code) == 0 && code == OCW_ERR_UNKNOWN_MESSAGE);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM calls;");
    CHECK(main_db_int(q) == calls0 + 1);
    client_close(&c);
    client_close(&a);
}

static void test_call_message(void) {
    client a, b, c;
    CHECK(seam_open(&a) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(seam_open(&b) == 0); CHECK(do_handshake(&b) == 0);
    CHECK(seam_open(&c) == 0); CHECK(do_handshake(&c) == 0);
    uint64_t ua = 0, ub = 0, uc = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    ocw_header hdr; ocw_rbuf p; ocw_call_part parts[32]; ocw_call_joined jd;
    uint16_t code = 0;
    const uint64_t ch = OCD_DEFAULT_CHANNEL;

    CHECK(call_start(&a, ch, "Q3 pricing review", 0xA1, &ub, 1) == 0);
    CHECK(read_type(&a, OCW_MSG_CALL_JOINED, &hdr, &p) == 0 && ocw_decode_call_joined(&p, &jd, parts, 32) == OCW_OK);
    const uint64_t id = jd.call_id;
    /* carol, a member of #general who was not asked: the message, as any
     * message reaches her, and nothing of the call. */
    ocw_broadcast bc;
    do { CHECK(read_type(&c, OCW_MSG_BROADCAST, &hdr, &p) == 0 && ocw_decode_broadcast(&p, &bc) == OCW_OK); }
    while (bc.call_id != id);
    CHECK(bc.kind == OCW_MSG_KIND_CALL && bc.channel_id == ch && bc.author_id == ua);
    CHECK(bc.body.len > 17 && memmem(bc.body.ptr, bc.body.len, "Q3 pricing review", 17) != NULL);   /* contract: the body names the subject */
    const uint64_t mid = bc.message_id;
    CHECK(call_join(&c, id, 0xC3) == 0);
    CHECK(read_error(&c, &code) == 0 && code == OCW_ERR_NOT_A_MEMBER);
    CHECK(count_frames(&c, OCW_MSG_CALL_STATE, 0, 0, NULL, 1, 0) == 0);
    /* Kept with its call; one, whatever happens next. */
    char q[256];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE call_id=%llu AND kind=1 AND channel_id=%llu;",
             (unsigned long long)id, (unsigned long long)ch);
    CHECK(main_db_int(q) == 1);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM calls WHERE id=%llu AND from_channel=%llu;",
             (unsigned long long)id, (unsigned long long)ch);
    CHECK(main_db_int(q) == 1);

    /* Nobody but alice joined, and she ends it: the message says it ended,
     * and no other line is written. */
    CHECK(call_simple(&a, OCW_MSG_CALL_END, id) == 0);
    ocw_msg_edited ed;
    do { CHECK(read_type(&c, OCW_MSG_MSG_EDITED, &hdr, &p) == 0 && ocw_decode_msg_edited(&p, &ed) == OCW_OK); }
    while (ed.message_id != mid);
    CHECK(ed.body.len > 0 && memmem(ed.body.ptr, ed.body.len, "(ended after", 12) != NULL);   /* contract: the body says it ended */
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE call_id=%llu;", (unsigned long long)id);
    CHECK(main_db_int(q) == 1);

    /* A conversation alice cannot read is no place to start one from. */
    uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_channel cc = { ocw_slice_str("carolsvault"), 0, {0}, {0} };
    CHECK(ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &cc) == OCW_OK && send_frame(&c, buf, w.len) == 0);
    ocw_channel_info ci;
    CHECK(read_type(&c, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0 && ocw_decode_channel_info(&p, &ci) == OCW_OK);
    CHECK(call_start(&a, ci.channel_id, "in there", 0xA1, NULL, 0) == 0);
    CHECK(read_error(&a, &code) == 0 && code == OCW_ERR_NOT_A_MEMBER);
    client_close(&c);
    client_close(&b);
    client_close(&a);
}

/* Who may start a call from a channel (REQ-301), over the wire: carol, who
 * made the channel and manages it, keeps calls to its managers; bob's start
 * from it is refused CALLS_RESTRICTED and his connection goes on; carol's own
 * call from it asks bob, and he joins it; bob's call from nowhere is his to
 * start; every member hears the change on CHANNEL_INFO. */
static void test_call_policy_vertical(void) {
    client b, c;
    CHECK(seam_open(&b) == 0); CHECK(do_handshake(&b) == 0);
    CHECK(seam_open(&c) == 0); CHECK(do_handshake(&c) == 0);
    uint64_t ub = 0, uc = 0;
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    ocw_header hdr; ocw_rbuf p; ocw_call_part parts[32]; ocw_call_joined jd;
    uint16_t code = 0;
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_channel cc = { ocw_slice_str("callpolicy"), 1, {0}, {0} };
    CHECK(ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &cc) == OCW_OK && send_frame(&c, buf, w.len) == 0);
    ocw_channel_info ci;
    CHECK(read_type(&c, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0 && ocw_decode_channel_info(&p, &ci) == OCW_OK);
    const uint64_t room = ci.channel_id;
    CHECK(ci.call_policy == OCW_CALLS_EVERYONE);
    ocw_channel_ref jr = { room };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_join_channel(&w, OCW_PROTOCOL_VERSION, &jr) == OCW_OK && send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);

    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_update_channel up = { room, OCW_CHUP_CALLS_MANAGERS, ocw_slice_str("") };
    CHECK(ocw_encode_update_channel(&w, OCW_PROTOCOL_VERSION, &up) == OCW_OK && send_frame(&c, buf, w.len) == 0);
    int told = 0;
    for (int i = 0; i < 20 && !told; i++) {
        CHECK(read_type(&b, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0 && ocw_decode_channel_info(&p, &ci) == OCW_OK);
        told = ci.channel_id == room && ci.call_policy == OCW_CALLS_MANAGERS;
    }
    CHECK(told);

    CHECK(call_start(&b, room, "not mine to start", 0xB2, NULL, 0) == 0);
    CHECK(read_error(&b, &code) == 0 && code == OCW_ERR_CALLS_RESTRICTED);

    CHECK(call_start(&c, room, "Policy review", 0xC3, &ub, 1) == 0);
    CHECK(read_type(&c, OCW_MSG_CALL_JOINED, &hdr, &p) == 0 && ocw_decode_call_joined(&p, &jd, parts, 32) == OCW_OK);
    const uint64_t id = jd.call_id;
    CHECK(id != 0);
    CHECK(call_join(&b, id, 0xB2) == 0);
    CHECK(read_type(&b, OCW_MSG_CALL_JOINED, &hdr, &p) == 0 && ocw_decode_call_joined(&p, &jd, parts, 32) == OCW_OK &&
          jd.call_id == id);
    CHECK(call_simple(&c, OCW_MSG_CALL_END, id) == 0);

    CHECK(call_start(&b, 0, "From nowhere", 0xB2, NULL, 0) == 0);
    CHECK(read_type(&b, OCW_MSG_CALL_JOINED, &hdr, &p) == 0 && ocw_decode_call_joined(&p, &jd, parts, 32) == OCW_OK);
    CHECK(call_simple(&b, OCW_MSG_CALL_END, jd.call_id) == 0);
    client_close(&c);
    client_close(&b);
}

/* A call's chat (CALLS.md §1): a conversation the call owns, named on its
 * CALL_STATE, whose members are the call's invitees. A message in it is
 * stored, fetched with its history and found by search -- by the call's
 * people, and by nobody else -- and it is in nobody's list of conversations. */
static int chat_search(client *c, const char *q, uint64_t chat, uint64_t mid) {
    uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_search sq; memset(&sq, 0, sizeof sq);
    sq.query = ocw_slice_str(q);
    sq.limit = 50;
    if (ocw_encode_search(&w, OCW_PROTOCOL_VERSION, &sq) != OCW_OK || send_frame(c, buf, w.len) != 0) return -1;
    ocw_header hdr; ocw_rbuf p;
    if (read_type(c, OCW_MSG_SEARCH_RESULTS, &hdr, &p) != 0) return -1;
    static ocw_search_result_entry ents[64]; uint16_t n = 0; uint8_t tr = 0;
    if (ocw_decode_search_results(&p, ents, 64, &n, &tr) != OCW_OK) return -1;
    for (uint16_t i = 0; i < n; i++) if (ents[i].channel_id == chat && ents[i].message_id == mid) return 1;
    return 0;
}

/* A search limited to one conversation by id, over the wire (REQ-080): alice
 * and bob share a DM and the general channel, the same word in each; bob's
 * search scoped to the DM finds only the DM's message, and carol, who is not
 * in it, finds nothing with the same scope. */
static int scoped_search(client *c, const char *q, uint64_t ch, ocw_search_result_entry *ents, uint16_t *n) {
    uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_search sq; memset(&sq, 0, sizeof sq);
    sq.query = ocw_slice_str(q);
    sq.limit = 50;
    sq.channel_id = ch;
    if (ocw_encode_search(&w, OCW_PROTOCOL_VERSION, &sq) != OCW_OK || send_frame(c, buf, w.len) != 0) return -1;
    ocw_header hdr; ocw_rbuf p; uint8_t tr = 0;
    if (read_type(c, OCW_MSG_SEARCH_RESULTS, &hdr, &p) != 0) return -1;
    return ocw_decode_search_results(&p, ents, 64, n, &tr) == OCW_OK ? 0 : -1;
}

static void test_search_conversation_scope_vertical(void) {
    client a, b, cc;
    uint64_t ua = 0, ub = 0, uc = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(seam_open(&b) == 0 && do_handshake(&b) == 0 && do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(seam_open(&cc) == 0 && do_handshake(&cc) == 0 && do_auth(&cc, "carol", "pw", &uc) == 0);
    uint8_t buf[512]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_open_dm od = { ub };
    CHECK(ocw_encode_open_dm(&w, OCW_PROTOCOL_VERSION, &od) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    ocw_channel_info ci; CHECK(ocw_decode_channel_info(&p, &ci) == OCW_OK);
    uint64_t dm = ci.channel_id;
    const char *bodies[2] = { "quillwort in the dm", "quillwort in general" };
    uint64_t chans[2] = { dm, OCD_DEFAULT_CHANNEL }, mids[2] = { 0, 0 };
    for (int i = 0; i < 2; i++) {
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_send s = {0}; s.channel_id = chans[i]; memset(s.idem, 0xE5 + i, OCW_IDEM_SIZE); s.body = ocw_slice_str(bodies[i]);
        CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK && send_frame(&a, buf, w.len) == 0);
        CHECK(read_type(&a, OCW_MSG_BROADCAST, &hdr, &p) == 0);
        ocw_broadcast bc; CHECK(ocw_decode_broadcast(&p, &bc) == OCW_OK);
        mids[i] = bc.message_id;
    }
    static ocw_search_result_entry ents[64]; uint16_t n = 0;
    CHECK(scoped_search(&b, "quillwort", dm, ents, &n) == 0);
    CHECK(n == 1 && ents[0].channel_id == dm && ents[0].message_id == mids[0]);
    CHECK(scoped_search(&b, "quillwort", 0, ents, &n) == 0);
    CHECK(n == 2);
    CHECK(scoped_search(&cc, "quillwort", dm, ents, &n) == 0);
    CHECK(n == 0);
    (void)uc;
    client_close(&cc);
    client_close(&b);
    client_close(&a);
}

/* A test harness's barrier (protocol 54): with the test hooks off a SYNC is
 * no type this daemon knows; with them on, SYNC_DONE comes after every frame
 * the connection's earlier work produced, and a second connection's SYNC after
 * the fan-out of that work to it. */
static int send_sync(client *c, uint64_t token) {
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_sync s = { token };
    if (ocw_encode_sync(&w, OCW_PROTOCOL_VERSION, &s) != OCW_OK) return -1;
    return send_frame(c, buf, w.len);
}
/* The message id the last SEND_ACK read by saw_before_sync named. */
static uint64_t g_sync_acked;
/* Read up to SYNC_DONE `token`; whether a frame of `want` came before it. */
static int saw_before_sync(client *c, uint64_t token, uint16_t want) {
    int saw = 0;
    for (int i = 0; i < 400; i++) {
        ocw_header hdr; ocw_rbuf p;
        if (read_frame(c, &hdr, &p) != 0) return -1;
        if (hdr.msg_type == want) saw = 1;
        if (hdr.msg_type == OCW_MSG_SEND_ACK) {
            ocw_send_ack ack;
            if (ocw_decode_send_ack(&p, &ack) == OCW_OK) g_sync_acked = ack.message_id;
        }
        if (hdr.msg_type == OCW_MSG_SYNC_DONE) {
            ocw_sync d; if (ocw_decode_sync(&p, &d) != OCW_OK) return -1;
            if (d.token == token) return saw;
        }
    }
    return -1;
}

/* The test seam (netloop.h, ocd_netloop_seam_*): one connection driven in this
 * thread, with no socket, through the loop's real dispatch and a real writer
 * (run inline here) -- the dispatch the session fuzzing harness stands on. A
 * person's sign-in (the page's job, then AUTH with its token) and one message,
 * with the frames the loop wrote read back from the seam; then a frame in the
 * wrong version, which closes the connection with its error, and nothing is
 * written to it after. */
static int seam_frame(const ocd_netloop_test *t, uint16_t type, ocw_header *hdr, ocw_rbuf *p) {
    size_t len = 0;
    const uint8_t *out = ocd_netloop_seam_output(t, &len);
    for (size_t pos = 0; pos + 4 <= len; ) {   /* a frame: its length, then that much */
        size_t whole = 4 + ((size_t)out[pos] << 24 | (size_t)out[pos + 1] << 16 |
                            (size_t)out[pos + 2] << 8 | out[pos + 3]);
        if (pos + whole > len || ocw_parse_frame(out + pos, whole, hdr, p) != OCW_OK) return -1;
        if (hdr->msg_type == type) return 0;
        pos += whole;
    }
    return -1;
}

static void test_netloop_seam(void) {
    char cfgerr[128];
    const char *was = getenv("OPENCHIME_MODE");
    char mode_was[32]; snprintf(mode_was, sizeof mode_was, "%s", was ? was : "");
    setenv("OPENCHIME_MODE", "development", 1);
    setenv("OPENCHIME_DEV_TEST_HOOKS", "on", 1);
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);

    db_unlink("seam.db");
    ocd_dbwriter *dbw = ocd_dbwriter_seam_start_inline(tpath("seam.db"));
    CHECK(dbw != NULL);
    if (!dbw) goto restore;
    ocd_dbwriter_seam_set_pw_mem(dbw, 2048);
    uint64_t alice = ocd_dbwriter_register_local(dbw, "alice", "pw-seam-alice-1", OCW_ROLE_OWNER, 2048);
    CHECK(alice != 0);

    /* The sign-in page's job, as the page submits it: a token bound to the
     * challenge, which AUTH then presents with its verifier. */
    char verifier[OC_TEST_VERIFIER_CAP], challenge[OC_TEST_VERIFIER_CAP];
    CHECK(oc_test_pkce(verifier, challenge) == 0);
    uint8_t cbuf[256]; ocw_wbuf cw; ocw_wbuf_init(&cw, cbuf, sizeof cbuf);
    CHECK(ocw_encode_local_credential(&cw, ocw_slice_str("alice"), ocw_slice_str("pw-seam-alice-1")) == OCW_OK);
    ocd_job *j = ocd_job_new(OCD_JOB_AUTH, 1);
    CHECK(j != NULL);
    j->method = OCW_AUTH_LOCAL;
    j->web = OCD_WEB_SIGNIN;
    snprintf(j->web_nonce, sizeof j->web_nonce, "%s", challenge);
    CHECK(ocd_job_set_token(j, cbuf, cw.len) == 0);
    ocd_dbwriter_submit(dbw, j);
    ocd_dbwriter_seam_run(dbw);                     /* the job, done here */
    ocd_dbres *r = ocd_dbwriter_next_result(dbw);
    CHECK(r != NULL);
    if (!r) { ocd_dbwriter_stop(dbw); goto restore; }
    char tok[OC_TEST_TOKEN_CAP] = "";
    CHECK(r->type == OCD_RES_WEB_OK && r->body && r->body_len < sizeof tok);
    if (r->type == OCD_RES_WEB_OK && r->body && r->body_len < sizeof tok) {
        memcpy(tok, r->body, r->body_len); tok[r->body_len] = '\0';
    }
    ocd_dbres_free(r);

    ocd_netloop_test *t = ocd_netloop_seam_start(dbw);
    CHECK(t != NULL);
    if (!t) { ocd_dbwriter_stop(dbw); goto restore; }
    CHECK(ocd_netloop_seam_open(t, "192.0.2.10") != 0);
    uint64_t second = ocd_netloop_seam_open(t, "192.0.2.11");
    CHECK(second != 0 && ocd_netloop_seam_is_open(t, second));   /* a second connection beside it */
    ocd_netloop_seam_hangup(t, second);

    uint8_t buf[8192]; ocw_wbuf w;
    ocw_header hdr; ocw_rbuf p;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_hello h = { OCW_PROTOCOL_VERSION, OCW_PROTOCOL_VERSION, ocw_slice_str("seam") };
    CHECK(ocw_encode_hello(&w, &h) == OCW_OK);
    CHECK(ocd_netloop_seam_feed(t, buf, w.len) == 1);
    CHECK(seam_frame(t, OCW_MSG_WELCOME, &hdr, &p) == 0);
    CHECK(seam_frame(t, OCW_MSG_AUTH_CHALLENGE, &hdr, &p) == 0);
    ocd_netloop_seam_take(t);

    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_auth a = { OCW_AUTH_OIDC, ocw_slice_str(OCW_SOURCE_ID_LOCAL), ocw_slice_str(tok), ocw_slice_str(verifier), { NULL, 0 } };
    CHECK(ocw_encode_auth(&w, OCW_PROTOCOL_VERSION, &a) == OCW_OK);
    CHECK(ocd_netloop_seam_feed(t, buf, w.len) == 1);
    CHECK(seam_frame(t, OCW_MSG_AUTH_OK, &hdr, &p) == 0);
    ocw_auth_ok ok;
    CHECK(ocw_decode_auth_ok(&p, &ok) == OCW_OK && ok.user_id == alice && ok.role == OCW_ROLE_OWNER);
    CHECK(seam_frame(t, OCW_MSG_WORKSPACE_INFO, &hdr, &p) == 0);
    ocd_netloop_seam_take(t);

    /* One message: its acknowledgement and its broadcast, both written before
     * the feed returns, since the writer's answer is waited for. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s = {0}; s.channel_id = OCD_DEFAULT_CHANNEL; memset(s.idem, 0x5E, OCW_IDEM_SIZE);
    s.body = ocw_slice_str("through the seam");
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK);
    CHECK(ocd_netloop_seam_feed(t, buf, w.len) == 1);
    CHECK(seam_frame(t, OCW_MSG_SEND_ACK, &hdr, &p) == 0);
    ocw_send_ack sa;
    CHECK(ocw_decode_send_ack(&p, &sa) == OCW_OK && sa.message_id != 0 && sa.idem[0] == 0x5E);
    CHECK(seam_frame(t, OCW_MSG_BROADCAST, &hdr, &p) == 0);
    ocw_broadcast b;
    CHECK(ocw_decode_broadcast(&p, &b) == OCW_OK && b.message_id == sa.message_id &&
          b.author_id == alice && b.body.len == strlen("through the seam") &&
          memcmp(b.body.ptr, "through the seam", b.body.len) == 0);
    ocd_netloop_seam_take(t);

    /* A frame in another version: refused with its error, the connection
     * closed, and anything fed after it goes nowhere. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION - 1, &s) == OCW_OK);
    CHECK(ocd_netloop_seam_feed(t, buf, w.len) == 0);
    CHECK(seam_frame(t, OCW_MSG_ERROR, &hdr, &p) == 0);
    ocw_error er;
    CHECK(ocw_decode_error(&p, &er) == OCW_OK && er.code == OCW_ERR_VERSION_MISMATCH);
    ocd_netloop_seam_take(t);
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK);
    CHECK(ocd_netloop_seam_feed(t, buf, w.len) == 0);
    size_t after = 1;
    (void)ocd_netloop_seam_output(t, &after);
    CHECK(after == 0 && !ocd_netloop_seam_wrote_after_close(t));

    ocd_netloop_seam_stop(t);
    ocd_dbwriter_stop(dbw);
restore:
    unsetenv("OPENCHIME_DEV_TEST_HOOKS");
    if (mode_was[0]) setenv("OPENCHIME_MODE", mode_was, 1); else unsetenv("OPENCHIME_MODE");
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
}

static void test_sync_barrier(void) {
    ocd_dbwriter *dbw = g_d->dbw;
    client a, b;
    uint64_t ua = 0, ub = 0;
    char cfgerr[128];
    /* Off: refused, as a frame this daemon does not define. The setting is read
     * as each frame is, so it is off for this one connection. */
    unsetenv("OPENCHIME_DEV_TEST_HOOKS");
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(send_sync(&a, 1) == 0);
    {
        ocw_header hdr; ocw_rbuf p;
        CHECK(read_type(&a, OCW_MSG_ERROR, &hdr, &p) == 0);
        ocw_error er; CHECK(ocw_decode_error(&p, &er) == OCW_OK && er.code == OCW_ERR_UNEXPECTED_MSG_TYPE);
    }
    client_close(&a);

    setenv("OPENCHIME_DEV_TEST_HOOKS", "on", 1);
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(seam_open(&b) == 0 && do_handshake(&b) == 0 && do_auth(&b, "bob", "pw-bob", &ub) == 0);
    /* Settled first: whatever signing in queued is behind each barrier. */
    CHECK(send_sync(&a, 10) == 0); CHECK(saw_before_sync(&a, 10, 0) >= 0);
    CHECK(send_sync(&b, 11) == 0); CHECK(saw_before_sync(&b, 11, 0) >= 0);

    /* A send and the barrier right behind it: the echo comes first. */
    uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s = {0}; s.channel_id = OCD_DEFAULT_CHANNEL; memset(s.idem, 0xEB, OCW_IDEM_SIZE);
    s.body = ocw_slice_str("before the barrier");
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    g_sync_acked = 0;
    CHECK(send_sync(&a, 12) == 0);
    CHECK(saw_before_sync(&a, 12, OCW_MSG_BROADCAST) == 1);
    /* The fan-out reached bob before his own barrier's answer. */
    CHECK(send_sync(&b, 13) == 0);
    CHECK(saw_before_sync(&b, 13, OCW_MSG_BROADCAST) == 1);

    /* An edit and the barrier right behind it: the edit reaches the editor, and
     * its fan-out reaches bob, before either barrier is answered. */
    const uint64_t mid = g_sync_acked;           /* the send's, read before barrier 12 */
    CHECK(mid != 0);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_edit e = { OCD_DEFAULT_CHANNEL, mid, ocw_slice_str("edited before the barrier") };
    CHECK(ocw_encode_edit(&w, OCW_PROTOCOL_VERSION, &e) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(send_sync(&a, 14) == 0);
    CHECK(saw_before_sync(&a, 14, OCW_MSG_MSG_EDITED) == 1);
    CHECK(send_sync(&b, 15) == 0);
    CHECK(saw_before_sync(&b, 15, OCW_MSG_MSG_EDITED) == 1);

    /* A barrier deferred behind a job that sends nothing back: bob typing,
     * which reaches everyone in the channel but him, with the database held so
     * the SYNC is read while it is still outstanding. Nothing else is sent to
     * bob, since any write to him would carry the staged answer out with it:
     * both frames were read and taken in before the feed returned. Let go,
     * the job's end is all there is to carry the answer, and it still comes. */
    ocd_dbwriter_hold(dbw, OCD_DBW_HOLD_ALL);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_typing ty = { OCD_DEFAULT_CHANNEL, 0 };
    CHECK(ocw_encode_typing(&w, OCW_PROTOCOL_VERSION, &ty) == OCW_OK && send_frame(&b, buf, w.len) == 0);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_sync sy = { 16 };
    CHECK(ocw_encode_sync(&w, OCW_PROTOCOL_VERSION, &sy) == OCW_OK && send_frame(&b, buf, w.len) == 0);
    CHECK(ocd_dbwriter_jobs_waiting(dbw, OCD_JOB_TYPING) == 1);
    ocd_dbwriter_hold(dbw, 0);
    CHECK(saw_before_sync(&b, 16, 0) >= 0);

    client_close(&b);
    client_close(&a);
    /* The setting as the suite runs with it. */
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
}

static void test_call_chat(void) {
    client a, b, c;
    CHECK(seam_open(&a) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(seam_open(&b) == 0); CHECK(do_handshake(&b) == 0);
    CHECK(seam_open(&c) == 0); CHECK(do_handshake(&c) == 0);
    uint64_t ua = 0, ub = 0, uc = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    ocw_header hdr; ocw_rbuf p; ocw_call_part parts[32]; ocw_call_joined jd;
    ocw_call_state st; uint64_t sp[32], si[32];
    uint16_t code = 0;

    const uint64_t id = start_call(&a, OCD_DEFAULT_CHANNEL, 0xA1, &ub, 1, &jd, parts);
    CHECK(id != 0);
    do { CHECK(read_state(&b, &st, sp, si) == 0); } while (st.call_id != id);
    const uint64_t chat = st.chat_channel;
    CHECK(chat != 0 && chat != OCD_DEFAULT_CHANNEL);
    char q[256];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM channels WHERE id=%llu AND call_id=%llu AND kind='dm' AND dm_key IS NULL;",
             (unsigned long long)chat, (unsigned long long)id);
    CHECK(main_db_int(q) == 1);

    /* bob, asked but not joined, says something in it: alice hears it, carol
     * does not, and it is kept. */
    CHECK(pdm_say(&b, chat, "the zanzibar numbers are in", 0x61) == 0);
    ocw_broadcast bc;
    do { CHECK(read_type(&a, OCW_MSG_BROADCAST, &hdr, &p) == 0 && ocw_decode_broadcast(&p, &bc) == OCW_OK); }
    while (bc.channel_id != chat);
    CHECK(bc.author_id == ub);
    const uint64_t mid = bc.message_id;
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE id=%llu AND channel_id=%llu;",
             (unsigned long long)mid, (unsigned long long)chat);
    CHECK(main_db_int(q) == 1);

    /* Its history, for one of the call's people; a refusal for carol. */
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_history_request hr = { chat, 0, 50 };
        CHECK(ocw_encode_history_request(&w, OCW_PROTOCOL_VERSION, &hr) == OCW_OK && send_frame(&a, buf, w.len) == 0);
        int found = 0;
        for (int i = 0; i < 64 && !found; i++) {
            if (read_type(&a, OCW_MSG_BROADCAST, &hdr, &p) != 0) break;
            if (ocw_decode_broadcast(&p, &bc) == OCW_OK && bc.channel_id == chat && bc.message_id == mid) found = 1;
        }
        CHECK(found);
        /* carol asks for it and is given none of it. */
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_history_request(&w, OCW_PROTOCOL_VERSION, &hr) == OCW_OK && send_frame(&c, buf, w.len) == 0);
        int done = 0, leaked = 0;
        for (int i = 0; i < 64 && !done; i++) {
            if (read_frame_raw(&c, &hdr, &p) != 0) break;
            if (hdr.msg_type == OCW_MSG_BACKFILL_DONE) done = 1;
            if (hdr.msg_type == OCW_MSG_BROADCAST && ocw_decode_broadcast(&p, &bc) == OCW_OK && bc.channel_id == chat) leaked = 1;
        }
        CHECK(done && !leaked);
        CHECK(pdm_say(&c, chat, "let me in", 0x62) == 0);
        CHECK(read_error(&c, &code) == 0 && code != 0);
    }

    /* Found by search for the call's people, and not for carol. */
    CHECK(chat_search(&a, "zanzibar", chat, mid) == 1);
    CHECK(chat_search(&b, "zanzibar", chat, mid) == 1);
    CHECK(chat_search(&c, "zanzibar", chat, mid) == 0);

    /* In nobody's list of conversations. */
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_list_channels(&w, OCW_PROTOCOL_VERSION) == OCW_OK && send_frame(&a, buf, w.len) == 0);
        CHECK(read_type(&a, OCW_MSG_CHANNEL_LIST, &hdr, &p) == 0);
        static ocw_channel_list_entry ents[OCW_CHANNEL_LIST_PAGE]; uint16_t n = 0;
        CHECK(ocw_decode_channel_list(&p, ents, OCW_CHANNEL_LIST_PAGE, &n) == OCW_OK && n > 0);
        int listed = 0;
        for (uint16_t i = 0; i < n && i < OCW_CHANNEL_LIST_PAGE; i++) if (ents[i].channel_id == chat) listed = 1;
        CHECK(!listed);
    }

    /* Someone asked later is a member of it too. */
    CHECK(call_invite(&a, id, &uc, 1) == 0);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM channel_members WHERE channel_id=%llu AND user_id=%llu;",
             (unsigned long long)chat, (unsigned long long)uc);
    CHECK(main_db_int(q) == 1);
    CHECK(chat_search(&c, "zanzibar", chat, mid) == 1);

    CHECK(call_simple(&a, OCW_MSG_CALL_END, id) == 0);
    client_close(&c);
    client_close(&b);
    client_close(&a);
}

/* `s` is `t`, byte for byte. */
static int slice_eq(ocw_slice s, const char *t) {
    size_t n = strlen(t);
    return s.len == n && (n == 0 || memcmp(s.ptr, t, n) == 0);
}

/* A page of `c`'s call history: its entry for `call_id`, 1 if found, 0 not. */
static int history_entry(client *c, uint64_t call_id, ocw_call_hist_entry *out) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_history ch = { 0, OCW_CALL_HISTORY_PAGE };
    if (ocw_encode_call_history(&w, OCW_PROTOCOL_VERSION, &ch) != OCW_OK || send_frame(c, buf, w.len) != 0) return -1;
    ocw_header hdr; ocw_rbuf p;
    if (read_type(c, OCW_MSG_CALL_HISTORY_PAGE, &hdr, &p) != 0) return -1;
    static ocw_call_hist_entry ents[OCW_CALL_HISTORY_PAGE];
    ocw_call_history_page pg;
    if (ocw_decode_call_history_page(&p, &pg, ents, OCW_CALL_HISTORY_PAGE) != OCW_OK) return -1;
    for (uint16_t i = 0; i < pg.count; i++) if (ents[i].call_id == call_id) { *out = ents[i]; return 1; }
    return 0;
}

static ocw_call_stay g_ps[OCW_CALL_PAGE_STAYS];
static ocw_call_invitee g_pi[OCW_CALL_PAGE_INVITEES];
static ocw_call_event g_pe[OCW_CALL_PAGE_EVENTS];
static ocw_call_recording g_pr[OCW_CALL_PAGE_RECORDINGS];
static ocw_call_tline g_pl[OCW_CALL_PAGE_LINES];
/* `c`'s page of `call_id` into `pg` (arrays g_p*): 0, or the refusal's code. */
static int call_page(client *c, uint64_t call_id, ocw_call_page *pg) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_detail cd = { call_id, 0 };
    if (ocw_encode_call_detail(&w, OCW_PROTOCOL_VERSION, &cd) != OCW_OK || send_frame(c, buf, w.len) != 0) return -1;
    ocw_header hdr; ocw_rbuf p;
    for (int i = 0; i < 64; i++) {
        if (read_frame_raw(c, &hdr, &p) != 0) return -1;
        if (hdr.msg_type == OCW_MSG_ERROR) { ocw_error er; return ocw_decode_error(&p, &er) == OCW_OK ? er.code : -1; }
        if (hdr.msg_type == OCW_MSG_CALL_PAGE)
            return ocw_decode_call_page(&p, pg, g_ps, g_pi, g_pe, g_pr, g_pl) == OCW_OK && pg->call_id == call_id ? 0 : -1;
    }
    return -1;
}

static int call_delete(client *c, uint64_t call_id, uint8_t what, uint64_t id) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_delete cd = { call_id, what, id };
    if (ocw_encode_call_delete(&w, OCW_PROTOCOL_VERSION, OCW_MSG_CALL_DELETE, &cd) != OCW_OK) return -1;
    return send_frame(c, buf, w.len);
}

/* A transcript line's search hit for `c`: 1 if `call_id`'s line is found. */
static int transcript_hit(client *c, const char *q, uint64_t call_id) {
    uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_search sq; memset(&sq, 0, sizeof sq);
    sq.query = ocw_slice_str(q);
    sq.limit = 50;
    if (ocw_encode_search(&w, OCW_PROTOCOL_VERSION, &sq) != OCW_OK || send_frame(c, buf, w.len) != 0) return -1;
    ocw_header hdr; ocw_rbuf p;
    if (read_type(c, OCW_MSG_SEARCH_RESULTS, &hdr, &p) != 0) return -1;
    static ocw_search_result_entry ents[64]; uint16_t n = 0; uint8_t tr = 0;
    if (ocw_decode_search_results(&p, ents, 64, &n, &tr) != OCW_OK) return -1;
    for (uint16_t i = 0; i < n && i < 64; i++)
        if (ents[i].call_id == call_id && ents[i].line_id != 0 && ents[i].message_id == 0) return 1;
    return 0;
}

/* Calls home and a call's page (CALLS.md §1): each person's history says how
 * they saw a call -- took part, declined, missed, asked to one running -- and
 * a call's page, with its people, times and timeline, is for those asked to it
 * and nobody else. A transcript stored through the daemon's transcript
 * function is on the page and found by search for them alone; an admin
 * deletes it, which a member may not. */
static void test_call_history(void) {
    ocd_dbwriter *dbw = g_d->dbw;
    client a, b, c, d, r;
    CHECK(seam_open(&a) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(seam_open(&b) == 0); CHECK(do_handshake(&b) == 0);
    CHECK(seam_open(&c) == 0); CHECK(do_handshake(&c) == 0);
    CHECK(seam_open(&d) == 0); CHECK(do_handshake(&d) == 0);
    CHECK(seam_open(&r) == 0); CHECK(do_handshake(&r) == 0);
    uint64_t ua = 0, ub = 0, uc = 0, ud = 0, ur = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    CHECK(do_auth(&d, "bf-reader", "pw", &ud) == 0);
    CHECK(do_auth(&r, "bf-sender", "pw", &ur) == 0);   /* asked to nothing here */
    ocw_call_part parts[32]; ocw_call_joined jd; ocw_call_state st; uint64_t sp[32], si[32];
    uint16_t code = 0;

    /* alice asks bob and carol (three is the cap here), and the reader once
     * carol has said no; bob comes and goes; the reader never answers; roy is
     * not asked. alice renames it and ends it. */
    uint64_t two[2] = { ub, uc };
    const uint64_t id = start_call(&a, 0, 0xA1, two, 2, &jd, parts);
    CHECK(id != 0);
    CHECK(join_call(&b, id, 0xB2, &jd, parts) == 0);
    CHECK(call_simple(&b, OCW_MSG_CALL_LEAVE, id) == 0);
    CHECK(call_simple(&c, OCW_MSG_CALL_DECLINE, id) == 0);
    do { CHECK(read_state(&a, &st, sp, si) == 0); } while (st.n_invited != 0);
    CHECK(call_invite(&a, id, &ud, 1) == 0);
    CHECK(call_subject(&a, id, "margins") == 0);
    do { CHECK(read_state(&d, &st, sp, si) == 0); } while (st.subject.len != 7);
    /* While it runs, the reader is asked and has not answered -- once the
     * record has the invitation (it is written as it happens, beside the call). */
    char q[256];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_invitees WHERE call_id=%llu AND user_id=%llu;",
             (unsigned long long)id, (unsigned long long)ud);
    CHECK(main_db_int(q) == 1);
    ocw_call_hist_entry e;
    CHECK(history_entry(&d, id, &e) == 1 && (e.flags & OCW_CALL_HIST_PENDING) && e.end_reason == OCW_CALL_RUNNING);
    CHECK(call_simple(&a, OCW_MSG_CALL_END, id) == 0);
    do { CHECK(read_state(&d, &st, sp, si) == 0); } while (!st.ended);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM calls WHERE id=%llu AND end_reason='ended' AND subject='margins';",
             (unsigned long long)id);
    CHECK(main_db_int(q) == 1);

    CHECK(history_entry(&a, id, &e) == 1 && (e.flags & OCW_CALL_HIST_JOINED) && slice_eq(e.subject, "margins"));
    CHECK(e.end_reason == OCW_CALL_ENDED_ALL && e.ended_at >= e.started_at && e.n_people == 2 && e.chat_channel != 0);
    CHECK(history_entry(&b, id, &e) == 1 && e.flags == OCW_CALL_HIST_JOINED);
    CHECK(history_entry(&c, id, &e) == 1 && e.flags == OCW_CALL_HIST_DECLINED);
    CHECK(history_entry(&d, id, &e) == 1 && e.flags == OCW_CALL_HIST_MISSED);
    CHECK(history_entry(&r, id, &e) == 0);

    /* The page: bob, who took part, and the reader, who did not, see it; roy
     * is refused. */
    ocw_call_page pg;
    CHECK(call_page(&b, id, &pg) == 0);
    CHECK(slice_eq(pg.subject, "margins") && pg.starter == ua && pg.end_reason == OCW_CALL_ENDED_ALL);
    CHECK(pg.n_stays == 2 && pg.n_invitees == 4 && pg.n_recordings == 0 && !pg.has_transcript);
    { int b_left = 0, c_declined = 0, renamed = 0;
      for (uint16_t i = 0; i < pg.n_stays; i++) if (g_ps[i].user_id == ub && g_ps[i].left_at >= g_ps[i].joined_at) b_left = 1;
      for (uint16_t i = 0; i < pg.n_invitees; i++) if (g_pi[i].user_id == uc && g_pi[i].declined_at) c_declined = 1;
      for (uint16_t i = 0; i < pg.n_events; i++)
          if (g_pe[i].kind == OCW_CALL_EV_SUBJECT && g_pe[i].user_id == ua && slice_eq(g_pe[i].detail, "margins")) renamed = 1;
      CHECK(b_left && c_declined && renamed); }
    CHECK(call_page(&d, id, &pg) == 0);
    CHECK(call_page(&r, id, &pg) == OCW_ERR_NOT_A_MEMBER);

    /* A transcript, stored through the daemon's transcript function. */
    ocd_transcript_line tl[2] = {
        { ub, 1000, 2500, (char *)"the quillwort margin is thin" },
        { ua, 2600, 4000, (char *)"then we raise it" },
    };
    CHECK(ocd_dbwriter_call_transcript(dbw, id, "en", tl, 2) == 0);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_transcript_lines l JOIN call_transcripts t ON t.id=l.transcript_id "
             "WHERE t.call_id=%llu;", (unsigned long long)id);
    CHECK(main_db_int(q) == 2);
    CHECK(call_page(&b, id, &pg) == 0 && pg.has_transcript && pg.n_lines_total == 2 && pg.n_lines == 2);
    CHECK(slice_eq(pg.transcript_lang, "en") && g_pl[0].speaker == ub && g_pl[0].start_ms == 1000 &&
          slice_eq(g_pl[0].text, "the quillwort margin is thin"));
    CHECK(history_entry(&b, id, &e) == 1 && (e.flags & OCW_CALL_HIST_TRANSCRIPT));
    /* Found by those asked, the decliner too, and not by roy. */
    CHECK(transcript_hit(&b, "quillwort", id) == 1);
    CHECK(transcript_hit(&c, "quillwort", id) == 1);
    CHECK(transcript_hit(&r, "quillwort", id) == 0);

    /* bob may not delete it; alice, an admin, may, and those asked are told. */
    CHECK(call_delete(&b, id, OCW_CALL_DEL_TRANSCRIPT, 0) == 0);
    CHECK(read_error(&b, &code) == 0 && code == OCW_ERR_FORBIDDEN);
    CHECK(call_delete(&a, id, OCW_CALL_DEL_TRANSCRIPT, 0) == 0);
    ocw_header hdr; ocw_rbuf p; ocw_call_delete del;
    CHECK(read_type(&b, OCW_MSG_CALL_DELETED, &hdr, &p) == 0 && ocw_decode_call_delete(&p, &del) == OCW_OK);
    CHECK(del.call_id == id && del.what == OCW_CALL_DEL_TRANSCRIPT);
    CHECK(read_type(&a, OCW_MSG_CALL_DELETED, &hdr, &p) == 0);
    CHECK(call_page(&b, id, &pg) == 0 && !pg.has_transcript && pg.n_lines == 0);
    CHECK(transcript_hit(&b, "quillwort", id) == 0);
    CHECK(main_db_int(q) == 0);

    client_close(&r);
    client_close(&d);
    client_close(&c);
    client_close(&b);
    client_close(&a);
}

static int call_record(client *c, uint64_t call_id, int on) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_record m = { call_id, (uint8_t)on };
    if (ocw_encode_call_record(&w, OCW_PROTOCOL_VERSION, &m) != OCW_OK) return -1;
    return send_frame(c, buf, w.len);
}

/* The next roster `c` is sent: its epoch, and the Recorder's part in it (1
 * there, 0 not); -1 if none came. */
static int roster_recorder(client *c, uint32_t *epoch, int *count) {
    ocw_header hdr; ocw_rbuf p; ocw_call_part parts[32]; ocw_call_roster ro;
    if (read_type(c, OCW_MSG_CALL_ROSTER, &hdr, &p) != 0 || ocw_decode_call_roster(&p, &ro, parts, 32) != OCW_OK) return -1;
    if (epoch) *epoch = ro.epoch;
    if (count) *count = ro.count;
    for (uint16_t i = 0; i < ro.count; i++)
        if (parts[i].flags & OCW_CALL_PART_RECORDER) return parts[i].user_id == OCW_CALL_RECORDER_ID ? 1 : -1;
    return 0;
}

/* The engine, as a test has it (CALLS.md §8): the stand-in codecs. */
#define CALLREC_STAND_IN (&ocd_callrec_stub_codecs)

/* Recording a call (CALLS.md §8). A daemon without the engine names no
 * call-recording and refuses a recording; so does one whose admin turned it
 * off. Where it is offered, anyone in the call starts it: the Recorder joins
 * at a new epoch, marked RECORDER, not counted toward the cap; the call says
 * it is recorded, its row and spool are made, and the timeline has it. Anyone
 * stops it: the Recorder leaves at a new epoch and the recording waits to be
 * processed. */
static void test_call_recording(void) {
    client a, b, c;
    CHECK(seam_open(&a) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(seam_open(&b) == 0); CHECK(do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0, uc = 0;
    ocd_netloop_set_callrec(NULL);
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(!g_auth_callrec);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    ocw_call_part parts[32]; ocw_call_joined jd; ocw_call_state st; uint64_t sp[32], si[32];
    uint16_t code = 0;
    const uint64_t id = start_call(&a, 0, 0xA1, &ub, 1, &jd, parts);
    CHECK(id != 0 && join_call(&b, id, 0xB2, &jd, parts) == 0);
    const uint32_t epoch0 = jd.epoch;

    /* Not built in: refused. */
    CHECK(call_record(&a, id, 1) == 0);
    CHECK(read_error(&a, &code) == 0 && code == OCW_ERR_RECORDING_UNAVAILABLE);
    /* Built in, turned off by an admin: not offered, and refused. */
    ocd_netloop_set_callrec(CALLREC_STAND_IN);
    char cfgerr[128];
    setenv("OPENCHIME_CALL_RECORDING", "off", 1);
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    CHECK(seam_open(&c) == 0 && do_handshake(&c) == 0 && do_auth(&c, "carol", "pw", &uc) == 0);
    CHECK(!g_auth_callrec);
    client_close(&c);
    CHECK(call_record(&a, id, 1) == 0);
    CHECK(read_error(&a, &code) == 0 && code == OCW_ERR_RECORDING_UNAVAILABLE);
    /* On: offered. */
    unsetenv("OPENCHIME_CALL_RECORDING");
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    CHECK(seam_open(&c) == 0 && do_handshake(&c) == 0 && do_auth(&c, "carol", "pw", &uc) == 0);
    CHECK(g_auth_callrec);

    /* bob starts it: alice's roster has the Recorder at a new epoch, and the
     * call says it is recorded. */
    CHECK(call_record(&b, id, 1) == 0);
    uint32_t e1 = 0; int count = 0;
    int got = 0;
    for (int i = 0; i < 4 && got != 1; i++) got = roster_recorder(&a, &e1, &count);
    CHECK(got == 1 && e1 > epoch0 && count == 3);
    do { CHECK(read_state(&a, &st, sp, si) == 0); } while (!(st.flags & OCW_CALL_STATE_RECORDING));
    CHECK(st.n_parts == 2);                                /* the people: the Recorder is not one */
    CHECK(st.rec_by == ub);                                /* and who is recording it */
    char q[300];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_recordings WHERE call_id=%llu AND state='recording' "
             "AND started_by=%llu AND spool LIKE '%%/recordings/' || id;", (unsigned long long)id, (unsigned long long)ub);
    CHECK(main_db_int(q) == 1);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_events WHERE call_id=%llu AND kind='record_on' AND user_id=%llu;",
             (unsigned long long)id, (unsigned long long)ub);
    CHECK(main_db_int(q) == 1);
    {   /* its spool, made */
        char path[700];
        snprintf(q, sizeof q, "SELECT id FROM call_recordings WHERE call_id=%llu;", (unsigned long long)id);
        snprintf(path, sizeof path, "%s/recordings/%d/meta", tpath("data"), main_db_int(q));
        struct stat sb;
        CHECK(stat(path, &sb) == 0 && sb.st_size == 30);
        /* ...and who is in it and asked, for its picture: both of them, by name
         * (ocd_callrec_person: user, name length, name, key length, key). */
        snprintf(path, sizeof path, "%s/recordings/%d/people", tpath("data"), main_db_int(q));
        ocd_netloop_seam_pump(g_d->t);
        CHECK(stat(path, &sb) == 0 && sb.st_size >= 2 * (9 + 1));
    }
    /* Not counted toward the cap (three here): carol, asked, gets in beside
     * the two people and the Recorder. */
    CHECK(call_invite(&a, id, &uc, 1) == 0);
    do { CHECK(read_state(&c, &st, sp, si) == 0); } while (st.call_id != id);
    CHECK(st.flags & OCW_CALL_STATE_RECORDING);              /* told on being asked */
    CHECK(join_call(&c, id, 0xC3, &jd, parts) == 0 && jd.count == 4);
    { int rec = 0; for (uint16_t i = 0; i < jd.count; i++) if (parts[i].flags & OCW_CALL_PART_RECORDER) rec = 1; CHECK(rec); }

    /* alice stops it: a new epoch without it; the recording waits to be
     * processed (the worker held, so it is seen waiting). */
    ocd_netloop_hold_callrec(1);
    CHECK(call_record(&a, id, 0) == 0);
    got = -1;
    for (int i = 0; i < 6 && got != 0; i++) got = roster_recorder(&b, &e1, &count);
    CHECK(got == 0 && count == 3);
    do { CHECK(read_state(&b, &st, sp, si) == 0); } while (st.flags & OCW_CALL_STATE_RECORDING);
    CHECK(st.rec_by == 0);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_recordings WHERE call_id=%llu AND state='processing' "
             "AND stopped_at_ms >= started_at_ms;", (unsigned long long)id);
    CHECK(main_db_int(q) == 1);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_events WHERE call_id=%llu AND kind='record_off' AND user_id=%llu;",
             (unsigned long long)id, (unsigned long long)ua);
    CHECK(main_db_int(q) == 1);
    ocd_netloop_hold_callrec(0);
    ocd_netloop_seam_work(g_d->t);             /* let go, the worker makes what waited */
    ocd_netloop_seam_work(g_d->t);             /* and anything queued behind it: made once, not again */
    /* Nobody here sent a sound or a picture: there is nothing to make, so it
     * is closed as failed, with why, and its spool is gone. (A recording made
     * is test_client_core's, where the clients send.) The first recording
     * since the start is made once: starting the worker asked for those an
     * earlier start left, and this one is not among them. */
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_recordings WHERE call_id=%llu AND state='failed' "
             "AND spool IS NULL AND attachment_id IS NULL AND error='nothing was recorded';", (unsigned long long)id);
    CHECK(main_db_int(q) == 1);
    {
        char path[700];
        snprintf(q, sizeof q, "SELECT id FROM call_recordings WHERE call_id=%llu;", (unsigned long long)id);
        snprintf(path, sizeof path, "%s/recordings/%d", tpath("data"), main_db_int(q));
        struct stat sb;
        CHECK(stat(path, &sb) != 0);
    }
    /* A stop with nothing recording is nothing; someone outside the call may not. */
    CHECK(call_record(&a, id, 0) == 0);
    CHECK(call_simple(&a, OCW_MSG_CALL_END, id) == 0);
    do { CHECK(read_state(&c, &st, sp, si) == 0); } while (!st.ended);
    CHECK(call_record(&c, id, 1) == 0);
    CHECK(read_error(&c, &code) == 0 && code == OCW_ERR_NOT_IN_CALL);

    ocd_netloop_set_callrec(NULL);
    client_close(&c);
    client_close(&b);
    client_close(&a);
}

/* A daemon started over a database with a call left open (CALLS.md §1): the
 * call ends by a stop, at the last thing it recorded, with every stay closed,
 * and the message it left says it ended. */
static void test_calls_closed_at_start(void) {
    db_unlink("itest_callstop.db");
    ocd_dbwriter *dbw = ocd_dbwriter_seam_start_inline(tpath("itest_callstop.db"));
    CHECK(dbw != NULL);
    if (!dbw) return;
    CHECK(ocd_dbwriter_register_local(dbw, "alice", "pw-alice", OCW_ROLE_OWNER, 2048) != 0);
    ocd_dbwriter_stop(dbw);
    sqlite3 *db = NULL;
    CHECK(sqlite3_open(tpath("itest_callstop.db"), &db) == SQLITE_OK);
    CHECK(sqlite3_exec(db,
        "INSERT INTO calls(id, subject, starter, from_channel, started_at_ms) "
        "  SELECT 1, 'standup', id, 1, 1000 FROM users WHERE subject LIKE '%alice';"
        "INSERT INTO call_participants(call_id, user_id, joined_at_ms) SELECT 1, starter, 1000 FROM calls;"
        "INSERT INTO call_events(call_id, at_ms, user_id, kind) SELECT 1, 61000, starter, 'camera_on' FROM calls;"
        "INSERT INTO messages(channel_id, author_id, body, created_at_ms, kind, call_id) "
        "  SELECT 1, starter, 'alice started a call: standup', 1000, 1, 1 FROM calls;",
        NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(db);
    dbw = ocd_dbwriter_seam_start_inline(tpath("itest_callstop.db"));
    CHECK(dbw != NULL);
    if (dbw) ocd_dbwriter_stop(dbw);
    db = NULL;
    CHECK(sqlite3_open(tpath("itest_callstop.db"), &db) == SQLITE_OK);
    sqlite3_stmt *st = NULL;
    CHECK(sqlite3_prepare_v2(db,
        "SELECT (SELECT COUNT(*) FROM calls WHERE id=1 AND end_reason='stopped' AND ended_at_ms=61000),"
        "       (SELECT COUNT(*) FROM call_participants WHERE call_id=1 AND left_at_ms=61000),"
        "       (SELECT COUNT(*) FROM messages WHERE call_id=1 AND body LIKE '%(ended after 1 minute)');",
        -1, &st, NULL) == SQLITE_OK);
    CHECK(sqlite3_step(st) == SQLITE_ROW);
    CHECK(sqlite3_column_int(st, 0) == 1 && sqlite3_column_int(st, 1) == 1 && sqlite3_column_int(st, 2) == 1);
    sqlite3_finalize(st);
    sqlite3_close(db);
    db_unlink("itest_callstop.db");
}

/* Calls over the wire (REQ-150-152, REQ-301-305, CALLS.md §1): a start with a
 * subject and invitations and no conversation; joining, only for invitees; the
 * roster with slots, keys and epochs; sealed keys forwarded only between
 * participants for the current epoch; the cap; declining; a rename; ending;
 * no missed-call line; one call per connection; two calls at once; and
 * CALL_STATE to a call's participants and invitees and nobody else. */
static void test_call_vertical(void) {
    client a, b, c, d;
    CHECK(seam_open(&a) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(seam_open(&b) == 0); CHECK(do_handshake(&b) == 0);
    CHECK(seam_open(&c) == 0); CHECK(do_handshake(&c) == 0);
    CHECK(seam_open(&d) == 0); CHECK(do_handshake(&d) == 0);
    uint64_t ua = 0, ub = 0, uc = 0, ud = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    CHECK(do_auth(&d, "bf-reader", "pw", &ud) == 0);

    ocw_header hdr; ocw_rbuf p; ocw_call_part parts[32]; uint64_t sp[32], si[32];
    ocw_call_state st; uint16_t code = 0;

    /* No subject, no call. */
    uint64_t inv_b[1] = { ub };
    CHECK(call_start(&a, 0, "   ", 0xA1, inv_b, 1) == 0);
    CHECK(read_error(&a, &code) == 0 && code == OCW_ERR_CALL_SUBJECT);

    /* alice starts "standup", asking bob: she is in it alone, at slot 0, epoch 1. */
    ocw_call_joined jd;
    uint64_t call_id = start_call(&a, 0, 0xA1, inv_b, 1, &jd, parts);
    CHECK(call_id != 0 && jd.count == 1 && parts[0].user_id == ua && jd.slot == 0);
    CHECK(jd.epoch == 1 && jd.starter == ua && jd.started_at > 0);
    CHECK(parts[0].device_key[0] == 0xA1);
    /* Its row: the subject, the starter, no conversation, running; alice and
     * bob its invitees. */
    char q[256];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM calls WHERE id=%llu AND subject='standup' AND starter=%llu "
             "AND from_channel IS NULL AND ended_at_ms IS NULL;", (unsigned long long)call_id, (unsigned long long)ua);
    CHECK(main_db_int(q) == 1);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_invitees WHERE call_id=%llu;", (unsigned long long)call_id);
    CHECK(main_db_int(q) == 2);

    /* bob hears of it: a CALL_STATE naming its subject, alice in it, himself invited. */
    CHECK(read_state(&b, &st, sp, si) == 0);
    CHECK(st.call_id == call_id && st.starter == ua && !st.ended && st.from_channel == 0);
    CHECK(st.subject.len == 7 && memcmp(st.subject.ptr, "standup", 7) == 0);
    CHECK(st.n_parts == 1 && sp[0] == ua && st.n_invited == 1 && si[0] == ub);

    /* carol was not asked: she may not join, and has been told nothing. */
    CHECK(call_join(&c, call_id, 0xC3) == 0);
    CHECK(read_error(&c, &code) == 0 && code == OCW_ERR_NOT_A_MEMBER);
    CHECK(count_frames(&c, OCW_MSG_CALL_STATE, 0, 0, NULL, 1, 0) == 0);

    /* bob joins: two participants, epoch 2, each with a key and a slot of its
     * own; alice's roster says the same, and the invitation is taken. */
    CHECK(join_call(&b, call_id, 0xB2, &jd, parts) == 0);
    CHECK(jd.count == 2 && jd.epoch == 2 && jd.slot == 1 && jd.starter == ua);
    CHECK(read_type(&a, OCW_MSG_CALL_ROSTER, &hdr, &p) == 0);
    ocw_call_roster ro; CHECK(ocw_decode_call_roster(&p, &ro, parts, 32) == OCW_OK);
    CHECK(ro.count == 2 && ro.epoch == 2 && ro.call_id == call_id);
    int seen_b = 0;
    for (int i = 0; i < ro.count; i++) if (parts[i].user_id == ub && parts[i].device_key[5] == 0xB2) seen_b = 1;
    CHECK(seen_b);
    do { CHECK(read_state(&a, &st, sp, si) == 0); } while (st.n_parts != 2);
    CHECK(st.n_invited == 0);

    /* Sealed keys: alice's copy for bob reaches bob; a copy for carol, who is
     * not in the call, reaches nobody; a copy for an old epoch is dropped. */
    {
        uint8_t s1[OCW_CALL_SEALED_LEN], s2[OCW_CALL_SEALED_LEN], s3[OCW_CALL_SEALED_LEN];
        memset(s1, 0x11, sizeof s1); memset(s2, 0x22, sizeof s2); memset(s3, 0x33, sizeof s3);
        uint8_t buf[512]; ocw_wbuf w;
        ocw_call_key_entry stale_e[1] = { { ub, { s3, sizeof s3 } } };
        ocw_call_key stale = { call_id, 1, 1, stale_e };
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_call_key(&w, OCW_PROTOCOL_VERSION, &stale) == OCW_OK && send_frame(&a, buf, w.len) == 0);
        ocw_call_key_entry e[2] = { { uc, { s2, sizeof s2 } }, { ub, { s1, sizeof s1 } } };
        ocw_call_key ck = { call_id, 2, 2, e };
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_call_key(&w, OCW_PROTOCOL_VERSION, &ck) == OCW_OK && send_frame(&a, buf, w.len) == 0);
        CHECK(read_type(&b, OCW_MSG_CALL_KEY_FOR, &hdr, &p) == 0);
        ocw_call_key_for kf; CHECK(ocw_decode_call_key_for(&p, &kf) == OCW_OK);
        CHECK(kf.sender == ua && kf.epoch == 2 && kf.call_id == call_id);
        CHECK(kf.sealed.len == OCW_CALL_SEALED_LEN && kf.sealed.ptr[0] == 0x11);   /* not the stale 0x33 */
        /* carol is not in the call, so she may not send keys into it. */
        ocw_call_key_entry ce[1] = { { ua, { s2, sizeof s2 } } };
        ocw_call_key cck = { call_id, 2, 1, ce };
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_call_key(&w, OCW_PROTOCOL_VERSION, &cck) == OCW_OK && send_frame(&c, buf, w.len) == 0);
        CHECK(read_error(&c, &code) == 0 && code == OCW_ERR_NOT_IN_CALL);
    }

    /* The cap is 3 here: two in the call and two invited would be four. */
    uint64_t two[2] = { uc, ud };
    CHECK(call_invite(&a, call_id, two, 2) == 0);
    CHECK(read_error(&a, &code) == 0 && code == OCW_ERR_CALL_FULL);
    CHECK(call_invite(&b, call_id, two, 1) == 0);               /* anyone in the call may invite */
    CHECK(read_state(&c, &st, sp, si) == 0 && st.n_invited == 1 && si[0] == uc && st.call_id == call_id);
    CHECK(call_simple(&c, OCW_MSG_CALL_DECLINE, call_id) == 0);  /* carol declines */
    do { CHECK(read_state(&a, &st, sp, si) == 0); } while (st.n_invited != 0);
    CHECK(st.n_parts == 2);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_invitees WHERE call_id=%llu AND user_id=%llu "
             "AND invited_by=%llu AND declined_at_ms IS NOT NULL;",
             (unsigned long long)call_id, (unsigned long long)uc, (unsigned long long)ub);
    CHECK(main_db_int(q) == 1);
    /* A full call refuses a join: d, asked, fills it; then carol -- asked once,
     * so she may -- cannot get in. */
    CHECK(call_invite(&a, call_id, &ud, 1) == 0);
    CHECK(read_state(&d, &st, sp, si) == 0 && st.call_id == call_id);
    CHECK(join_call(&d, call_id, 0xD4, &jd, parts) == 0);
    CHECK(call_join(&c, call_id, 0xC3) == 0);
    CHECK(read_error(&c, &code) == 0 && code == OCW_ERR_CALL_FULL);
    CHECK(call_simple(&d, OCW_MSG_CALL_LEAVE, call_id) == 0);

    /* Anyone in it may rename it; everyone asked is told; the rename is on its
     * timeline. A blank one is refused. */
    CHECK(call_subject(&b, call_id, "") == 0);
    CHECK(read_error(&b, &code) == 0 && code == OCW_ERR_CALL_SUBJECT);
    CHECK(call_subject(&b, call_id, "standup, moved") == 0);
    do { CHECK(read_state(&c, &st, sp, si) == 0); } while (st.subject.len != 14);
    CHECK(memcmp(st.subject.ptr, "standup, moved", 14) == 0);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_events WHERE call_id=%llu AND kind='subject' AND user_id=%llu "
             "AND detail='standup, moved';", (unsigned long long)call_id, (unsigned long long)ub);
    CHECK(main_db_int(q) == 1);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM calls WHERE id=%llu AND subject='standup, moved';", (unsigned long long)call_id);
    CHECK(main_db_int(q) == 1);

    /* Only the starter ends it; a leave naming another call is nothing. */
    CHECK(call_simple(&b, OCW_MSG_CALL_END, call_id) == 0);
    CHECK(read_error(&b, &code) == 0 && code == OCW_ERR_NOT_CALL_STARTER);
    CHECK(call_simple(&b, OCW_MSG_CALL_LEAVE, call_id + 999) == 0);
    /* bob disconnects: his seat is held for the rejoin grace (a short one here,
     * set by the suite), then alice's roster drops to herself in a new epoch
     * (REQ-152). */
    client_close(&b);
    pass_ms(1000);   /* past the grace, and the sweep that takes his seat */
    uint32_t last_epoch = 0;
    for (int i = 0; i < 4; i++) {
        CHECK(read_type(&a, OCW_MSG_CALL_ROSTER, &hdr, &p) == 0);
        CHECK(ocw_decode_call_roster(&p, &ro, parts, 32) == OCW_OK);
        last_epoch = ro.epoch;
        if (ro.count == 1) break;
    }
    /* joins 1,2,3(d); leaves 4(d); bob's connection 5 (his seat held, away), his seat gone 6 */
    CHECK(ro.count == 1 && parts[0].user_id == ua && last_epoch == 6);

    /* alice ends it for everyone: carol, asked once, is told it is over, and
     * the record says how. */
    CHECK(call_simple(&a, OCW_MSG_CALL_END, call_id) == 0);
    do { CHECK(read_state(&c, &st, sp, si) == 0); } while (!st.ended && st.call_id == call_id);
    CHECK(st.ended && st.call_id == call_id);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM calls WHERE id=%llu AND end_reason='ended' AND ended_at_ms>=started_at_ms;",
             (unsigned long long)call_id);
    CHECK(main_db_int(q) == 1);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_participants WHERE call_id=%llu AND left_at_ms IS NULL;",
             (unsigned long long)call_id);
    CHECK(main_db_int(q) == 0);

    /* A start nobody takes: alice asks carol and leaves. The call ends as
     * left, and no missed-call line is written anywhere. */
    int lines = main_db_int("SELECT COUNT(*) FROM messages WHERE kind=1;");
    uint64_t missed = start_call(&a, 0, 0xA1, &uc, 1, &jd, parts);
    CHECK(missed != 0 && missed != call_id);
    CHECK(call_simple(&a, OCW_MSG_CALL_LEAVE, missed) == 0);
    do { CHECK(read_state(&c, &st, sp, si) == 0); } while (st.call_id != missed || !st.ended);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM calls WHERE id=%llu AND end_reason='left';", (unsigned long long)missed);
    CHECK(main_db_int(q) == 1);
    CHECK(main_db_int("SELECT COUNT(*) FROM messages WHERE kind=1;") == lines);

    /* One call per connection: alice in one call, then starting another --
     * the first ends (she was alone in it). */
    uint64_t first = start_call(&a, 0, 0xA1, NULL, 0, &jd, parts);
    CHECK(first != 0);
    CHECK(call_start(&a, 0, "second", 0xA1, NULL, 0) == 0);
    do { CHECK(read_state(&a, &st, sp, si) == 0); } while (st.call_id != first || !st.ended);
    CHECK(read_type(&a, OCW_MSG_CALL_JOINED, &hdr, &p) == 0);
    CHECK(ocw_decode_call_joined(&p, &jd, parts, 32) == OCW_OK && jd.call_id != first);
    uint64_t second = jd.call_id;

    /* Two calls at once, with different people: alice's, and carol's with d.
     * Neither hears of the other's. */
    do { CHECK(read_state(&a, &st, sp, si) == 0); } while (st.call_id != second);   /* hers, as it starts */
    uint64_t other = start_call(&c, 0, 0xC3, &ud, 1, &jd, parts);
    CHECK(other != 0 && other != second);
    CHECK(join_call(&d, other, 0xD4, &jd, parts) == 0 && jd.count == 2);
    CHECK(count_frames(&a, OCW_MSG_CALL_STATE, 0, 0, NULL, 1, 0) == 0);   /* fenced: nothing about carol's */
    /* ...and joining a second call leaves the first: d moves to alice's. */
    CHECK(call_invite(&a, second, &ud, 1) == 0);
    CHECK(read_state(&d, &st, sp, si) == 0);
    while (st.call_id != second) CHECK(read_state(&d, &st, sp, si) == 0);
    CHECK(join_call(&d, second, 0xD5, &jd, parts) == 0 && jd.count == 2);
    { int rc = -1; for (int i = 0; i < 4 && rc != 1; i++) rc = next_roster_count(&c); CHECK(rc == 1); }   /* carol alone in hers */
    CHECK(call_simple(&c, OCW_MSG_CALL_END, other) == 0);
    CHECK(call_simple(&a, OCW_MSG_CALL_END, second) == 0);

    client_close(&d);
    client_close(&c);
    client_close(&a);
}

/* Who is told a call's state (CALLS.md §1): every connection of its
 * participants and invitees, each once -- alice's second device included,
 * though she is both the starter and a participant -- and nobody else. A call
 * started from a conversation carol belongs to, without her: she is sent the
 * message it leaves there, and nothing of the call itself. */
static void test_call_state_audience(void) {
    client a1, a2, c;
    CHECK(seam_open(&a1) == 0); CHECK(do_handshake(&a1) == 0);
    CHECK(seam_open(&a2) == 0); CHECK(do_handshake(&a2) == 0);
    CHECK(seam_open(&c) == 0); CHECK(do_handshake(&c) == 0);
    uint64_t ua = 0, uc = 0;
    CHECK(do_auth(&a1, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&a2, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    ocw_header hdr; ocw_rbuf p;
    ocw_call_joined jd; ocw_call_part parts[32];
    uint64_t id = start_call(&a1, OCD_DEFAULT_CHANNEL, 0xA1, NULL, 0, &jd, parts);
    CHECK(id != 0);
    CHECK(call_simple(&a1, OCW_MSG_CALL_END, id) == 0);

    /* Each of alice's connections: the start, then the end, and no copy of
     * either -- a second copy of the start would come before the end. */
    client *mine[2] = { &a1, &a2 };
    for (int k = 0; k < 2; k++) {
        ocw_call_state st; uint64_t sp[32], si[32];
        do { CHECK(read_state(mine[k], &st, sp, si) == 0); } while (st.call_id != id);
        CHECK(!st.ended && st.n_parts == 1 && sp[0] == ua && st.from_channel == OCD_DEFAULT_CHANNEL);
        CHECK(read_state(mine[k], &st, sp, si) == 0);
        CHECK(st.call_id == id && st.ended);
    }
    /* carol: the call's message in #general, and nothing about the call. Her
     * END for it is refused, and nothing about the call comes before that
     * answer. */
    CHECK(call_simple(&c, OCW_MSG_CALL_END, id) == 0);
    int told = 0, answered = 0, message = 0;
    for (int i = 0; i < 64 && !answered; i++) {
        if (read_frame_raw(&c, &hdr, &p) != 0) break;
        if (hdr.msg_type == OCW_MSG_ERROR) answered = 1;
        if (hdr.msg_type == OCW_MSG_BROADCAST) {
            ocw_broadcast b;
            if (ocw_decode_broadcast(&p, &b) == OCW_OK && b.call_id == id) message = 1;
        }
        if (hdr.msg_type == OCW_MSG_CALL_STATE) {
            ocw_call_state st; uint64_t sp[32], si[32];
            if (ocw_decode_call_state(&p, &st, sp, 32, si, 32) == OCW_OK && st.call_id == id) told = 1;
        }
    }
    CHECK(answered && message && !told);
    client_close(&c);
    client_close(&a2);
    client_close(&a1);
}

static int call_share(client *c, uint64_t call_id, int on) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_share m = { call_id, (uint8_t)on };
    if (ocw_encode_call_share(&w, OCW_PROTOCOL_VERSION, &m) != OCW_OK) return -1;
    return send_frame(c, buf, w.len);
}

/* The next CALL_STATE for `call_id` whose sharer is `sharer`, passing over the
 * earlier ones; -1 if it never comes. */
static int wait_sharer(client *c, uint64_t call_id, uint64_t sharer, ocw_call_state *st) {
    uint64_t sp[32], si[32];
    for (int i = 0; i < 16; i++) {
        if (read_state(c, st, sp, si) != 0) return -1;
        if (st->call_id == call_id && st->sharer == sharer) return 0;
    }
    return -1;
}

static int call_share_sub(client *c, uint64_t call_id, uint64_t sharer) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_share_sub m = { call_id, sharer };
    if (ocw_encode_call_share_sub(&w, OCW_PROTOCOL_VERSION, &m) != OCW_OK) return -1;
    return send_frame(c, buf, w.len);
}

static int call_camera(client *c, uint64_t call_id, int on) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_camera m = { call_id, (uint8_t)on };
    if (ocw_encode_call_camera(&w, OCW_PROTOCOL_VERSION, &m) != OCW_OK) return -1;
    return send_frame(c, buf, w.len);
}

static int call_video_sub(client *c, uint64_t call_id, int all, const uint64_t *users, uint16_t n) {
    uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_video_sub m = { call_id, (uint8_t)all, n, users };
    if (ocw_encode_call_video_sub(&w, OCW_PROTOCOL_VERSION, &m) != OCW_OK) return -1;
    return send_frame(c, buf, w.len);
}

/* The next CALL_ROSTER: its epoch, and whether `user` is in it with the camera
 * flag (1), without (0), or not in it (-1). -2 if none comes. */
static int roster_camera(client *c, uint64_t user, uint32_t *epoch, int *away) {
    ocw_header hdr; ocw_rbuf p; ocw_call_part parts[32]; ocw_call_roster ro;
    if (read_type(c, OCW_MSG_CALL_ROSTER, &hdr, &p) != 0 || ocw_decode_call_roster(&p, &ro, parts, 32) != OCW_OK) return -2;
    if (epoch) *epoch = ro.epoch;
    for (uint16_t i = 0; i < ro.count; i++)
        if (parts[i].user_id == user) {
            if (away) *away = (parts[i].flags & OCW_CALL_PART_AWAY) != 0;
            return (parts[i].flags & OCW_CALL_PART_CAMERA) != 0;
        }
    return -1;
}

/* The relay's traffic: every datagram it takes in, with its bytes, and every
 * copy it sends out -- a keepalive's answer to its sender, a voice packet to
 * each of the others -- counted as it crosses the socket. */
static void test_relay_traffic(void) {
    uint16_t audio_port = g_audio_port;
    client a, b, c;
    CHECK(seam_open(&a) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(seam_open(&b) == 0); CHECK(do_handshake(&b) == 0);
    CHECK(seam_open(&c) == 0); CHECK(do_handshake(&c) == 0);
    uint64_t ua = 0, ub = 0, uc = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    ocw_call_part parts[32]; ocw_call_joined jd;
    uint8_t atok[OCD_AUDIO_TOKEN_RAND], btok[OCD_AUDIO_TOKEN_RAND], ctok[OCD_AUDIO_TOKEN_RAND];
    const uint64_t invited[2] = { ub, uc };
    const uint64_t ch = start_call(&a, 0, 0xA1, invited, 2, &jd, parts);
    CHECK(ch != 0 && jd.token.len == OCD_AUDIO_TOKEN_RAND);
    memcpy(atok, jd.token.ptr, OCD_AUDIO_TOKEN_RAND);
    CHECK(join_call(&b, ch, 0xB2, &jd, parts) == 0 && jd.token.len == OCD_AUDIO_TOKEN_RAND);
    memcpy(btok, jd.token.ptr, OCD_AUDIO_TOKEN_RAND);
    CHECK(join_call(&c, ch, 0xC3, &jd, parts) == 0 && jd.token.len == OCD_AUDIO_TOKEN_RAND);
    memcpy(ctok, jd.token.ptr, OCD_AUDIO_TOKEN_RAND);
    struct sockaddr_in relay; memset(&relay, 0, sizeof relay);
    relay.sin_family = AF_INET; relay.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    relay.sin_port = htons(audio_port);
    int sa = mk_udp_client(), sb = mk_udp_client(), sc = mk_udp_client();
    uint64_t sender; uint16_t seq; char body[64];
    ocd_relay_traffic t0, t1;
    ocd_netloop_seam_relay_traffic(g_d->t, &t0);
    /* Three keepalives in, each answered to its sender alone. */
    udp_send_audio(sb, &relay, btok, 0, NULL);
    CHECK(udp_recv_audio(sb, &sender, &seq, body, sizeof body) >= 0);
    udp_send_audio(sc, &relay, ctok, 0, NULL);
    CHECK(udp_recv_audio(sc, &sender, &seq, body, sizeof body) >= 0);
    udp_send_audio(sa, &relay, atok, 0, NULL);
    CHECK(udp_recv_audio(sa, &sender, &seq, body, sizeof body) >= 0);
    ocd_netloop_seam_relay_traffic(g_d->t, &t1);
    CHECK(t1.in_datagrams - t0.in_datagrams == 3 && t1.in_bytes - t0.in_bytes == 3 * (OCD_AUDIO_TOKEN_RAND + 3));
    CHECK(t1.out_datagrams - t0.out_datagrams == 3 && t1.out_bytes - t0.out_bytes == 3 * OCD_AUDIO_S2C_HDR);
    /* A voice packet: in once, out to bob and to carol; a token nobody holds:
     * in, and nowhere. */
    udp_send_audio(sa, &relay, atok, 2, "voice");
    CHECK(udp_recv_audio(sb, &sender, &seq, body, sizeof body) == 5);
    CHECK(udp_recv_audio(sc, &sender, &seq, body, sizeof body) == 5);
    uint8_t stranger[OCD_AUDIO_TOKEN_RAND];
    memset(stranger, 0x5A, sizeof stranger);
    udp_send_audio(sa, &relay, stranger, 3, "lost");
    if (g_d && g_d->t) ocd_netloop_seam_relay(g_d->t);
    ocd_relay_traffic t2;
    ocd_netloop_seam_relay_traffic(g_d->t, &t2);
    CHECK(t2.in_datagrams - t1.in_datagrams == 2 && t2.in_bytes - t1.in_bytes == (OCD_AUDIO_TOKEN_RAND + 3 + 5) + (OCD_AUDIO_TOKEN_RAND + 3 + 4));
    CHECK(t2.out_datagrams - t1.out_datagrams == 2 && t2.out_bytes - t1.out_bytes == 2 * (OCD_AUDIO_S2C_HDR + 5));
    close(sa); close(sb); close(sc);
    client_close(&a);
    client_close(&b);
    client_close(&c);
}

/* Cameras' signalling and relaying (REQ-160): someone outside the call refused
 * both frames; a camera's packets relayed only while it is on; CALL_CAMERA
 * marking the roster for everyone in the same epoch; a subscription to nobody,
 * then to the sender, honoured by the relay while audio still flows; and a
 * rejoin and a disconnect turning the camera off. */
static void test_call_camera(void) {
    uint16_t audio_port = g_audio_port;
    client a, b, c;
    CHECK(seam_open(&a) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(seam_open(&b) == 0); CHECK(do_handshake(&b) == 0);
    CHECK(seam_open(&c) == 0); CHECK(do_handshake(&c) == 0);
    uint64_t ua = 0, ub = 0, uc = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    ocw_call_part parts[32]; ocw_call_joined jd;
    uint16_t code = 0;
    uint8_t atok[OCD_AUDIO_TOKEN_RAND], btok[OCD_AUDIO_TOKEN_RAND];

    const uint64_t ch = start_call(&a, 0, 0xA1, &ub, 1, &jd, parts);   /* the call, by its id */
    CHECK(ch != 0 && jd.token.len == OCD_AUDIO_TOKEN_RAND);
    memcpy(atok, jd.token.ptr, OCD_AUDIO_TOKEN_RAND);
    CHECK(join_call(&b, ch, 0xB2, &jd, parts) == 0 && jd.token.len == OCD_AUDIO_TOKEN_RAND);
    memcpy(btok, jd.token.ptr, OCD_AUDIO_TOKEN_RAND);
    uint32_t epoch = jd.epoch, e2 = 0;
    for (uint16_t i = 0; i < jd.count; i++) CHECK(!(parts[i].flags & OCW_CALL_PART_CAMERA));
    CHECK(roster_camera(&a, ub, NULL, NULL) == 0);           /* alice hears bob joined */

    /* carol is not in the call: neither frame is hers to send. */
    CHECK(call_camera(&c, ch, 1) == 0);
    CHECK(read_error(&c, &code) == 0 && code == OCW_ERR_NOT_IN_CALL);
    CHECK(call_video_sub(&c, ch, 1, NULL, 0) == 0);
    CHECK(read_error(&c, &code) == 0 && code == OCW_ERR_NOT_IN_CALL);

    struct sockaddr_in relay; memset(&relay, 0, sizeof relay);
    relay.sin_family = AF_INET; relay.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    relay.sin_port = htons(audio_port);
    int sa = mk_udp_client(), sb = mk_udp_client();
    uint64_t sender; uint16_t seq; char body[64];
    udp_send_audio(sb, &relay, btok, 0, NULL);
    CHECK(udp_recv_audio(sb, &sender, &seq, body, sizeof body) >= 0);
    udp_send_audio(sa, &relay, atok, 0, NULL);
    CHECK(udp_recv_audio(sa, &sender, &seq, body, sizeof body) >= 0);

    /* Off: alice's camera packet goes nowhere; what bob has first is her voice. */
    udp_send_stream(sa, &relay, atok, OCD_AUDIO_TOKEN_RAND, 1, OCW_CALL_STREAM_CAMERA, "face0");
    udp_send_audio(sa, &relay, atok, 2, "voice");
    CHECK(udp_recv_audio(sb, &sender, &seq, body, sizeof body) == 5 && seq == 2 && g_udp_stream == OCW_CALL_STREAM_AUDIO);

    /* On: both are told, in the same epoch, and bob has her camera. */
    CHECK(call_camera(&a, ch, 1) == 0);
    CHECK(roster_camera(&b, ua, &e2, NULL) == 1 && e2 == epoch);
    CHECK(roster_camera(&a, ua, &e2, NULL) == 1 && e2 == epoch);
    udp_send_stream(sa, &relay, atok, OCD_AUDIO_TOKEN_RAND, 3, OCW_CALL_STREAM_CAMERA, "face1");
    CHECK(udp_recv_audio(sb, &sender, &seq, body, sizeof body) == 5 && sender == ua && seq == 3 &&
          g_udp_stream == OCW_CALL_STREAM_CAMERA && memcmp(body, "face1", 5) == 0);

    /* bob takes nobody's camera. His own camera going on after it is the sign
     * the daemon has his subscription: it handles his frames in order. Then
     * alice's camera does not reach him, and her voice does. */
    CHECK(call_video_sub(&b, ch, 0, NULL, 0) == 0);
    CHECK(call_camera(&b, ch, 1) == 0);
    CHECK(roster_camera(&b, ub, NULL, NULL) == 1);
    CHECK(roster_camera(&a, ub, NULL, NULL) == 1);
    udp_send_stream(sa, &relay, atok, OCD_AUDIO_TOKEN_RAND, 4, OCW_CALL_STREAM_CAMERA, "face2");
    udp_send_audio(sa, &relay, atok, 5, "words");
    CHECK(udp_recv_audio(sb, &sender, &seq, body, sizeof body) == 5 && seq == 5 && g_udp_stream == OCW_CALL_STREAM_AUDIO);
    /* ...and alice, who takes every camera, has bob's. */
    udp_send_stream(sb, &relay, btok, OCD_AUDIO_TOKEN_RAND, 6, OCW_CALL_STREAM_CAMERA, "bobface");
    CHECK(udp_recv_audio(sa, &sender, &seq, body, sizeof body) == 7 && sender == ub && g_udp_stream == OCW_CALL_STREAM_CAMERA);

    /* bob takes alice's again, by name. */
    CHECK(call_video_sub(&b, ch, 0, &ua, 1) == 0);
    CHECK(call_camera(&b, ch, 0) == 0);
    CHECK(roster_camera(&b, ub, NULL, NULL) == 0);
    CHECK(roster_camera(&a, ub, NULL, NULL) == 0);
    udp_send_stream(sa, &relay, atok, OCD_AUDIO_TOKEN_RAND, 7, OCW_CALL_STREAM_CAMERA, "face3");
    CHECK(udp_recv_audio(sb, &sender, &seq, body, sizeof body) == 5 && seq == 7 && g_udp_stream == OCW_CALL_STREAM_CAMERA);

    /* alice rejoins: a new epoch, and her camera off. */
    CHECK(join_call(&a, ch, 0xA1, &jd, parts) == 0 && jd.epoch > epoch);
    for (uint16_t i = 0; i < jd.count; i++) CHECK(!(parts[i].flags & OCW_CALL_PART_CAMERA));
    CHECK(roster_camera(&b, ua, &e2, NULL) == 0 && e2 == jd.epoch);

    /* bob turns his on and drops his connection: his seat is held, and his
     * camera is off. */
    CHECK(call_camera(&b, ch, 1) == 0);
    CHECK(roster_camera(&a, ub, NULL, NULL) == 1);
    client_close(&b);
    int away = 0;
    CHECK(roster_camera(&a, ub, NULL, &away) == 0 && away);

    /* Each camera on and off is on the call's timeline, with whose it was. */
    char q[256];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_events WHERE call_id=%llu AND kind='camera_on' AND user_id=%llu;",
             (unsigned long long)ch, (unsigned long long)ua);
    CHECK(main_db_int(q) == 1);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_events WHERE call_id=%llu AND kind='camera_off' AND user_id=%llu;",
             (unsigned long long)ch, (unsigned long long)ub);
    CHECK(main_db_int(q) == 2);   /* turned off, and gone with his connection */
    CHECK(call_simple(&a, OCW_MSG_CALL_END, ch) == 0);
    close(sa); close(sb);
    client_close(&c);
    client_close(&a);
}

/* Screen sharing's signalling (REQ-161): each participant's codecs on the
 * roster; several sharers at once on CALL_STATE, in the order they began,
 * `sharer` the last; a stop taking out only its own; a stop from someone not
 * sharing changing nothing; a sharer who leaves or disconnects no longer
 * sharing; and someone outside the call refused. */
static void test_call_share(void) {
    client a, b, c;
    CHECK(seam_open(&a) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(seam_open(&b) == 0); CHECK(do_handshake(&b) == 0);
    CHECK(seam_open(&c) == 0); CHECK(do_handshake(&c) == 0);
    uint64_t ua = 0, ub = 0, uc = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    ocw_call_part parts[32]; ocw_call_joined jd; ocw_call_state st;
    uint16_t code = 0;

    /* alice asks bob and carol; carol stays out of it, though she is told. */
    uint64_t both[2] = { ub, uc };
    const uint64_t ch = start_call(&a, 0, 0xA1, both, 2, &jd, parts);
    uint64_t call_id = ch;
    CHECK(ch != 0);
    CHECK(join_call(&b, ch, 0xB2, &jd, parts) == 0 && jd.count == 2);
    CHECK(parts[0].codecs == OCW_CALL_CODEC_VP9 && parts[1].codecs == OCW_CALL_CODEC_VP9);

    /* carol is not in the call: she cannot share into it, nor choose a share. */
    CHECK(call_share(&c, ch, 1) == 0);
    CHECK(read_error(&c, &code) == 0 && code == OCW_ERR_NOT_IN_CALL);
    CHECK(call_share_sub(&c, ch, ua) == 0);
    CHECK(read_error(&c, &code) == 0 && code == OCW_ERR_NOT_IN_CALL);

    /* alice shares; everyone told, carol too (she is asked). */
    CHECK(call_share(&a, ch, 1) == 0);
    CHECK(wait_sharer(&b, call_id, ua, &st) == 0 && !st.ended && st.n_sharers == 1 && st.sharers[0] == ua);
    CHECK(wait_sharer(&c, call_id, ua, &st) == 0);
    /* bob shares too: both are sharing, bob the last to begin. */
    CHECK(call_share(&b, ch, 1) == 0);
    CHECK(wait_sharer(&a, call_id, ub, &st) == 0 && st.n_sharers == 2 && st.sharers[0] == ua && st.sharers[1] == ub);
    /* Sharing again changes nothing; carol's stop (she shares nothing) neither.
     * alice's stop leaves bob's. */
    CHECK(call_share(&a, ch, 1) == 0);
    CHECK(call_share(&a, ch, 0) == 0);
    { uint64_t sp[32], si[32];
      CHECK(read_state(&c, &st, sp, si) == 0 && st.n_sharers == 2);   /* bob's start */
      CHECK(read_state(&c, &st, sp, si) == 0 && st.n_sharers == 1 && st.sharers[0] == ub && st.sharer == ub); }
    CHECK(call_share(&b, ch, 0) == 0);
    CHECK(wait_sharer(&a, call_id, 0, &st) == 0 && st.n_sharers == 0);

    /* A sharer who leaves stops sharing; another's share goes on. */
    CHECK(call_share(&a, ch, 1) == 0);
    CHECK(call_share(&b, ch, 1) == 0);
    CHECK(wait_sharer(&a, call_id, ub, &st) == 0 && st.n_sharers == 2);
    CHECK(call_simple(&b, OCW_MSG_CALL_LEAVE, ch) == 0);
    CHECK(wait_sharer(&a, call_id, ua, &st) == 0 && st.n_parts == 1 && st.n_sharers == 1);
    CHECK(call_share(&a, ch, 0) == 0);
    CHECK(wait_sharer(&a, call_id, 0, &st) == 0);
    /* ...and so does one who disconnects. */
    CHECK(join_call(&b, ch, 0xB2, &jd, parts) == 0);
    CHECK(call_share(&b, ch, 1) == 0);
    CHECK(wait_sharer(&a, call_id, ub, &st) == 0);
    client_close(&b);
    /* At once, though bob's seat is held for his rejoin; the seat goes at the
     * grace. */
    CHECK(wait_sharer(&a, call_id, 0, &st) == 0 && st.n_parts == 2);
    pass_ms(1000);   /* the grace passes */
    { uint64_t sp[32], si[32];
      for (int i = 0; i < 8 && st.n_parts != 1; i++) CHECK(read_state(&a, &st, sp, si) == 0);
      CHECK(st.call_id == call_id && st.n_parts == 1); }

    /* Each share started and stopped is on the timeline. */
    char q[256];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_events WHERE call_id=%llu AND kind='share_on' AND user_id=%llu;",
             (unsigned long long)ch, (unsigned long long)ub);
    CHECK(main_db_int(q) == 3);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_events WHERE call_id=%llu AND kind='share_off';",
             (unsigned long long)ch);
    CHECK(main_db_int(q) == 5);   /* alice's and bob's stops, bob left, alice's stop, bob disconnected */
    CHECK(call_simple(&a, OCW_MSG_CALL_END, ch) == 0);
    client_close(&c);
    client_close(&a);
}

/* At most four share at once (REQ-161): a fifth is refused with
 * SHARE_LIMIT and nothing changes; once one stops, the fifth may. */
static void test_call_share_cap(void) {
    /* Five in the call: this daemon's own limit, the run's put back after. */
    const char *was = getenv("OPENCHIME_DEV_CALL_MAX");
    char saved[16];
    snprintf(saved, sizeof saved, "%s", was ? was : "");
    setenv("OPENCHIME_DEV_CALL_MAX", "5", 1);
    daemon_t own;
    CHECK(own_begin(&own, "itest_sharecap.db") == 0);
    if (!own.dbw) { if (saved[0]) setenv("OPENCHIME_DEV_CALL_MAX", saved, 1); else unsetenv("OPENCHIME_DEV_CALL_MAX"); return; }
    static const char *const NAMES[5] = { "s1", "s2", "s3", "s4", "s5" };
    uint64_t uid[5];
    client cl[5];
    for (int i = 0; i < 5; i++) {
        uid[i] = ocd_dbwriter_register_local(own.dbw, NAMES[i], "pw-share", i ? OCW_ROLE_MEMBER : OCW_ROLE_OWNER, PW_KIB);
        CHECK(uid[i] != 0);
    }
    for (int i = 0; i < 5; i++) {
        uint64_t got = 0;
        CHECK(seam_open(&cl[i]) == 0 && do_handshake(&cl[i]) == 0 && do_auth(&cl[i], NAMES[i], "pw-share", &got) == 0);
    }
    ocw_call_part parts[32]; ocw_call_joined jd; ocw_call_state st;
    const uint64_t ch = start_call(&cl[0], 0, 0x11, uid + 1, 4, &jd, parts);
    CHECK(ch != 0);
    for (int i = 1; i < 5; i++) CHECK(join_call(&cl[i], ch, (uint8_t)(0x11 + i), &jd, parts) == 0);
    for (int i = 0; i < 4; i++) {
        CHECK(call_share(&cl[i], ch, 1) == 0);
        CHECK(wait_sharer(&cl[4], ch, uid[i], &st) == 0 && st.n_sharers == i + 1);
    }
    uint16_t code = 0;
    CHECK(call_share(&cl[4], ch, 1) == 0);
    CHECK(read_error(&cl[4], &code) == 0 && code == OCW_ERR_SHARE_LIMIT);
    CHECK(call_share(&cl[0], ch, 0) == 0);
    CHECK(wait_sharer(&cl[4], ch, uid[3], &st) == 0 && st.n_sharers == 3);
    CHECK(call_share(&cl[4], ch, 1) == 0);
    CHECK(wait_sharer(&cl[0], ch, uid[4], &st) == 0 && st.n_sharers == 4 && st.sharers[3] == uid[4]);
    CHECK(call_simple(&cl[0], OCW_MSG_CALL_END, ch) == 0);
    for (int i = 0; i < 5; i++) client_close(&cl[i]);
    if (saved[0]) setenv("OPENCHIME_DEV_CALL_MAX", saved, 1); else unsetenv("OPENCHIME_DEV_CALL_MAX");
    own_end(&own);
    db_unlink("itest_sharecap.db");
}

/* Several shares relayed (REQ-161): a viewer that chose nobody has every
 * share; one that chose a sharer has that share alone, the others' voices
 * still reaching it; and choosing every one again brings them all back. */
static void test_call_share_relay(void) {
    uint16_t audio_port = g_audio_port;
    client a, b, c;
    CHECK(seam_open(&a) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(seam_open(&b) == 0); CHECK(do_handshake(&b) == 0);
    CHECK(seam_open(&c) == 0); CHECK(do_handshake(&c) == 0);
    uint64_t ua = 0, ub = 0, uc = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    ocw_call_part parts[32]; ocw_call_joined jd; ocw_call_state st;
    uint8_t atok[OCD_AUDIO_TOKEN_RAND], btok[OCD_AUDIO_TOKEN_RAND], ctok[OCD_AUDIO_TOKEN_RAND];
    uint64_t both[2] = { ub, uc };
    const uint64_t ch = start_call(&a, 0, 0xA1, both, 2, &jd, parts);
    CHECK(ch != 0 && jd.token.len == OCD_AUDIO_TOKEN_RAND);
    memcpy(atok, jd.token.ptr, OCD_AUDIO_TOKEN_RAND);
    CHECK(join_call(&b, ch, 0xB2, &jd, parts) == 0);
    memcpy(btok, jd.token.ptr, OCD_AUDIO_TOKEN_RAND);
    CHECK(join_call(&c, ch, 0xC3, &jd, parts) == 0);
    memcpy(ctok, jd.token.ptr, OCD_AUDIO_TOKEN_RAND);
    CHECK(call_share(&a, ch, 1) == 0 && call_share(&b, ch, 1) == 0);
    CHECK(wait_sharer(&c, ch, ub, &st) == 0 && st.n_sharers == 2);

    struct sockaddr_in relay; memset(&relay, 0, sizeof relay);
    relay.sin_family = AF_INET; relay.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    relay.sin_port = htons(audio_port);
    int sa = mk_udp_client(), sb = mk_udp_client(), sc = mk_udp_client();
    uint64_t sender; uint16_t seq; char body[64];
    udp_send_audio(sa, &relay, atok, 0, NULL);
    CHECK(udp_recv_audio(sa, &sender, &seq, body, sizeof body) >= 0);
    udp_send_audio(sb, &relay, btok, 0, NULL);
    CHECK(udp_recv_audio(sb, &sender, &seq, body, sizeof body) >= 0);
    udp_send_audio(sc, &relay, ctok, 0, NULL);
    CHECK(udp_recv_audio(sc, &sender, &seq, body, sizeof body) >= 0);

    /* carol chose nobody: both shares reach her. */
    udp_send_stream(sa, &relay, atok, OCD_AUDIO_TOKEN_RAND, 1, OCW_CALL_STREAM_SHARE, "scrA1");
    CHECK(udp_recv_audio(sc, &sender, &seq, body, sizeof body) == 5 && sender == ua && g_udp_stream == OCW_CALL_STREAM_SHARE);
    udp_send_stream(sb, &relay, btok, OCD_AUDIO_TOKEN_RAND, 2, OCW_CALL_STREAM_SHARE, "scrB1");
    CHECK(udp_recv_audio(sc, &sender, &seq, body, sizeof body) == 5 && sender == ub && g_udp_stream == OCW_CALL_STREAM_SHARE);
    /* carol chooses alice's. Her own camera going on is the sign the daemon has
     * her choice: it handles her frames in order. Then bob's share does not
     * reach her, and his voice does; alice's share does. */
    CHECK(call_share_sub(&c, ch, ua) == 0);
    CHECK(call_camera(&c, ch, 1) == 0);
    CHECK(roster_camera(&c, uc, NULL, NULL) == 1);
    udp_send_stream(sb, &relay, btok, OCD_AUDIO_TOKEN_RAND, 3, OCW_CALL_STREAM_SHARE, "scrB2");
    udp_send_audio(sb, &relay, btok, 4, "words");
    CHECK(udp_recv_audio(sc, &sender, &seq, body, sizeof body) == 5 && sender == ub && seq == 4 && g_udp_stream == OCW_CALL_STREAM_AUDIO);
    udp_send_stream(sa, &relay, atok, OCD_AUDIO_TOKEN_RAND, 5, OCW_CALL_STREAM_SHARE, "scrA2");
    CHECK(udp_recv_audio(sc, &sender, &seq, body, sizeof body) == 5 && sender == ua && seq == 5 && g_udp_stream == OCW_CALL_STREAM_SHARE);
    /* alice, who chose nobody, still has bob's. */
    udp_send_stream(sb, &relay, btok, OCD_AUDIO_TOKEN_RAND, 6, OCW_CALL_STREAM_SHARE, "scrB3");
    CHECK(udp_recv_audio(sa, &sender, &seq, body, sizeof body) >= 0 && sender == ub);
    /* Every one again: bob's reaches carol. */
    CHECK(call_share_sub(&c, ch, 0) == 0);
    CHECK(call_camera(&c, ch, 0) == 0);
    CHECK(roster_camera(&c, uc, NULL, NULL) == 0);
    udp_send_stream(sb, &relay, btok, OCD_AUDIO_TOKEN_RAND, 7, OCW_CALL_STREAM_SHARE, "scrB4");
    CHECK(udp_recv_audio(sc, &sender, &seq, body, sizeof body) == 5 && sender == ub && seq == 7);
    CHECK(call_simple(&a, OCW_MSG_CALL_END, ch) == 0);
    close(sa); close(sb); close(sc);
    client_close(&c); client_close(&b); client_close(&a);
}

/* A call's transcript (REQ-306, CALLS.md §8.5). */
static int call_transcribe(client *c, uint64_t call_id, uint8_t action) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_transcribe m = { call_id, action };
    if (ocw_encode_call_transcribe(&w, OCW_PROTOCOL_VERSION, &m) != OCW_OK) return -1;
    return send_frame(c, buf, w.len);
}

/* The next CALL_TRANSCRIPTION `c` is sent: on, by, and who consents (sorted
 * into `who`, at most 8). -1 if none comes. */
static int read_transcription(client *c, ocw_call_transcription *t, uint64_t *who) {
    ocw_header hdr; ocw_rbuf p;
    if (read_type(c, OCW_MSG_CALL_TRANSCRIPTION, &hdr, &p) != 0) return -1;
    if (ocw_decode_call_transcription(&p, t, who, 8) != OCW_OK) return -1;
    for (int i = 0; i < t->count; i++)
        for (int k = i + 1; k < t->count; k++) if (who[k] < who[i]) { uint64_t x = who[i]; who[i] = who[k]; who[k] = x; }
    return 0;
}

/* The next CALL_CAPTION `c` is sent: who, when and the words. -1 if none comes. */
static int read_caption(client *c, uint64_t call_id, uint64_t *speaker, uint32_t *at, char *text, size_t cap) {
    ocw_header hdr; ocw_rbuf p; ocw_call_caption cc;
    if (read_type(c, OCW_MSG_CALL_CAPTION, &hdr, &p) != 0 || ocw_decode_call_caption(&p, &cc) != OCW_OK || cc.call_id != call_id) return -1;
    *speaker = cc.speaker; *at = cc.at_ms;
    snprintf(text, cap, "%.*s", (int)cc.text.len, (const char *)cc.text.ptr);
    return 0;
}

/* Anyone in a call starts its transcript and consents by it; the others are
 * asked and each allows or refuses; only consenting speech is taken, as lines
 * of the call's transcript; the stop tells it, every line with who said it and
 * when, in the call's chat, stored and found by search. */
static void test_call_transcript(void) {
    client a, b, c;
    CHECK(seam_open(&a) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(seam_open(&b) == 0); CHECK(do_handshake(&b) == 0);
    CHECK(seam_open(&c) == 0); CHECK(do_handshake(&c) == 0);
    uint64_t ua = 0, ub = 0, uc = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    ocw_call_part parts[32]; ocw_call_joined jd;
    ocw_call_transcription t;
    uint64_t who[8];
    uint16_t code = 0;
    char text[128];
    uint64_t one[1] = { ub };
    const uint64_t ch = start_call(&a, 0, 0xA1, one, 1, &jd, parts);
    CHECK(ch != 0);
    CHECK(join_call(&b, ch, 0xB2, &jd, parts) == 0);

    /* carol is not in the call; nobody's speech is taken before a start. */
    CHECK(call_transcribe(&c, ch, OCW_TRANSCRIBE_START) == 0);
    CHECK(read_error(&c, &code) == 0 && code == OCW_ERR_NOT_IN_CALL);
    stt_send(&b, 501, OCW_STT_MODE_CALL, ch, 0, 0x51, 16000, 1, 1);
    CHECK(stt_await(&b, 501, NULL, 0, NULL, &code, NULL, 0) == 0 && code == OCW_ERR_FORBIDDEN);

    /* alice starts it: both are told, she alone consents. bob's speech is
     * still not taken. */
    CHECK(call_transcribe(&a, ch, OCW_TRANSCRIBE_START) == 0);
    CHECK(read_transcription(&a, &t, who) == 0 && t.call_id == ch && t.on == 1 && t.by == ua && t.count == 1 && who[0] == ua);
    CHECK(read_transcription(&b, &t, who) == 0 && t.on == 1 && t.count == 1);
    stt_send(&b, 502, OCW_STT_MODE_CALL, ch, 0, 0x52, 16000, 1, 2);
    CHECK(stt_await(&b, 502, NULL, 0, NULL, &code, NULL, 0) == 0 && code == OCW_ERR_FORBIDDEN);

    /* bob allows: both consent, and each one's words come back to them. */
    CHECK(call_transcribe(&b, ch, OCW_TRANSCRIBE_ALLOW) == 0);
    CHECK(read_transcription(&a, &t, who) == 0 && t.count == 2 && who[0] == (ua < ub ? ua : ub));
    pass_ms(2000);
    stt_send(&a, 503, OCW_STT_MODE_CALL, ch, 0, 0x53, 16000, 1, 7);
    uint64_t mid = 1;
    CHECK(stt_await(&a, 503, text, sizeof text, &mid, NULL, NULL, 0) == 1 && !strcmp(text, "segment 7 at bob") && mid == 0);
    /* Each line goes live to both, the speaker among them, as it is heard. */
    uint64_t sp = 0;
    uint32_t at = 0;
    for (int k = 0; k < 2; k++) CHECK(read_caption(k ? &b : &a, ch, &sp, &at, text, sizeof text) == 0 && sp == ua && !strcmp(text, "segment 7 at bob") && at >= 1000 && at <= 2000);
    pass_ms(3000);
    stt_send(&b, 504, OCW_STT_MODE_CALL, ch, 0, 0x54, 16000, 1, 8);
    CHECK(stt_await(&b, 504, text, sizeof text, NULL, NULL, NULL, 0) == 1 && !strcmp(text, "segment 8 at bob"));
    for (int k = 0; k < 2; k++) CHECK(read_caption(k ? &b : &a, ch, &sp, &at, text, sizeof text) == 0 && sp == ub && !strcmp(text, "segment 8 at bob") && at >= 4000 && at <= 5000);

    /* bob refuses again: his speech is not taken from then on. */
    CHECK(call_transcribe(&b, ch, OCW_TRANSCRIBE_REFUSE) == 0);
    CHECK(read_transcription(&a, &t, who) == 0 && t.count == 1 && who[0] == ua);
    stt_send(&b, 505, OCW_STT_MODE_CALL, ch, 0, 0x55, 16000, 1, 9);
    CHECK(stt_await(&b, 505, NULL, 0, NULL, &code, NULL, 0) == 0 && code == OCW_ERR_FORBIDDEN);

    /* bob stops it: off for both, and told in the call's chat. */
    CHECK(call_transcribe(&b, ch, OCW_TRANSCRIBE_STOP) == 0);
    CHECK(read_transcription(&a, &t, who) == 0 && t.on == 0 && t.count == 0);
    char bodies[2048] = "";
    read_broadcasts(&b, 1, bodies, sizeof bodies);
    CHECK(strstr(bodies, "**Notes and transcript of ") != NULL);
    CHECK(strstr(bodies, "0:01 alice: segment 7 at bob\n0:04 bob: segment 8 at bob\n") != NULL);
    CHECK(strstr(bodies, "segment 9") == NULL && strstr(bodies, "**Notes**") == NULL);   /* no summaries here */
    char q[256];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_transcript_lines l JOIN call_transcripts t ON t.id=l.transcript_id "
                          "WHERE t.call_id=%llu;", (unsigned long long)ch);
    CHECK(main_db_int(q) == 2);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_transcript_lines WHERE speaker=%llu AND text='segment 8 at bob';",
             (unsigned long long)ub);
    CHECK(main_db_int(q) == 1);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages m JOIN channels c ON c.id=m.channel_id WHERE c.call_id=%llu "
                          "AND m.author_id=%llu;", (unsigned long long)ch, (unsigned long long)ua);
    CHECK(main_db_int(q) == 1);                                    /* told as alice, who started it */

    /* A second run tells only what was said in it; the store keeps all. */
    CHECK(call_transcribe(&b, ch, OCW_TRANSCRIBE_START) == 0);
    CHECK(read_transcription(&b, &t, who) == 0 && t.on == 1 && t.by == ub);
    stt_send(&b, 506, OCW_STT_MODE_CALL, ch, 0, 0x56, 16000, 1, 10);
    CHECK(stt_await(&b, 506, NULL, 0, NULL, NULL, NULL, 0) == 1);
    CHECK(call_simple(&a, OCW_MSG_CALL_END, ch) == 0);             /* the end tells it */
    bodies[0] = '\0';
    read_broadcasts(&b, 1, bodies, sizeof bodies);
    CHECK(strstr(bodies, "bob: segment 10 at bob") != NULL && strstr(bodies, "segment 7") == NULL);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_transcript_lines l JOIN call_transcripts t ON t.id=l.transcript_id "
                          "WHERE t.call_id=%llu;", (unsigned long long)ch);
    CHECK(main_db_int(q) == 3);
    client_close(&c);
    client_close(&b);
    client_close(&a);
}

/* The roster `c` is sent next, its count; -1 if none comes in the read timeout. */
static int next_roster(client *c, ocw_call_roster *ro, ocw_call_part *parts) {
    ocw_header hdr; ocw_rbuf p;
    if (read_type(c, OCW_MSG_CALL_ROSTER, &hdr, &p) != 0) return -1;
    return ocw_decode_call_roster(&p, ro, parts, 32) == OCW_OK ? ro->count : -1;
}

/* Join call `call_id` as `user`, on a fresh connection; the CALL_JOINED is
 * decoded into `jd`. */
static int rejoin_as(client *c, const char *user, const char *pw,
                     uint64_t call_id, uint8_t key, ocw_call_joined *jd, ocw_call_part *parts) {
    uint64_t uid = 0;
    if (seam_open(c) != 0 || do_handshake(c) != 0 || do_auth(c, user, pw, &uid) != 0) return -1;
    return join_call(c, call_id, key, jd, parts);
}

/* A lost connection's seat is held for its rejoin (REQ-152, PROTOCOL.md §5.17):
 * the rest see no change until the grace runs out; a rejoin from a new
 * connection inside it takes the seat back in the same call, a new epoch; past
 * it the seat goes as a leave would; and a call whose members all lose their
 * connection together survives if they come back, and ends at the grace if
 * they do not. */
static void test_call_rejoin_grace(void) {
    client a, b, o;
    ocw_header hdr; ocw_rbuf p; ocw_call_part parts[32]; ocw_call_roster ro; ocw_call_joined jd;
    uint64_t sp[32], si[32]; ocw_call_state st;
    /* The clock held, so the grace runs out when the test says so: a long one
     * is never reached, a short one is passed by advancing the clock. */
    const int long_grace = 5000, short_grace = 300;
    ocd_netloop_set_call_grace_ms(long_grace);
    uint64_t ub = 0;
    {
        client t; uint64_t ut = 0;
        CHECK(seam_open(&t) == 0 && do_handshake(&t) == 0 && do_auth(&t, "bob", "pw-bob", &ub) == 0);
        client_close(&t);
        (void)ut;
    }
    uint64_t ua = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    uint64_t call_id = start_call(&a, 0, 0xA1, &ub, 1, &jd, parts);
    CHECK(call_id != 0);
    CHECK(rejoin_as(&b, "bob", "pw-bob", call_id, 0xB1, &jd, parts) == 0);
    CHECK(jd.call_id == call_id && jd.count == 2);
    uint32_t epoch = jd.epoch;
    CHECK(next_roster(&a, &ro, parts) == 2);

    /* bob's connection goes: his seat is held -- still in alice's roster, marked
     * away, in a new epoch -- and nothing more until the grace. */
    client_close(&b);
    CHECK(next_roster(&a, &ro, parts) == 2 && ro.epoch == epoch + 1);
    { int away_b = 0, away_a = 0;
      for (int i = 0; i < ro.count; i++) {
          if (parts[i].device_key[0] == 0xB1) away_b = (parts[i].flags & OCW_CALL_PART_AWAY) != 0;
          if (parts[i].device_key[0] == 0xA1) away_a = (parts[i].flags & OCW_CALL_PART_AWAY) != 0;
      }
      CHECK(away_b && !away_a); }
    CHECK(count_frames(&a, OCW_MSG_CALL_ROSTER, 0, 0, NULL, 1, 0) == 0);   /* fenced: nothing more */

    /* bob is back on a new connection: what he is told at sign-in still has him
     * in the call, and his join takes the seat -- the same call, a new epoch,
     * his new key on alice's roster, and nobody away. */
    CHECK(rejoin_as(&b, "bob", "pw-bob", call_id, 0xB2, &jd, parts) == 0);
    CHECK(jd.call_id == call_id && jd.count == 2 && jd.epoch == epoch + 2);
    /* Back within the held seat: the same stay, not a second one. */
    char q[256];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_participants WHERE call_id=%llu AND user_id=%llu;",
             (unsigned long long)call_id, (unsigned long long)ub);
    CHECK(main_db_int(q) == 1);
    CHECK(next_roster(&a, &ro, parts) == 2 && ro.epoch == epoch + 2);
    { int fresh = 0, away = 0;
      for (int i = 0; i < ro.count; i++) {
          if (parts[i].device_key[0] == 0xB2) fresh = 1;
          if (parts[i].flags & OCW_CALL_PART_AWAY) away = 1;
      }
      CHECK(fresh && !away); }

    /* bob goes again and does not come back: away, then at the grace his seat goes. */
    ocd_netloop_set_call_grace_ms(short_grace);
    client_close(&b);
    CHECK(next_roster(&a, &ro, parts) == 2);
    pass_ms(short_grace + 500);   /* past the grace, and the loop's sweep runs */
    CHECK(next_roster(&a, &ro, parts) == 1 && parts[0].device_key[0] == 0xA1 && !parts[0].flags);
    /* ...which closes his stay. */
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_participants WHERE call_id=%llu AND user_id=%llu "
             "AND left_at_ms IS NOT NULL;", (unsigned long long)call_id, (unsigned long long)ub);
    CHECK(main_db_int(q) == 1);

    /* Everyone's connection goes at once, and both come back inside the grace:
     * the call is still there. An observer outside the call watches it. */
    ocd_netloop_set_call_grace_ms(long_grace);
    CHECK(rejoin_as(&b, "bob", "pw-bob", call_id, 0xB3, &jd, parts) == 0 && jd.call_id == call_id);
    /* An observer outside the call, but asked to it, so told. */
    uint64_t uo = 0;
    CHECK(seam_open(&o) == 0 && do_handshake(&o) == 0);
    CHECK(do_auth(&o, "carol", "pw", &uo) == 0);
    CHECK(call_invite(&a, call_id, &uo, 1) == 0);
    { ocw_call_state s0; uint64_t p0[32], i0[32]; CHECK(read_state(&o, &s0, p0, i0) == 0 && s0.call_id == call_id); }
    client_close(&a);
    client_close(&b);
    CHECK(rejoin_as(&a, "alice", "pw-alice", call_id, 0xA2, &jd, parts) == 0 && jd.call_id == call_id);
    CHECK(rejoin_as(&b, "bob", "pw-bob", call_id, 0xB4, &jd, parts) == 0 && jd.call_id == call_id);
    CHECK(jd.count == 2);

    /* ...and when neither comes back, it ends at the grace. */
    ocd_netloop_set_call_grace_ms(short_grace);
    client_close(&a);
    client_close(&b);
    /* Past the grace, the loop's sweep sees both gone: the call ends. */
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM calls WHERE id=%llu AND end_reason='left';", (unsigned long long)call_id);
    pass_ms(short_grace + 500);
    CHECK(main_db_int(q) == 1);
    { int ended = 0;
      for (int i = 0; i < 16 && !ended; i++) {
          if (read_state(&o, &st, sp, si) != 0) break;
          ended = st.call_id == call_id && st.ended;
      }
      CHECK(ended); }
    (void)hdr; (void)p;
    client_close(&o);
}

/* Full audio path (REQ-150/151): two participants join a call, each gets a UDP
 * endpoint + bearer token in CALL_JOINED, and one participant's audio is relayed
 * to the other by the relay, tagged with the sender's user id. */
static void test_call_udp_vertical(void) {
    uint16_t audio_port = g_audio_port;
    client a, b;
    CHECK(seam_open(&a) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(seam_open(&b) == 0); CHECK(do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);

    ocw_header hdr; ocw_rbuf p; uint8_t buf[128]; ocw_wbuf w; ocw_call_part parts[32];
    uint8_t atok[OCD_AUDIO_TOKEN_RAND], btok[OCD_AUDIO_TOKEN_RAND];

    /* alice starts -> CALL_JOINED with the real UDP port + a 16-byte token. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_start cs = { 0, ocw_slice_str("standup"), {0}, OCW_CALL_CODEC_VP9, 1, &ub, 0 };
    CHECK(ocw_encode_call_start(&w, OCW_PROTOCOL_VERSION, &cs) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_CALL_JOINED, &hdr, &p) == 0);
    ocw_call_joined jd; CHECK(ocw_decode_call_joined(&p, &jd, parts, 32) == OCW_OK);
    const uint64_t call_id = jd.call_id;
    CHECK(jd.udp_port == audio_port && jd.token.len == OCD_AUDIO_TOKEN_RAND);
    memcpy(atok, jd.token.ptr, OCD_AUDIO_TOKEN_RAND);

    /* bob joins -> his own token; alice gets a roster update. */
    CHECK(join_call(&b, call_id, 0xB2, &jd, parts) == 0 && jd.token.len == OCD_AUDIO_TOKEN_RAND);
    memcpy(btok, jd.token.ptr, OCD_AUDIO_TOKEN_RAND);
    CHECK(read_type(&a, OCW_MSG_CALL_ROSTER, &hdr, &p) == 0);

    struct sockaddr_in relay; memset(&relay, 0, sizeof relay);
    relay.sin_family = AF_INET; relay.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    relay.sin_port = htons(audio_port);
    int sa = mk_udp_client(), sb = mk_udp_client();

    /* Each side sends a hello so the relay learns its UDP address, and each
     * hears the keepalive echo of its own -- which says the relay has it. */
    uint64_t sender; uint16_t seq; char body[64];
    udp_send_audio(sb, &relay, btok, 0, NULL);
    CHECK(udp_recv_audio(sb, &sender, &seq, body, sizeof body) >= 0);
    udp_send_audio(sa, &relay, atok, 0, NULL);
    CHECK(udp_recv_audio(sa, &sender, &seq, body, sizeof body) >= 0);

    /* alice speaks -> bob receives it, tagged with alice's user id. */
    udp_send_audio(sa, &relay, atok, 7, "hey");
    int n = udp_recv_audio(sb, &sender, &seq, body, sizeof body);
    CHECK(n == 3 && sender == ua && seq == 7 && memcmp(body, "hey", 3) == 0);

    /* alice rejoins from the same connection: a fresh token, and the old one is
     * revoked, so nothing sent with it is relayed any more. */
    CHECK(join_call(&a, call_id, 0xA1, &jd, parts) == 0 && jd.token.len == OCD_AUDIO_TOKEN_RAND);
    uint8_t atok2[OCD_AUDIO_TOKEN_RAND];
    memcpy(atok2, jd.token.ptr, OCD_AUDIO_TOKEN_RAND);
    CHECK(memcmp(atok2, atok, OCD_AUDIO_TOKEN_RAND) != 0);
    /* The old token, then the new, from one socket: the relay handles them in
     * order, so if the old were relayed it would reach bob first. What bob
     * receives first is the new one -- no wait for "nothing" needed. */
    udp_send_audio(sa, &relay, atok, 8, "old");
    udp_send_audio(sa, &relay, atok2, 9, "new");
    n = udp_recv_audio(sb, &sender, &seq, body, sizeof body);
    CHECK(n == 3 && sender == ua && seq == 9 && memcmp(body, "new", 3) == 0);

    /* bob goes silent -- no keep-alive -- and the relay sweeps him: it reports
     * him GONE and the daemon takes him out of the call, so alice's roster says
     * who can actually be heard (CALLS.md §4). */
    /* The clock held: most of the silence passes, alice speaks (her keepalive's
     * echo says the relay has seen her at that time), and the rest passes --
     * bob has now been silent past it, alice not, and the loop's next sweep
     * takes bob out. alice's roster is read until
     * it holds her alone. */
    const int silence_ms = 1500;
    ocd_netloop_set_relay_silence_ms(silence_ms);
    ocs_clock_advance(silence_ms - 200);
    udp_send_audio(sa, &relay, atok2, 10, NULL);
    CHECK(udp_recv_audio(sa, &sender, &seq, body, sizeof body) >= 0);
    pass_ms(700);
    ocw_call_roster ro;
    int gone = 0;
    while (!gone && read_type(&a, OCW_MSG_CALL_ROSTER, &hdr, &p) == 0)
        gone = ocw_decode_call_roster(&p, &ro, parts, 32) == OCW_OK && ro.count == 1 && parts[0].user_id == ua;
    CHECK(gone);
    ocd_netloop_set_relay_silence_ms(0);
    /* ...and bob, whose connection is still open, is told: a roster without him,
     * his cue to rejoin (PROTOCOL.md §5.17). */
    { int told = 0;
      for (int i = 0; i < 8 && !told; i++)
          if (read_type(&b, OCW_MSG_CALL_ROSTER, &hdr, &p) == 0 &&
              ocw_decode_call_roster(&p, &ro, parts, 32) == OCW_OK && ro.count == 1 && parts[0].user_id == ua)
              told = 1;
      CHECK(told); }

    close(sa); close(sb);
    client_close(&a);
    client_close(&b);
}

static int read_frame_or_quiet(client *c, ocw_header *hdr, ocw_rbuf *p);

/* CALL_MEDIA up: `payload` NULL for a keepalive. */
static int tcp_media_up(client *c, uint16_t seq, const char *payload) {
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_media_pkt m = { 0, seq, { (const uint8_t *)payload, payload ? strlen(payload) : 0 }, OCW_CALL_STREAM_AUDIO };
    if (ocw_encode_call_media_up(&w, OCW_PROTOCOL_VERSION, &m) != OCW_OK) return -1;
    return send_frame(c, buf, w.len);
}

/* The next CALL_MEDIA down, its payload copied to `body`: the payload's length,
 * or -1. Datagrams waiting for the relay are relayed first, as the loop would
 * have relayed them by now. */
static int tcp_media_down(client *c, uint64_t *sender, uint16_t *seq, char *body, size_t cap) {
    if (c->d && c->d->t) ocd_netloop_seam_relay(c->d->t);
    ocw_header hdr; ocw_rbuf p; ocw_call_media_pkt m;
    if (read_type(c, OCW_MSG_CALL_MEDIA, &hdr, &p) != 0 || ocw_decode_call_media_down(&p, &m) != OCW_OK) return -1;
    *sender = m.sender; *seq = m.seq;
    size_t n = m.ct.len < cap ? m.ct.len : cap;
    memcpy(body, m.ct.ptr, n);
    return (int)n;
}

/* Media over each pair of transports (PROTOCOL.md §5.17, REQ-180): alice on UDP,
 * bob and carol on the connection. What one sends reaches the others by their
 * own transport, tagged with the sender; a keepalive is answered to its sender
 * alone, on either; the latest packet's transport is the one a participant is
 * reached by, so bob can move to UDP and back mid-call. */
static void test_call_transports(void) {
    uint16_t audio_port = g_audio_port;
    client a, b, c;
    CHECK(seam_open(&a) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(seam_open(&b) == 0); CHECK(do_handshake(&b) == 0);
    CHECK(seam_open(&c) == 0); CHECK(do_handshake(&c) == 0);
    uint64_t ua = 0, ub = 0, uc = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    ocw_call_part parts[32]; ocw_call_joined jd;
    uint8_t atok[OCD_AUDIO_TOKEN_RAND], btok[OCD_AUDIO_TOKEN_RAND];
    uint64_t both[2] = { ub, uc };
    const uint64_t ch = start_call(&a, 0, 0xA1, both, 2, &jd, parts);   /* the call, by its id */
    CHECK(ch != 0);
    memcpy(atok, jd.token.ptr, OCD_AUDIO_TOKEN_RAND);
    CHECK(join_call(&b, ch, 0xB2, &jd, parts) == 0);
    memcpy(btok, jd.token.ptr, OCD_AUDIO_TOKEN_RAND);
    CHECK(join_call(&c, ch, 0xC3, &jd, parts) == 0);

    struct sockaddr_in relay; memset(&relay, 0, sizeof relay);
    relay.sin_family = AF_INET; relay.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    relay.sin_port = htons(audio_port);
    int sa = mk_udp_client(), sbu = mk_udp_client();
    uint64_t s; uint16_t q; char body[128]; int n;

    /* Keepalives: each hears its own echo, on its own transport. */
    udp_send_audio(sa, &relay, atok, 1, NULL);
    n = udp_recv_audio(sa, &s, &q, body, sizeof body);
    CHECK(n == 0 && s == ua && q == 1);
    CHECK(tcp_media_up(&b, 2, NULL) == 0);
    n = tcp_media_down(&b, &s, &q, body, sizeof body);
    CHECK(n == 0 && s == ub && q == 2);
    CHECK(tcp_media_up(&c, 3, NULL) == 0);
    n = tcp_media_down(&c, &s, &q, body, sizeof body);
    CHECK(n == 0 && s == uc && q == 3);

    /* UDP -> the connection: alice to bob and carol. Neither heard anyone's
     * keepalive but their own: the next media each reads is this. */
    udp_send_audio(sa, &relay, atok, 10, "u2t");
    n = tcp_media_down(&b, &s, &q, body, sizeof body);
    CHECK(n == 3 && s == ua && q == 10 && memcmp(body, "u2t", 3) == 0);
    n = tcp_media_down(&c, &s, &q, body, sizeof body);
    CHECK(n == 3 && s == ua && q == 10 && memcmp(body, "u2t", 3) == 0);

    /* The connection -> UDP, and -> the connection: bob to alice and carol. */
    CHECK(tcp_media_up(&b, 11, "t2x") == 0);
    n = udp_recv_audio(sa, &s, &q, body, sizeof body);
    CHECK(n == 3 && s == ub && q == 11 && memcmp(body, "t2x", 3) == 0);
    n = tcp_media_down(&c, &s, &q, body, sizeof body);
    CHECK(n == 3 && s == ub && q == 11 && memcmp(body, "t2x", 3) == 0);

    /* bob moves to UDP: his next packet comes by datagram, and so does what is
     * sent to him. Then back: one packet on the connection, and he is reached
     * there again. */
    udp_send_audio(sbu, &relay, btok, 12, NULL);
    n = udp_recv_audio(sbu, &s, &q, body, sizeof body);
    CHECK(n == 0 && s == ub && q == 12);
    udp_send_audio(sa, &relay, atok, 13, "now");
    n = udp_recv_audio(sbu, &s, &q, body, sizeof body);
    CHECK(n == 3 && s == ua && q == 13 && memcmp(body, "now", 3) == 0);
    n = tcp_media_down(&c, &s, &q, body, sizeof body);
    CHECK(n == 3 && s == ua && q == 13);
    CHECK(tcp_media_up(&b, 14, NULL) == 0);
    n = tcp_media_down(&b, &s, &q, body, sizeof body);
    CHECK(n == 0 && s == ub && q == 14);
    udp_send_audio(sa, &relay, atok, 15, "tcp");
    n = tcp_media_down(&b, &s, &q, body, sizeof body);
    CHECK(n == 3 && s == ua && q == 15 && memcmp(body, "tcp", 3) == 0);
    /* Not by datagram any more: a copy would have left before the one on the
     * connection just read, and loopback delivers at once, so a look without
     * waiting is a full one. */
    { char none[64]; CHECK(recv(sbu, none, sizeof none, MSG_DONTWAIT) < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)); }

    CHECK(call_simple(&a, OCW_MSG_CALL_LEAVE, ch) == 0);
    close(sa); close(sbu);
    client_close(&c);
    client_close(&b);
    client_close(&a);
}

/* A daemon behind a front door (AUDIO.md §4): CALL_JOINED names the port the
 * door forwards from, not the one the relay bound, and every token leads with
 * the routing prefix -- and the relay, which is told each token whole, relays
 * and sweeps by them as by any other. A daemon of its own, since both are read
 * from the environment when the loop starts. */
/* A public demo never records a call (CALLS.md §8): a daemon in demo mode, with
 * a relay of its own and the engine there, names no call-recording and refuses
 * one. */
static void test_call_recording_demo(void) {
    int udp2 = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in u2; memset(&u2, 0, sizeof u2);
    u2.sin_family = AF_INET; u2.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(bind(udp2, (struct sockaddr *)&u2, sizeof u2) == 0);
    socklen_t u2l = sizeof u2; getsockname(udp2, (struct sockaddr *)&u2, &u2l);
    shared_pause();   /* the suite's call socket given back, and set aside */
    ocd_netloop_set_audio(udp2, ntohs(u2.sin_port));
    /* The run's own values, put back at the end, as test_demo_signup does: the
     * suites after this one run in development mode. The loop loads the
     * configuration as it starts. */
    static const char *const ENV[] = { "OPENCHIME_MODE", "OPENCHIME_AUTH", "OPENCHIME_ENROLL_URL",
                                       "OPENCHIME_DEV_TEST_HOOKS", "OPENCHIME_DEV_CALL_MAX" };
    char saved[5][256];
    int had[5];
    for (int i = 0; i < 5; i++) {
        const char *v = getenv(ENV[i]);
        had[i] = v != NULL;
        snprintf(saved[i], sizeof saved[i], "%s", v ? v : "");
    }
    setenv("OPENCHIME_MODE", "demo", 1);
    setenv("OPENCHIME_AUTH", "local,relay", 1);
    setenv("OPENCHIME_ENROLL_URL", "https://central.example", 1);
    unsetenv("OPENCHIME_DEV_TEST_HOOKS");   /* development mode's alone */
    unsetenv("OPENCHIME_DEV_CALL_MAX");
    ocd_netloop_set_callrec(CALLREC_STAND_IN);
    daemon_t own;
    CHECK(own_begin(&own, "itest_recdemo.db") == 0);
    ocd_dbwriter *dbw2 = own.dbw;
    CHECK(ocd_dbwriter_register_local(dbw2, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB) != 0);
    client a;
    uint64_t ua = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(!g_auth_callrec);
    ocw_call_part parts[32]; ocw_call_joined jd;
    const uint64_t id = start_call(&a, 0, 0xA1, NULL, 0, &jd, parts);
    CHECK(id != 0);
    uint16_t code = 0;
    CHECK(call_record(&a, id, 1) == 0);
    CHECK(read_error(&a, &code) == 0 && code == OCW_ERR_RECORDING_UNAVAILABLE);
    CHECK(call_simple(&a, OCW_MSG_CALL_END, id) == 0);
    client_close(&a);
    ocd_netloop_set_callrec(NULL);
    for (int i = 0; i < 5; i++) {
        if (had[i]) setenv(ENV[i], saved[i], 1);
        else unsetenv(ENV[i]);
    }
    char cfgerr[128];
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    db_unlink("itest_recdemo.db");
    own_end(&own);   /* its loop gives the socket back as it stops */
    close(udp2);
}

static void test_call_routed(void) {
    /* Its own call socket, in place of the suite's.
 */
    int udp2 = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in u2; memset(&u2, 0, sizeof u2);
    u2.sin_family = AF_INET; u2.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(bind(udp2, (struct sockaddr *)&u2, sizeof u2) == 0);
    socklen_t u2l = sizeof u2; getsockname(udp2, (struct sockaddr *)&u2, &u2l);
    uint16_t audio_port = ntohs(u2.sin_port);
    shared_pause();   /* the suite's call socket given back, and set aside */
    ocd_netloop_set_audio(udp2, audio_port);
    setenv("OPENCHIME_MANAGED_AUDIO_TOKEN_PREFIX", "0a0b0c", 1);
    setenv("OPENCHIME_MANAGED_AUDIO_ADVERTISE_PORT", "40001", 1);
    daemon_t own;
    CHECK(own_begin(&own, "itest_routed.db") == 0);
    ocd_dbwriter *dbw2 = own.dbw;
    CHECK(ocd_dbwriter_register_local(dbw2, "alice", "pw-alice", OCW_ROLE_OWNER,  2048) != 0);
    CHECK(ocd_dbwriter_register_local(dbw2, "bob",   "pw-bob",   OCW_ROLE_MEMBER, PW_KIB) != 0);

    client a, b;
    CHECK(seam_open(&a) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(seam_open(&b) == 0); CHECK(do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);

    enum { TLEN = 3 + OCD_AUDIO_TOKEN_RAND };
    static const uint8_t PREFIX[3] = { 0x0a, 0x0b, 0x0c };
    ocw_call_part parts[32]; ocw_call_joined jd;
    uint8_t atok[TLEN], btok[TLEN];
    const uint64_t call_id = start_call(&a, 0, 0xA1, &ub, 1, &jd, parts);
    CHECK(call_id != 0);
    CHECK(jd.udp_port == 40001 && jd.token.len == TLEN && memcmp(jd.token.ptr, PREFIX, 3) == 0);
    if (jd.token.len == TLEN) memcpy(atok, jd.token.ptr, TLEN);
    CHECK(join_call(&b, call_id, 0xB2, &jd, parts) == 0);
    CHECK(jd.udp_port == 40001 && jd.token.len == TLEN && memcmp(jd.token.ptr, PREFIX, 3) == 0);
    if (jd.token.len == TLEN) memcpy(btok, jd.token.ptr, TLEN);
    CHECK(memcmp(atok + 3, btok + 3, OCD_AUDIO_TOKEN_RAND) != 0);

    /* The door is not in this test: packets go to the port the relay bound. */
    struct sockaddr_in relay; memset(&relay, 0, sizeof relay);
    relay.sin_family = AF_INET; relay.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    relay.sin_port = htons(audio_port);
    int sa = mk_udp_client(), sb = mk_udp_client();
    uint64_t sender; uint16_t seq; char body[64];
    int n = -1;
    udp_send_audio_n(sb, &relay, btok, TLEN, 0, NULL);   /* bob's address, learned */
    udp_send_audio_n(sa, &relay, atok, TLEN, 5, "routed");
    while ((n = udp_recv_audio(sb, &sender, &seq, body, sizeof body)) == 0) {}   /* past the keepalive's echo */
    CHECK(n == 6 && sender == ua && seq == 5 && memcmp(body, "routed", 6) == 0);

    /* alice rejoins: the revoke the daemon sends names her old token whole, so
     * nothing sent with it is relayed any more, and the new one is. */
    CHECK(join_call(&a, call_id, 0xA1, &jd, parts) == 0 && jd.token.len == TLEN);
    uint8_t atok2[TLEN];
    if (jd.token.len == TLEN) memcpy(atok2, jd.token.ptr, TLEN);
    n = -1;
    udp_send_audio_n(sa, &relay, atok2, TLEN, 7, "new");
    while ((n = udp_recv_audio(sb, &sender, &seq, body, sizeof body)) == 0) {}   /* past the keepalive's echo */
    CHECK(n == 3 && sender == ua && seq == 7 && memcmp(body, "new", 3) == 0);
    /* The new token is in use, so the rejoin is applied: the old one, then the
     * new, from one socket -- if the old were still relayed it would reach bob
     * first. */
    udp_send_audio_n(sa, &relay, atok, TLEN, 6, "old");
    udp_send_audio_n(sa, &relay, atok2, TLEN, 8, "new");
    while ((n = udp_recv_audio(sb, &sender, &seq, body, sizeof body)) == 0) {}
    CHECK(n == 3 && sender == ua && seq == 8 && memcmp(body, "new", 3) == 0);

    (void)ub;
    close(sa); close(sb);
    client_close(&a);
    client_close(&b);
    /* Put the shared configuration back: the shared daemon's loop reads it too. */
    unsetenv("OPENCHIME_MANAGED_AUDIO_TOKEN_PREFIX");
    unsetenv("OPENCHIME_MANAGED_AUDIO_ADVERTISE_PORT");
    char cfgerr[128];
    ocd_config_load(cfgerr, sizeof cfgerr);
    db_unlink("itest_routed.db");
    own_end(&own);   /* its loop gives the socket back as it stops */
    close(udp2);
}

/* Direct messages over the wire (REQ-050): OPEN_DM creates a kind=DM channel,
 * pushes a CHANNEL_INFO to the peer, the two participants exchange messages
 * through it, and a third user cannot post to it. */
static void test_dm_vertical(void) {
    client a, b, c;
    CHECK(seam_open(&a) == 0);
    CHECK(seam_open(&b) == 0);
    CHECK(seam_open(&c) == 0);
    CHECK(do_handshake(&a) == 0);
    CHECK(do_handshake(&b) == 0);
    CHECK(do_handshake(&c) == 0);
    uint64_t ua = 0, ub = 0, uc = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);
    client a2;                                        /* alice's second device */
    CHECK(seam_open(&a2) == 0 && do_handshake(&a2) == 0);
    uint64_t ua2 = 0;
    CHECK(do_auth(&a2, "alice", "pw-alice", &ua2) == 0 && ua2 == ua);

    uint8_t buf[256]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;

    /* alice opens a DM with bob: alice gets CHANNEL_INFO(kind=DM), bob is pushed one. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_open_dm od = { ub };
    CHECK(ocw_encode_open_dm(&w, OCW_PROTOCOL_VERSION, &od) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_CHANNEL_INFO);
    ocw_channel_info ci; CHECK(ocw_decode_channel_info(&p, &ci) == OCW_OK);
    CHECK(ci.kind == OCW_CHANNEL_KIND_DM && ci.joined == 1);
    uint64_t dm = ci.channel_id;
    CHECK(read_frame(&b, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_CHANNEL_INFO);
    ocw_channel_info ci2; CHECK(ocw_decode_channel_info(&p, &ci2) == OCW_OK);
    CHECK(ci2.channel_id == dm && ci2.kind == OCW_CHANNEL_KIND_DM);
    /* alice's other device is given it too, as alice sees it. */
    CHECK(read_type(&a2, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    { ocw_channel_info c3; CHECK(ocw_decode_channel_info(&p, &c3) == OCW_OK && c3.channel_id == dm && c3.peer_id == ub); }

    /* alice messages the DM; both participants receive the BROADCAST. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s = {0}; s.channel_id = dm; memset(s.idem, 0x4D, OCW_IDEM_SIZE);
    s.body = ocw_slice_str("hi bob, dm here");
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    uint64_t mid = 0;
    for (int i = 0; i < 2; i++) {          /* alice: SEND_ACK + own BROADCAST */
        CHECK(read_frame(&a, &hdr, &p) == 0);
        if (hdr.msg_type == OCW_MSG_SEND_ACK) { ocw_send_ack ack; CHECK(ocw_decode_send_ack(&p, &ack) == OCW_OK); mid = ack.message_id; }
    }
    CHECK(mid != 0);
    CHECK(read_frame(&b, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_BROADCAST);
    ocw_broadcast bc; CHECK(ocw_decode_broadcast(&p, &bc) == OCW_OK);
    CHECK(bc.channel_id == dm && bc.author_id == ua && bc.message_id == mid);

    /* carol (not a participant) cannot post to the DM. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s2 = {0}; s2.channel_id = dm; memset(s2.idem, 0x4E, OCW_IDEM_SIZE);
    s2.body = ocw_slice_str("intruding");
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s2) == OCW_OK);
    CHECK(send_frame(&c, buf, w.len) == 0);
    CHECK(read_frame(&c, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_ERROR);
    ocw_error e; CHECK(ocw_decode_error(&p, &e) == OCW_OK);
    CHECK(e.code == OCW_ERR_NOT_A_MEMBER && e.fatal == 0);

    /* Self-DM (REQ-055): alice opens a DM with herself and messages it; the
     * BROADCAST echoes back to her (she is the only participant). */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_open_dm self = { ua };
    CHECK(ocw_encode_open_dm(&w, OCW_PROTOCOL_VERSION, &self) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_CHANNEL_INFO);
    ocw_channel_info sci; CHECK(ocw_decode_channel_info(&p, &sci) == OCW_OK);
    CHECK(sci.kind == OCW_CHANNEL_KIND_DM && sci.joined == 1);
    uint64_t selfdm = sci.channel_id;
    CHECK(selfdm != dm);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s3 = {0}; s3.channel_id = selfdm; memset(s3.idem, 0x4F, OCW_IDEM_SIZE);
    s3.body = ocw_slice_str("note to self");
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s3) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    int got_ack = 0, got_bc = 0;
    for (int i = 0; i < 2; i++) {
        CHECK(read_frame(&a, &hdr, &p) == 0);
        if (hdr.msg_type == OCW_MSG_SEND_ACK) got_ack = 1;
        else if (hdr.msg_type == OCW_MSG_BROADCAST) {
            ocw_broadcast sb; CHECK(ocw_decode_broadcast(&p, &sb) == OCW_OK);
            CHECK(sb.channel_id == selfdm && sb.author_id == ua);
            got_bc = 1;
        }
    }
    CHECK(got_ack && got_bc);

    client_close(&a);
    client_close(&b);
    client_close(&c);
    client_close(&a2);
}

/* A block over the wire: carol blocks bob, who shares a DM with her. His
 * OPEN_DM is refused with DM_REFUSED, and what he still writes into the DM is
 * acknowledged to him but never reaches her connection. */
static void test_block_vertical(void) {
    client b, c;
    CHECK(seam_open(&b) == 0);
    CHECK(seam_open(&c) == 0);
    CHECK(do_handshake(&b) == 0);
    CHECK(do_handshake(&c) == 0);
    uint64_t ub = 0, uc = 0;
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    CHECK(do_auth(&c, "carol", "pw", &uc) == 0);

    uint8_t buf[256]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;

    /* carol opens a DM with bob; bob is pushed it. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_open_dm od = { ub };
    CHECK(ocw_encode_open_dm(&w, OCW_PROTOCOL_VERSION, &od) == OCW_OK);
    CHECK(send_frame(&c, buf, w.len) == 0);
    CHECK(read_frame(&c, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_CHANNEL_INFO);
    ocw_channel_info ci; CHECK(ocw_decode_channel_info(&p, &ci) == OCW_OK);
    uint64_t dm = ci.channel_id;
    CHECK(read_frame(&b, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_CHANNEL_INFO);

    /* carol blocks bob: BLOCKS comes back to her, naming him. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_block sb = { ub, 1 };
    CHECK(ocw_encode_set_block(&w, OCW_PROTOCOL_VERSION, &sb) == OCW_OK);
    CHECK(send_frame(&c, buf, w.len) == 0);
    CHECK(read_frame(&c, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_BLOCKS);
    uint64_t ids[OCW_MAX_BLOCKS]; uint8_t priv = 9; uint16_t n = 0;
    CHECK(ocw_decode_blocks(&p, &priv, ids, &n) == OCW_OK);
    CHECK(n == 1 && ids[0] == ub && priv == OCW_DM_PRIVACY_ANYONE);

    /* bob cannot open the DM again. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_open_dm back = { uc };
    CHECK(ocw_encode_open_dm(&w, OCW_PROTOCOL_VERSION, &back) == OCW_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    CHECK(read_frame(&b, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_ERROR);
    ocw_error e; CHECK(ocw_decode_error(&p, &e) == OCW_OK);
    CHECK(e.code == OCW_ERR_DM_REFUSED && e.fatal == 0);

    /* bob writes into the DM: his ACK and own BROADCAST arrive... */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s = {0}; s.channel_id = dm; memset(s.idem, 0x7B, OCW_IDEM_SIZE);
    s.body = ocw_slice_str("are you there");
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK);
    CHECK(send_frame(&b, buf, w.len) == 0);
    int got_ack = 0;
    for (int i = 0; i < 2; i++) {
        CHECK(read_frame(&b, &hdr, &p) == 0);
        if (hdr.msg_type == OCW_MSG_SEND_ACK) got_ack = 1;
    }
    CHECK(got_ack);
    /* ...and carol's next frame is the answer to her unblock, not his message. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_block un = { ub, 0 };
    CHECK(ocw_encode_set_block(&w, OCW_PROTOCOL_VERSION, &un) == OCW_OK);
    CHECK(send_frame(&c, buf, w.len) == 0);
    CHECK(read_frame(&c, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_BLOCKS);
    CHECK(ocw_decode_blocks(&p, &priv, ids, &n) == OCW_OK && n == 0);

    client_close(&b);
    client_close(&c);
}

/* Tenant admin ops over the wire (REQ-033): an owner mints an invite, a fresh
 * client redeems it to create + authenticate an account, the owner promotes that
 * user (SET_ROLE pushes USER_UPDATED to them), lists users, and removes a member
 * (whose connection is then dropped). */
static void test_admin_vertical(void) {
    client owner;
    CHECK(seam_open(&owner) == 0);
    CHECK(do_handshake(&owner) == 0);
    uint64_t uo = 0;
    CHECK(do_auth(&owner, "alice", "pw-alice", &uo) == 0);   /* alice is owner */

    uint8_t buf[512]; ocw_wbuf w; ocw_header hdr; ocw_rbuf p;

    /* Owner mints a member invite and receives the token. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_invite_user iu = { OCW_ROLE_MEMBER, { NULL, 0 }, 1 };
    CHECK(ocw_encode_invite_user(&w, OCW_PROTOCOL_VERSION, &iu) == OCW_OK);
    CHECK(send_frame(&owner, buf, w.len) == 0);
    CHECK(read_frame(&owner, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_INVITE_CREATED);
    ocw_invite_created ic; CHECK(ocw_decode_invite_created(&p, &ic) == OCW_OK);
    /* The token reaches a client as HEX: it gets shared in a message, so it has
     * to be text. (It is still random bytes on the daemon's side.) */
    CHECK(ic.token.len == 2 * OCW_INVITE_TOKEN_LEN && ic.role == OCW_ROLE_MEMBER);
    char token[2 * OCW_INVITE_TOKEN_LEN + 1];
    memcpy(token, ic.token.ptr, ic.token.len);
    token[ic.token.len] = '\0';
    for (size_t ti = 0; ti < ic.token.len; ti++)
        CHECK((token[ti] >= '0' && token[ti] <= '9') || (token[ti] >= 'a' && token[ti] <= 'f'));

    /* This workspace signs people in with passwords only, so an invite bound to
     * an address could never be spent: it is refused, the connection lives on,
     * and the reason says what to do instead. */
    {
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_invite_user ie = { OCW_ROLE_MEMBER, ocw_slice_str("lee@partner.example"), 1 };
        CHECK(ocw_encode_invite_user(&w, OCW_PROTOCOL_VERSION, &ie) == OCW_OK);
        CHECK(send_frame(&owner, buf, w.len) == 0);
        CHECK(read_frame(&owner, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_ERROR);
        ocw_error er;
        CHECK(ocw_decode_error(&p, &er) == OCW_OK && er.code == OCW_ERR_INVITE_UNREDEEMABLE &&
              !er.fatal && er.message.len > 0);
    }

    /* A newcomer redeems the invite on the sign-up page (AUTH.md §8.10): the
     * account is made and the token it ends with signs them in -> AUTH_OK. */
    client nh;
    CHECK(seam_open(&nh) == 0);
    CHECK(do_handshake(&nh) == 0);
    {
        char ntok[OC_TEST_TOKEN_CAP], nver[OC_TEST_VERIFIER_CAP], why[256];
        CHECK(seam_signup(token, "newhire", "willow-quartz-ferry",
                             ntok, sizeof ntok, nver, sizeof nver, why, sizeof why) == 0);
        uint8_t abuf[8192]; ocw_wbuf aw; ocw_wbuf_init(&aw, abuf, sizeof abuf);   /* room for the token */
        ocw_auth au = { OCW_AUTH_OIDC, ocw_slice_str("local"), ocw_slice_str(ntok), ocw_slice_str(nver), { NULL, 0 } };
        CHECK(ocw_encode_auth(&aw, OCW_PROTOCOL_VERSION, &au) == OCW_OK);
        CHECK(send_frame(&nh, abuf, aw.len) == 0);
    }
    CHECK(read_frame(&nh, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_AUTH_OK);
    ocw_auth_ok ok; CHECK(ocw_decode_auth_ok(&p, &ok) == OCW_OK);
    uint64_t unh = ok.user_id;
    CHECK(unh != 0 && ok.role == OCW_ROLE_MEMBER);
    /* Signing in carries the pause too (REQ-278): a brand new account is not
     * paused, but the frame is unconditional: the client must never have to
     * infer "no pause" from silence. */
    CHECK(read_frame(&nh, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_SNOOZE);
    { ocw_snooze sn0; CHECK(ocw_decode_snooze(&p, &sn0) == OCW_OK && sn0.until_ms == 0); }
    /* The owner, connected all along, is told of the new member unasked: a
     * USER_LIST of one, sent before the newcomer's AUTH_OK, so it is the next
     * frame here -- the roster gains them without a reconnect. */
    {
        CHECK(read_frame(&owner, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_USER_LIST);
        ocw_user_list_entry je[4]; uint16_t jn = 0;
        CHECK(ocw_decode_user_list(&p, je, 4, &jn) == OCW_OK && jn == 1);
        CHECK(je[0].user_id == unh && je[0].role == OCW_ROLE_MEMBER && !je[0].disabled &&
              je[0].display_name.len == 7 && memcmp(je[0].display_name.ptr, "newhire", 7) == 0);
    }
    /* ...and, having made the invitation, is told the person it brought has
     * joined (INVITEE_JOINED), after their roster row. */
    {
        CHECK(read_frame(&owner, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_INVITEE_JOINED);
        ocw_invitee_joined ij;
        CHECK(ocw_decode_invitee_joined(&p, &ij) == OCW_OK && ij.user_id == unh);
    }

    /* Owner promotes the new hire to admin: owner acks, the hire is pushed the
     * new role on their live connection. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_role sr = { unh, OCW_ROLE_ADMIN };
    CHECK(ocw_encode_set_role(&w, OCW_PROTOCOL_VERSION, &sr) == OCW_OK);
    CHECK(send_frame(&owner, buf, w.len) == 0);
    CHECK(read_frame(&owner, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_USER_UPDATED);
    ocw_user_updated uu; CHECK(ocw_decode_user_updated(&p, &uu) == OCW_OK);
    CHECK(uu.user_id == unh && uu.role == OCW_ROLE_ADMIN);
    CHECK(read_frame(&nh, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_USER_UPDATED);
    CHECK(ocw_decode_user_updated(&p, &uu) == OCW_OK && uu.user_id == unh && uu.role == OCW_ROLE_ADMIN);

    /* LIST_USERS returns the roster including the owner. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_list_users(&w, OCW_PROTOCOL_VERSION) == OCW_OK);
    CHECK(send_frame(&owner, buf, w.len) == 0);
    CHECK(read_frame(&owner, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_USER_LIST);
    ocw_user_list_entry ents[64]; uint16_t n = 0;
    CHECK(ocw_decode_user_list(&p, ents, 64, &n) == OCW_OK);
    int saw_owner = 0;
    for (uint16_t i = 0; i < n && i < 64; i++)
        if (ents[i].user_id == uo) { saw_owner = 1; CHECK(ents[i].role == OCW_ROLE_OWNER); }
    CHECK(saw_owner == 1);

    /* An invite two may use (REQ-026, a shareable link): the owner mints it
     * and is told how many; two newcomers sign up on it, the third is refused
     * on the page as any spent invite is; and a shared admin invite is refused
     * outright. Neither newcomer connects, so the owner hears nothing. */
    {
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_invite_user is = { OCW_ROLE_MEMBER, { NULL, 0 }, 2 };
        CHECK(ocw_encode_invite_user(&w, OCW_PROTOCOL_VERSION, &is) == OCW_OK);
        CHECK(send_frame(&owner, buf, w.len) == 0);
        CHECK(read_frame(&owner, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_INVITE_CREATED);
        ocw_invite_created sc; CHECK(ocw_decode_invite_created(&p, &sc) == OCW_OK && sc.uses == 2);
        char stok[2 * OCW_INVITE_TOKEN_LEN + 1];
        memcpy(stok, sc.token.ptr, sc.token.len); stok[sc.token.len] = '\0';
        char t1[OC_TEST_TOKEN_CAP], v1[OC_TEST_VERIFIER_CAP], why[256];
        CHECK(seam_signup(stok, "shared-one", "pebble-canyon-orbit",
                             t1, sizeof t1, v1, sizeof v1, why, sizeof why) == 0);
        CHECK(seam_signup(stok, "shared-two", "marble-tundra-signal",
                             t1, sizeof t1, v1, sizeof v1, why, sizeof why) == 0);
        CHECK(seam_signup(stok, "shared-three", "silver-meadow-tangent",
                             t1, sizeof t1, v1, sizeof v1, why, sizeof why) != 0);
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_invite_user ia = { OCW_ROLE_ADMIN, { NULL, 0 }, 0 };
        CHECK(ocw_encode_invite_user(&w, OCW_PROTOCOL_VERSION, &ia) == OCW_OK);
        CHECK(send_frame(&owner, buf, w.len) == 0);
        /* The owner, connected all along, is told of each newcomer as they are
         * made (a USER_LIST of one each), and, having made the invitation, that
         * each joined (INVITEE_JOINED); then the refusal. */
        int rosters = 0, joined = 0, refused = 0;
        for (int i = 0; i < 6 && !refused; i++) {
            CHECK(read_frame(&owner, &hdr, &p) == 0);
            if (hdr.msg_type == OCW_MSG_USER_LIST) { rosters++; continue; }
            if (hdr.msg_type == OCW_MSG_INVITEE_JOINED) { joined++; continue; }
            CHECK(hdr.msg_type == OCW_MSG_ERROR);
            ocw_error er; CHECK(ocw_decode_error(&p, &er) == OCW_OK && er.code == OCW_ERR_FORBIDDEN && !er.fatal);
            refused = 1;
        }
        CHECK(rosters == 2 && joined == 2 && refused);

        /* Accounts made from one address are limited to ten an hour (AUTH.md
         * §2): on an invite anyone may use, the sign-ups from here stop at the
         * tenth this hour, refused 429 with the page saying why. */
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_invite_user iu = { OCW_ROLE_MEMBER, { NULL, 0 }, 0 };
        CHECK(ocw_encode_invite_user(&w, OCW_PROTOCOL_VERSION, &iu) == OCW_OK);
        CHECK(send_frame(&owner, buf, w.len) == 0);
        CHECK(read_frame(&owner, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_INVITE_CREATED);
        ocw_invite_created uc; CHECK(ocw_decode_invite_created(&p, &uc) == OCW_OK);
        char utok[2 * OCW_INVITE_TOKEN_LEN + 1];
        memcpy(utok, uc.token.ptr, uc.token.len); utok[uc.token.len] = '\0';
        int made = 0, stopped = 0;
        for (int i = 0; i < 12 && !stopped; i++) {
            char who[32]; snprintf(who, sizeof who, "many-%d", i);
            why[0] = '\0';
            if (seam_signup(utok, who, "violet-harbor-granite",
                               t1, sizeof t1, v1, sizeof v1, why, sizeof why) == 0) { made++; continue; }
            stopped = strstr(why, "HTTP 429") != NULL;   /* the page's "Too many accounts…" */   /* contract: the HTTP status */
            if (!stopped) printf("    sign-up %d refused: %s\n", i, why);
        }
        CHECK(stopped && made >= 1 && made <= 10);
        for (int i = 0; i < 12; i++) {   /* the owner heard of each, and that they joined; nothing else waits */
            if (made-- <= 0) break;
            CHECK(read_frame(&owner, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_USER_LIST);
            CHECK(read_frame(&owner, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_INVITEE_JOINED);
        }
    }

    /* Owner removes a connected member (bob); bob's connection is dropped. */
    client bob;
    CHECK(seam_open(&bob) == 0);
    CHECK(do_handshake(&bob) == 0);
    uint64_t ub = 0;
    CHECK(do_auth(&bob, "bob", "pw-bob", &ub) == 0);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_remove_user ru = { ub };
    CHECK(ocw_encode_remove_user(&w, OCW_PROTOCOL_VERSION, &ru) == OCW_OK);
    CHECK(send_frame(&owner, buf, w.len) == 0);
    CHECK(read_frame(&owner, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_USER_UPDATED);
    CHECK(ocw_decode_user_updated(&p, &uu) == OCW_OK && uu.user_id == ub && uu.disabled == 1);
    /* bob receives the notice and then the connection closes. */
    int bob_closed = 0;
    for (int i = 0; i < 4; i++) {
        if (read_frame(&bob, &hdr, &p) != 0) { bob_closed = 1; break; }
    }
    CHECK(bob_closed == 1);
    /* And everyone else is told, so every roster shows bob as deactivated: nh,
     * a member who did nothing, hears the same USER_UPDATED. */
    int nh_heard = 0;
    for (int i = 0; i < 40 && !nh_heard; i++) {
        if (read_frame(&nh, &hdr, &p) != 0) break;
        if (hdr.msg_type == OCW_MSG_USER_UPDATED && ocw_decode_user_updated(&p, &uu) == OCW_OK &&
            uu.user_id == ub && uu.disabled == 1)
            nh_heard = 1;
    }
    CHECK(nh_heard == 1);

    client_close(&owner);
    client_close(&nh);
    client_close(&bob);
}

/* Per-connection send rate limit (REQ-190): a burst past the window cap is
 * throttled with non-fatal SEND_RATE_LIMITED errors while the in-budget sends
 * still succeed. */
static void test_send_rate_limit(void) {
    client a;
    CHECK(seam_open(&a) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);

    /* Fire OCD_SEND_RATE_MAX + 5 sends back-to-back (one window). The first
     * OCD_SEND_RATE_MAX are accepted (each -> SEND_ACK + BROADCAST to us), the
     * rest are rejected (each -> one ERROR). */
    const int max = (int)OCD_SEND_RATE_MAX;   /* config.h */
    const int over = 5;
    for (int i = 0; i < max + over; i++) {
        uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_send s = {0}; s.channel_id = 1;
        memset(s.idem, 0, OCW_IDEM_SIZE); s.idem[0] = (uint8_t)i; s.idem[1] = 0x5A;
        s.body = ocw_slice_str("flood");
        CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
    }

    /* Exactly max*(ACK+BROADCAST) + over*ERROR frames come back. */
    int acks = 0, bcasts = 0, limited = 0;
    for (int i = 0; i < max * 2 + over; i++) {
        ocw_header hdr; ocw_rbuf p;
        CHECK(read_frame(&a, &hdr, &p) == 0);
        if (hdr.msg_type == OCW_MSG_SEND_ACK) acks++;
        else if (hdr.msg_type == OCW_MSG_BROADCAST) bcasts++;
        else if (hdr.msg_type == OCW_MSG_ERROR) {
            ocw_error e; CHECK(ocw_decode_error(&p, &e) == OCW_OK);
            CHECK(e.code == OCW_ERR_SEND_RATE_LIMITED && e.fatal == 0);
            limited++;
        } else CHECK(0 /* unexpected frame */);
    }
    CHECK(acks == max && bcasts == max && limited == over);

    /* Every frame that counts as a message is held to it, each refused the same
     * way, and the connection goes on. */
    uint16_t code = 0;
    CHECK(pdm_frame_send(&a, OCW_MSG_PDM_SEND, 0, 0x44, 16) == 0);
    CHECK(read_error(&a, &code) == 0 && code == OCW_ERR_SEND_RATE_LIMITED);
    CHECK(pdm_frame_send(&a, OCW_MSG_PDM_SEND, 0, 0x45, 16) == 0);
    CHECK(read_error(&a, &code) == 0 && code == OCW_ERR_SEND_RATE_LIMITED);

    client_close(&a);
}

/* Development mode's OPENCHIME_DEV_SEND_RATE=0 lifts the send cap (a fixture
 * that seeds many messages): a burst past OCD_SEND_RATE_MAX is taken in full, on
 * a daemon of its own, whose loop is given the setting when it starts. */
static void test_send_rate_unlimited(void) {
    daemon_t own;
    setenv("OPENCHIME_DEV_SEND_RATE", "0", 1);
    CHECK(own_begin(&own, "itest_sendrate.db") == 0);
    ocd_dbwriter *dbw = own.dbw;
    if (!dbw) { unsetenv("OPENCHIME_DEV_SEND_RATE"); own_end(&own); return; }
    CHECK(ocd_dbwriter_register_local(dbw, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB) != 0);
    client a;
    CHECK(seam_open(&a) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    const int n = (int)OCD_SEND_RATE_MAX + 5;
    for (int i = 0; i < n; i++) {
        uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_send s = {0}; s.channel_id = 1;
        memset(s.idem, 0, OCW_IDEM_SIZE); s.idem[0] = (uint8_t)i; s.idem[1] = 0x6B;
        s.body = ocw_slice_str("seed");
        CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
    }
    int acks = 0, limited = 0;
    for (int i = 0; i < n * 2; i++) {
        ocw_header hdr; ocw_rbuf p;
        if (read_frame(&a, &hdr, &p) != 0) break;
        if (hdr.msg_type == OCW_MSG_SEND_ACK) acks++;
        else if (hdr.msg_type == OCW_MSG_ERROR) {
            ocw_error e;
            if (ocw_decode_error(&p, &e) == OCW_OK && e.code == OCW_ERR_SEND_RATE_LIMITED) limited++;
        }
    }
    CHECK(acks == n && limited == 0);
    client_close(&a);
    db_unlink("itest_sendrate.db");
    unsetenv("OPENCHIME_DEV_SEND_RATE");
    own_end(&own);
}

/* Count the frames `c` receives of `type` (for an ERROR, only those with
 * `code`; for presence and typing, only those about `from_user`).
 *
 * With `fence`, first ask the daemon for the channel list and stop at its
 * answer: the loop answers a connection's requests in order, so every frame it
 * queued for `c` before that request is read before the answer -- an exact end
 * to the count, where waiting for a quiet second is only a guess that costs the
 * second. Without, stop once `max` have been counted. -1 if the end never came
 * (the read timed out). */
static int count_frames(client *c, uint16_t type, uint16_t code, uint64_t from_user,
                        uint8_t *last_status, int fence, int max) {
    if (fence) {
        uint8_t fb[64]; ocw_wbuf w; ocw_wbuf_init(&w, fb, sizeof fb);
        if (ocw_encode_list_channels(&w, OCW_PROTOCOL_VERSION) != OCW_OK || send_frame(c, fb, w.len) != 0)
            return -1;
    }
    int n = 0;
    for (;;) {
        ocw_header hdr; ocw_rbuf p;
        if (read_frame_raw(c, &hdr, &p) != 0) return -1;
        if (fence && hdr.msg_type == OCW_MSG_CHANNEL_LIST) return n;
        if (hdr.msg_type != type) continue;
        if (type == OCW_MSG_ERROR) {
            ocw_error e;
            if (ocw_decode_error(&p, &e) == OCW_OK && e.code == code) n++;
        } else if (type == OCW_MSG_PRESENCE_UPDATE) {
            ocw_presence_update pu;
            if (ocw_decode_presence_update(&p, &pu) == OCW_OK && pu.user_id == from_user) {
                n++;
                if (last_status) *last_status = pu.status;
            }
        } else if (type == OCW_MSG_TYPING_UPDATE) {
            ocw_typing_update tu;
            if (ocw_decode_typing_update(&p, &tu) == OCW_OK && tu.user_id == from_user) n++;
        } else {
            n++;
        }
        if (!fence && max && n >= max) return n;
    }
}

/* Everything `c` has sent so far has been handled: its fence is answered. */
static int fenced(client *c) { return count_frames(c, 0, 0, 0, NULL, 1, 0) == 0; }

/* A SEND or SEND_REPLY frame by hand (PROTOCOL.md §2, §5.1, §5.10), for a body
 * past what ocw_encode_send will write: `parent` != 0 makes it a SEND_REPLY.
 * Returns the frame's length. */
static size_t raw_send_frame(uint8_t *buf, uint64_t channel, const uint8_t idem[OCW_IDEM_SIZE],
                             uint64_t parent, size_t body_len) {
    size_t n = 8;
    for (int i = 7; i >= 0; i--) buf[n++] = (uint8_t)(channel >> (i * 8));
    memcpy(buf + n, idem, OCW_IDEM_SIZE); n += OCW_IDEM_SIZE;
    if (parent) {
        for (int i = 7; i >= 0; i--) buf[n++] = (uint8_t)(parent >> (i * 8));
        buf[n++] = 0;                                      /* SEND_REPLY's also_channel */
    }
    buf[n++] = (uint8_t)(body_len >> 24); buf[n++] = (uint8_t)(body_len >> 16);
    buf[n++] = (uint8_t)(body_len >> 8);  buf[n++] = (uint8_t)body_len;
    memset(buf + n, 'x', body_len); n += body_len;
    if (!parent) { memset(buf + n, 0, 16); n += 16; }   /* SEND's forward source, 0/0 */
    uint32_t len = (uint32_t)(n - 4);
    uint16_t type = parent ? OCW_MSG_SEND_REPLY : OCW_MSG_SEND;
    buf[0] = (uint8_t)(len >> 24); buf[1] = (uint8_t)(len >> 16); buf[2] = (uint8_t)(len >> 8); buf[3] = (uint8_t)len;
    buf[4] = (uint8_t)(OCW_PROTOCOL_VERSION >> 8); buf[5] = (uint8_t)OCW_PROTOCOL_VERSION;
    buf[6] = (uint8_t)(type >> 8); buf[7] = (uint8_t)type;
    return n;
}

/* A body past OCW_MAX_BODY_SIZE is refused with a non-fatal BODY_TOO_LARGE naming
 * its idempotency token, and nothing is stored or broadcast; one of exactly the
 * cap is taken; the connection goes on (PROTOCOL.md §5.1). */
static void test_send_body_limit(void) {
    client a;
    CHECK(seam_open(&a) == 0);
    CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    static uint8_t big[OCW_MAX_FRAME_SIZE];
    uint8_t idem[OCW_IDEM_SIZE];

    /* One byte over, as SEND: one ERROR, nothing else. */
    memset(idem, 0, sizeof idem); idem[0] = 0xB1;
    CHECK(send_frame(&a, big, raw_send_frame(big, 1, idem, 0, OCW_MAX_BODY_SIZE + 1)) == 0);
    ocw_header hdr; ocw_rbuf p; ocw_error e;
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_ERROR);
    CHECK(ocw_decode_error(&p, &e) == OCW_OK && e.code == OCW_ERR_BODY_TOO_LARGE && e.fatal == 0 &&
          e.context.len == OCW_IDEM_SIZE && memcmp(e.context.ptr, idem, OCW_IDEM_SIZE) == 0);
    CHECK(fenced(&a));   /* no SEND_ACK, no BROADCAST */

    /* Exactly the cap is taken: acknowledged and broadcast. */
    memset(idem, 0, sizeof idem); idem[0] = 0xB2;
    CHECK(send_frame(&a, big, raw_send_frame(big, 1, idem, 0, OCW_MAX_BODY_SIZE)) == 0);
    uint64_t parent = 0; int acked = 0, heard = 0;
    for (int i = 0; i < 2; i++) {
        CHECK(read_frame(&a, &hdr, &p) == 0);
        if (hdr.msg_type == OCW_MSG_SEND_ACK) {
            ocw_send_ack ack;
            if (ocw_decode_send_ack(&p, &ack) == OCW_OK && memcmp(ack.idem, idem, OCW_IDEM_SIZE) == 0) {
                acked = 1; parent = ack.message_id;
            }
        } else if (hdr.msg_type == OCW_MSG_BROADCAST) heard = 1;
    }
    CHECK(acked && heard && parent != 0);

    /* One byte over, as SEND_REPLY to that message: the same refusal. */
    memset(idem, 0, sizeof idem); idem[0] = 0xB3;
    CHECK(send_frame(&a, big, raw_send_frame(big, 1, idem, parent, OCW_MAX_BODY_SIZE + 1)) == 0);
    CHECK(read_frame(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_ERROR);
    CHECK(ocw_decode_error(&p, &e) == OCW_OK && e.code == OCW_ERR_BODY_TOO_LARGE && e.fatal == 0 &&
          e.context.len == OCW_IDEM_SIZE && memcmp(e.context.ptr, idem, OCW_IDEM_SIZE) == 0);
    CHECK(fenced(&a));   /* no SEND_ACK, no THREAD_REPLY */

    /* The connection goes on: a short SEND is acknowledged. */
    memset(idem, 0, sizeof idem); idem[0] = 0xB4;
    uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send s = {0}; s.channel_id = 1; memcpy(s.idem, idem, OCW_IDEM_SIZE); s.body = ocw_slice_str("after");
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    acked = 0;
    for (int i = 0; i < 2 && !acked; i++) {
        CHECK(read_frame(&a, &hdr, &p) == 0);
        if (hdr.msg_type == OCW_MSG_SEND_ACK) {
            ocw_send_ack ack;
            acked = ocw_decode_send_ack(&p, &ack) == OCW_OK && memcmp(ack.idem, idem, OCW_IDEM_SIZE) == 0;
        }
    }
    CHECK(acked);

    client_close(&a);
}


/* The frames that fan out are bounded per connection (ARCH-22): typing past its
 * limit is dropped; reactions and call signalling past theirs are refused with
 * SEND_RATE_LIMITED; presence past its limit is not lost but delayed, and what
 * finally goes out is the state as it stands. And one connection writing as
 * fast as it can is read at most a budget's worth per turn. */
static void test_fanout_limits(void) {
    client a, b;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0);
    uint64_t ua = 0; CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(seam_open(&b) == 0 && do_handshake(&b) == 0);
    uint64_t ub = 0; CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    /* Every count below ends at a fence. The clock is held, so the presence
     * window passes when the test advances it, and holds the burst however
     * slow the host. */
    const int presence_ms = 2000;
    ocd_netloop_set_presence_rate_ms(presence_ms);
    CHECK(fenced(&a) && fenced(&b));               /* the sign-ins' presence, read past */

    uint8_t buf[128]; ocw_wbuf w;

    /* Typing: ten in a burst, three reach the other member. */
    for (int i = 0; i < 10; i++) {
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_typing ty = { 1, 0 };
        CHECK(ocw_encode_typing(&w, OCW_PROTOCOL_VERSION, &ty) == OCW_OK);
        CHECK(send_frame(&b, buf, w.len) == 0);
    }
    CHECK(fenced(&b));                              /* bob's burst is handled... */
    CHECK(count_frames(&a, OCW_MSG_TYPING_UPDATE, 0, ub, NULL, 1, 0) == 3);   /* ...and alice has what it made */

    /* Presence: eight changes, away first and online last. alice has set none
     * before, so the first opens her window and the burst falls inside it. Five
     * go out now; the last word follows once the window has passed, and it is
     * ONLINE. */
    for (int i = 0; i < 8; i++) {
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_presence sp = { i % 2 ? OCW_PRESENCE_ONLINE : OCW_PRESENCE_AWAY };
        CHECK(ocw_encode_set_presence(&w, OCW_PROTOCOL_VERSION, &sp) == OCW_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
    }
    uint8_t st = 0;
    CHECK(fenced(&a));
    CHECK(count_frames(&b, OCW_MSG_PRESENCE_UPDATE, 0, ua, &st, 1, 0) == 5);
    CHECK(st == OCW_PRESENCE_AWAY);
    pass_ms(presence_ms + 500);                     /* the window passes, and the loop's next turn sees it */
    CHECK(count_frames(&b, OCW_MSG_PRESENCE_UPDATE, 0, ua, &st, 0, 1) == 1);
    CHECK(st == OCW_PRESENCE_ONLINE);
    CHECK(count_frames(&b, OCW_MSG_PRESENCE_UPDATE, 0, ua, &st, 1, 0) == 0);   /* and that was all */
    ocd_netloop_set_presence_rate_ms(0);

    /* Reactions: thirty-five in a burst, the last five refused. */
    for (int i = 0; i < 35; i++) {
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_react rc = { 1, 1, ocw_slice_str(":+1:"), (uint8_t)(i % 2 ? OCW_REACT_REMOVE : OCW_REACT_ADD) };
        CHECK(ocw_encode_react(&w, OCW_PROTOCOL_VERSION, &rc) == OCW_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
    }
    CHECK(count_frames(&a, OCW_MSG_ERROR, OCW_ERR_SEND_RATE_LIMITED, 0, NULL, 1, 0) == 5);

    /* Call signalling: sixty-five in a burst, the last five refused. */
    for (int i = 0; i < 65; i++) {
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_call_share cs = { 1, 0 };
        CHECK(ocw_encode_call_share(&w, OCW_PROTOCOL_VERSION, &cs) == OCW_OK);
        CHECK(send_frame(&a, buf, w.len) == 0);
    }
    CHECK(count_frames(&a, OCW_MSG_ERROR, OCW_ERR_SEND_RATE_LIMITED, 0, NULL, 1, 0) == 5);

    client_close(&a);
    client_close(&b);
}

/* Seed `n` messages of `len` bytes into #general through the writer, which
 * bypasses the wire send limit; `tag` keeps each batch's idempotency tokens
 * apart. Each is fanned out to whoever is connected, like any other send. */
static void seed_messages(ocd_dbwriter *dbw, uint64_t author, int n, size_t len, uint8_t tag) {
    static uint8_t big[60000];
    memset(big, 'x', sizeof big);
    if (len > sizeof big) len = sizeof big;
    for (int i = 0; i < n; i++) {
        ocd_job *j = ocd_job_new(OCD_JOB_SEND, 0);
        if (!j) { CHECK(0); return; }
        j->user_id = author; j->channel_id = 1;
        memset(j->idem, 0, OCD_IDEM_LEN);
        j->idem[0] = (uint8_t)i; j->idem[1] = tag; j->idem[2] = (uint8_t)(i >> 8);
        ocd_job_set_body(j, big, len);
        ocd_dbwriter_submit(dbw, j);
    }
}

/* How many messages `author` has stored, asked of the database directly,
 * read-only, once what was submitted has run. */
static int messages_stored(uint64_t author) {
    int got = -1;
    ocd_netloop_seam_pump(g_d->t);
    sqlite3 *rdb = NULL;
    if (sqlite3_open_v2(tpath(g_d->db), &rdb, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(rdb, "SELECT count(*) FROM messages WHERE author_id=?;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)author);
            if (sqlite3_step(st) == SQLITE_ROW) got = sqlite3_column_int(st, 0);
        }
        sqlite3_finalize(st);
        sqlite3_close(rdb);
    }
    return got;
}

/* read_frame, but telling apart the two ways of getting nothing: 1 a frame,
 * 0 nothing more written while the connection is open, -1 the daemon closed
 * it (or the stream broke). A test about the daemon dropping a connection must
 * not count a quiet one as dropped. */
static int read_frame_or_quiet(client *c, ocw_header *hdr, ocw_rbuf *p) {
    if (!c->d || !c->d->t) return -1;
    for (;;) {
        if (read_frame_raw(c, hdr, p) != 0) return ocd_netloop_seam_is_open(c->d->t, c->id) ? 0 : -1;
        if (hdr->msg_type == OCW_MSG_PRESENCE_UPDATE || hdr->msg_type == OCW_MSG_TYPING_UPDATE) continue;
        return 1;
    }
}

static int send_backfill_after(client *c, uint64_t after) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_cursor cur = { 1, after };
    ocw_backfill_request req = { 1, &cur };
    if (ocw_encode_backfill_request(&w, OCW_PROTOCOL_VERSION, &req) != OCW_OK) return -1;
    return send_frame(c, buf, w.len);
}

/* A reconnect backfill larger than the output cap is REPLAYED, a slice at a
 * time, to a reader that stops reading and then resumes: all of it arrives, in
 * ascending order, and a message sent while it replays arrives after
 * BACKFILL_DONE rather than inside it. Before replay was paced, the same
 * backfill went out in one go and the connection was dropped at the cap.
 *
 * And the cap still holds: a reader that stops reading during a replay while
 * the channel keeps producing is dropped once what is waiting for it passes the
 * cap, rather than growing the daemon's memory without bound.
 *
 * A reader that stops reading is one whose writes are never reported written
 * (ocd_netloop_seam_hold_written): what the loop has handed over and not seen
 * written is what waits for it. */
static void test_out_buffer_cap(void) {
    ocd_dbwriter *dbw = g_d->dbw;
    uint64_t flooder = g_flooder;
    CHECK(flooder != 0);
    /* ~1.2 MB, past the 1 MiB cap: the daemon's own pacing is what is being
     * exercised. Bounded by OC_BACKFILL_MAX (500) on replay. */
    seed_messages(dbw, flooder, 48, 24000, 0xC7);
    CHECK(messages_stored(flooder) >= 48);

    client v;
    CHECK(seam_open(&v) == 0);
    CHECK(do_handshake(&v) == 0);
    uint64_t uv = 0;
    CHECK(do_auth(&v, "flooder", "pw", &uv) == 0);

    /* An EXPLICIT, non-zero cursor: "everything after message 1", which is all
     * 48 of them. A cursor of 0 would mean "I hold no history, send me the
     * tail" and yield only OC_BACKFILL_TAIL messages. The reader stops reading:
     * the replay goes out a slice, and waits. */
    ocd_netloop_seam_hold_written(g_d->t, v.id, 1);
    CHECK(send_backfill_after(&v, 1) == 0);
    /* The replay has begun once its first message is here; what is behind it
     * cannot go while this reader is silent, so it is still replaying when the
     * live message below is sent. */
    int replayed = 0, done = 0, closed = 0, ascending = 1, live_after_done = 0, live_early = 0;
    uint64_t last = 0;
    for (int i = 0; i < 1000 && !replayed; i++) {
        ocw_header hdr; ocw_rbuf p;
        if (read_frame_or_quiet(&v, &hdr, &p) != 1) break;
        ocw_broadcast bc;
        if (hdr.msg_type == OCW_MSG_BROADCAST && ocw_decode_broadcast(&p, &bc) == OCW_OK) {
            last = bc.message_id;
            replayed = 1;
        }
    }
    CHECK(replayed == 1);

    /* Something new while the replay is part-sent. */
    client b;
    CHECK(seam_open(&b) == 0);
    CHECK(do_handshake(&b) == 0);
    uint64_t ub = 0;
    CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
    {
        uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_send s; memset(&s, 0, sizeof s);
        s.channel_id = 1; memset(s.idem, 0x5E, OCW_IDEM_SIZE);
        s.body = ocw_slice_str("while you were replaying");
        CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK);
        CHECK(send_frame(&b, buf, w.len) == 0);
    }
    /* bob's own copy says the daemon has taken the send and fanned it out:
     * the live message is waiting behind the replay for the silent reader. */
    {
        ocw_header hdr; ocw_rbuf p; ocw_broadcast bc; int mine = 0;
        for (int i = 0; i < 64 && !mine; i++)
            if (read_type(&b, OCW_MSG_BROADCAST, &hdr, &p) == 0 && ocw_decode_broadcast(&p, &bc) == OCW_OK &&
                bc.body.len == 24 && memcmp(bc.body.ptr, "while you were replaying", 24) == 0) mine = 1;   /* contract: the test's own input, echoed */
        CHECK(mine);
    }

    /* The reader reads again: the rest of the replay, then the live message. */
    ocd_netloop_seam_hold_written(g_d->t, v.id, 0);
    for (int i = 0; i < 6000 && !live_after_done; i++) {
        ocw_header hdr; ocw_rbuf p;
        int rr = read_frame_or_quiet(&v, &hdr, &p);
        if (rr < 0) { closed = 1; break; }
        if (rr == 0) break;                          /* nothing more is coming */
        if (hdr.msg_type == OCW_MSG_BACKFILL_DONE) {
            done = 1;
            if (live_early) break;                   /* the live one already came, too soon */
            continue;
        }
        if (hdr.msg_type != OCW_MSG_BROADCAST) continue;
        ocw_broadcast bc;
        if (ocw_decode_broadcast(&p, &bc) != OCW_OK) { CHECK(0); break; }
        /* Earlier tests posted to #general too, bob among them: the live
         * message is known by what it says. */
        int live = bc.body.len == 24 && memcmp(bc.body.ptr, "while you were replaying", 24) == 0;   /* contract: the test's own input, echoed */
        if (live) { if (done) live_after_done = 1; else live_early = 1; continue; }
        if (!done) {
            if (bc.message_id <= last) ascending = 0;
            last = bc.message_id;
            replayed++;
        }
    }
    if (closed || !done || replayed < 48 || live_early || !live_after_done)
        printf("  out_buffer_cap: closed=%d done=%d replayed=%d live_early=%d live_after_done=%d\n",
               closed, done, replayed, live_early, live_after_done);
    CHECK(closed == 0);
    CHECK(done == 1);
    CHECK(replayed >= 48 && replayed <= 500);   /* ours, plus earlier tests', up to OC_BACKFILL_MAX */
    CHECK(ascending);
    CHECK(live_early == 0 && live_after_done == 1);
    client_close(&b);

    /* The cap: replay again, stop reading, and let the channel produce ~1.5 MB
     * behind it. What waits for this reader passes 1 MiB and it is dropped. The
     * replay has begun (its first message is here), and the channel's new
     * messages have been fanned out (bob, reading, has every one of them, and
     * the loop fans a message out to all its readers at once). */
    ocd_netloop_seam_hold_written(g_d->t, v.id, 1);
    CHECK(send_backfill_after(&v, 1) == 0);
    int started = 0;
    for (int i = 0; i < 1000 && !started; i++) {
        ocw_header hdr; ocw_rbuf p;
        if (read_frame_or_quiet(&v, &hdr, &p) != 1) break;
        started = hdr.msg_type == OCW_MSG_BROADCAST;
    }
    CHECK(started);
    client w;
    CHECK(seam_open(&w) == 0);
    CHECK(do_handshake(&w) == 0);
    CHECK(do_auth(&w, "bob", "pw-bob", &ub) == 0);
    seed_messages(dbw, flooder, 25, 60000, 0xC8);
    int seen = 0;
    for (int i = 0; i < 1000 && seen < 25; i++) {
        ocw_header hdr; ocw_rbuf p;
        if (read_frame_or_quiet(&w, &hdr, &p) != 1) break;
        if (hdr.msg_type == OCW_MSG_BROADCAST) seen++;
    }
    CHECK(seen == 25);
    client_close(&w);
    int closed2 = 0, frames2 = 0, done2 = 0, after2 = 0;
    for (int i = 0; i < 20000; i++) {
        ocw_header hdr; ocw_rbuf p;
        int rr = read_frame_or_quiet(&v, &hdr, &p);
        if (rr < 0) { closed2 = 1; break; }
        if (rr == 0) break;                          /* quiet, and still connected */
        frames2++;
        if (hdr.msg_type == OCW_MSG_BACKFILL_DONE) done2 = 1;
        else if (done2 && hdr.msg_type == OCW_MSG_BROADCAST) after2++;
    }
    if (!closed2) printf("  out_buffer_cap: not closed; frames=%d done=%d broadcasts_after_done=%d\n",
                         frames2, done2, after2);
    CHECK(closed2 == 1);
    client_close(&v);
}

/* Wait until `c` is told `uid` has presence `status`, passing over what it was
 * told before (a sign-in's snapshot among it); 0, or -1 if it never is. */
static int wait_presence_of(client *c, uint64_t uid, uint8_t status) {
    for (int i = 0; i < 4096; i++) {
        ocw_header hdr; ocw_rbuf p;
        if (read_frame_raw(c, &hdr, &p) != 0) return -1;
        if (hdr.msg_type != OCW_MSG_PRESENCE_UPDATE) continue;
        ocw_presence_update pu;
        if (ocw_decode_presence_update(&p, &pu) == OCW_OK && pu.user_id == uid && pu.status == status) return 0;
    }
    return -1;
}

/* A sign-in costs the loop about what telling everyone a presence change does
 * (ARCH-22). Both reach every person online; the sign-in also
 * sends the newcomer who each of them is, which with the indexes is a lookup per
 * person. Held by the connections the loop examines, not by time: a presence
 * change is one walk of everyone, a sign-in two (the newcomer's snapshot and the
 * announcement), and a walk per person -- how each person's presence and
 * do-not-disturb were found before the indexes -- is a hundred. The counts
 * are printed as a measurement. */
static void test_login_bound(void) {
    /* Ten people, two rounds: the bounds below hold for a few as for many. */
    enum { NMAX = 10 };
    const int N = NMAX, R = 2;
    static client crowd[NMAX];
    uint64_t uids[NMAX];
    int open_ok = 1;
    for (int i = 0; i < N && open_ok; i++) {
        char un[16]; snprintf(un, sizeof un, "u%03d", i);
        open_ok = seam_open(&crowd[i]) == 0 && do_handshake(&crowd[i]) == 0 &&
                  do_auth(&crowd[i], un, "pw", &uids[i]) == 0;
    }
    CHECK(open_ok);
    if (!open_ok) return;
    uint64_t presence_v = UINT64_MAX, login_v = UINT64_MAX;
    for (int r = 0; r < R; r++) {
        uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_presence sp = { (uint8_t)(r % 2 ? OCW_PRESENCE_ONLINE : OCW_PRESENCE_AWAY) };
        CHECK(ocw_encode_set_presence(&w, OCW_PROTOCOL_VERSION, &sp) == OCW_OK);
        ocd_netloop_stats_reset();
        CHECK(send_frame(&crowd[0], buf, w.len) == 0);
        CHECK(wait_presence_of(&crowd[N - 1], uids[0], sp.status) == 0);
        ocd_netloop_stats st; ocd_netloop_stats_get(&st);
        if (st.live_visits < presence_v) presence_v = st.live_visits;
    }
    for (int r = 0; r < R; r++) {
        client b;
        uint64_t ub = 0;
        CHECK(seam_open(&b) == 0 && do_handshake(&b) == 0);
        ocd_netloop_stats_reset();
        CHECK(do_auth(&b, "bob", "pw-bob", &ub) == 0);
        CHECK(wait_presence_of(&crowd[N - 1], ub, OCW_PRESENCE_ONLINE) == 0);
        ocd_netloop_stats st; ocd_netloop_stats_get(&st);
        if (st.live_visits < login_v) login_v = st.live_visits;
        client_close(&b);
        CHECK(wait_presence_of(&crowd[N - 1], ub, OCW_PRESENCE_OFFLINE) == 0);   /* gone: the next is a first sign-in */
    }
    printf("  sign-in beside %d people: %llu connections examined; a presence change to them: %llu\n",
           N, (unsigned long long)login_v, (unsigned long long)presence_v);
    CHECK(presence_v >= (uint64_t)N && presence_v < 2 * (uint64_t)(N + 8));            /* one walk of everyone */
    CHECK(login_v <= 3 * presence_v);                              /* a few walks, never one per person */
    for (int i = 0; i < N; i++) client_close(&crowd[i]);
}

/* The next GROUP_INFO for `handle`, its id; 0 if none came. */
static uint64_t read_group_info(client *c, const char *handle, uint16_t *n_members) {
    for (int i = 0; i < 64; i++) {
        ocw_header hdr; ocw_rbuf p;
        if (read_type(c, OCW_MSG_GROUP_INFO, &hdr, &p) != 0) return 0;
        uint64_t mem[OCW_MAX_GROUP_MEMBERS]; ocw_group_info gi;
        if (ocw_decode_group_info(&p, &gi, mem, OCW_MAX_GROUP_MEMBERS) != OCW_OK) return 0;
        if (gi.handle.len == strlen(handle) && memcmp(gi.handle.ptr, handle, gi.handle.len) == 0) {
            if (n_members) *n_members = gi.count;
            return gi.group_id;
        }
    }
    return 0;
}

/* The next CHANNEL_INFO for `ch`: its joined flag, or -1. */
static int read_chinfo_joined(client *c, uint64_t ch) {
    for (int i = 0; i < 64; i++) {
        ocw_header hdr; ocw_rbuf p;
        if (read_type(c, OCW_MSG_CHANNEL_INFO, &hdr, &p) != 0) return -1;
        ocw_channel_info ci;
        if (ocw_decode_channel_info(&p, &ci) == OCW_OK && ci.channel_id == ch) return ci.joined;
    }
    return -1;
}

/* Beside every CHANNEL_INFO of a channel goes its CHANNEL_GROUPS, none
 * included (REQ-309); and the groups come to a client at sign-in after its user
 * list, unasked (REQ-307). */
static void test_groups_unasked(void) {
    client a;
    CHECK(seam_open(&a) == 0); CHECK(do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    ocw_header hdr; ocw_rbuf p;
    uint8_t buf[128]; ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_list_users(&w, OCW_PROTOCOL_VERSION) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_USER_LIST, &hdr, &p) == 0);
    CHECK(read_type(&a, OCW_MSG_GROUPS_END, &hdr, &p) == 0);      /* never asked for */

    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_channel cc = { ocw_slice_str("nogroups"), 1, {0}, {0} };
    CHECK(ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &cc) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_frame_raw(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_CHANNEL_INFO);
    ocw_channel_info ci; CHECK(ocw_decode_channel_info(&p, &ci) == OCW_OK);
    int saw = 0;
    for (int i = 0; i < 16 && !saw; i++) {
        if (read_frame_raw(&a, &hdr, &p) != 0) break;
        if (hdr.msg_type != OCW_MSG_CHANNEL_GROUPS) continue;
        uint64_t gids[OCW_MAX_CHANNEL_GROUPS]; ocw_channel_groups cg;
        CHECK(ocw_decode_channel_groups(&p, &cg, gids, OCW_MAX_CHANNEL_GROUPS) == OCW_OK);
        CHECK(cg.channel_id == ci.channel_id && cg.count == 0);
        saw = 1;
    }
    CHECK(saw);
    client_close(&a);
}

/* User groups over the wire (REQ-307-309): an admin creates one and everyone
 * hears of it; a member may not; a group given to a private channel brings its
 * member in -- told with the channel and its groups -- who can then post there,
 * cannot leave it, and is told the channel is gone when taken out of the group.
 * Carol plays the member here. */
static void test_groups_vertical(void) {
    daemon_t own;
    CHECK(own_fresh(&own, "itest_groups.db") == 0);
    uint64_t crowd[10] = { 0 };
    for (int k = 0; k < 10 && own.dbw; k++) {
        char un[16]; snprintf(un, sizeof un, "u%03d", k);
        crowd[k] = ocd_dbwriter_register_local(own.dbw, un, "pw", OCW_ROLE_MEMBER, PW_KIB);
        CHECK(crowd[k] != 0);
    }
    client a, b;
    CHECK(seam_open(&a) == 0); CHECK(do_handshake(&a) == 0);
    CHECK(seam_open(&b) == 0); CHECK(do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    CHECK(do_auth(&b, "carol", "pw", &ub) == 0);
    ocw_header hdr; ocw_rbuf p;
    uint8_t buf[512]; ocw_wbuf w;

    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_group cg = { ocw_slice_str("wirecrew"), ocw_slice_str("Wire crew"), ocw_slice_str("") };
    /* A member, where members may not make groups: refused. */
    char cerr[256];
    setenv("OPENCHIME_MEMBERS_CREATE_GROUPS", "off", 1);
    CHECK(ocd_config_load(cerr, sizeof cerr) == 0);
    CHECK(ocw_encode_create_group(&w, OCW_PROTOCOL_VERSION, &cg) == OCW_OK && send_frame(&b, buf, w.len) == 0);
    uint16_t code = 0;
    CHECK(read_error(&b, &code) == 0 && code == OCW_ERR_FORBIDDEN);
    unsetenv("OPENCHIME_MEMBERS_CREATE_GROUPS");
    CHECK(ocd_config_load(cerr, sizeof cerr) == 0);
    CHECK(send_frame(&a, buf, w.len) == 0);
    uint64_t g = read_group_info(&a, "wirecrew", NULL);
    CHECK(g != 0 && read_group_info(&b, "wirecrew", NULL) == g);          /* everyone hears */

    static ocw_group_members_op op;
    op.group_id = g; op.count = 1; op.user_ids[0] = ub;
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_group_members_op(&w, OCW_PROTOCOL_VERSION, OCW_MSG_GROUP_ADD_MEMBERS, &op) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    uint16_t nm = 0;
    CHECK(read_group_info(&b, "wirecrew", &nm) == g && nm == 1);

    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_channel cc = { ocw_slice_str("crewroom"), 0, {0}, {0} };
    CHECK(ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &cc) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    ocw_channel_info ci; CHECK(ocw_decode_channel_info(&p, &ci) == OCW_OK);
    uint64_t ch = ci.channel_id;

    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_channel_group_op cgo = { ch, g };
    CHECK(ocw_encode_channel_group_op(&w, OCW_PROTOCOL_VERSION, OCW_MSG_CHANNEL_ADD_GROUP, &cgo) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_chinfo_joined(&b, ch) == 1);                               /* bob is in, and told */
    CHECK(read_type(&b, OCW_MSG_CHANNEL_GROUPS, &hdr, &p) == 0);
    uint64_t gids[OCW_MAX_CHANNEL_GROUPS]; ocw_channel_groups cgs;
    CHECK(ocw_decode_channel_groups(&p, &cgs, gids, OCW_MAX_CHANNEL_GROUPS) == OCW_OK);
    CHECK(cgs.channel_id == ch && cgs.count == 1 && cgs.group_ids[0] == g);

    /* Alice's member list says carol is in only through the group. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_list_members lm = { ch };
    CHECK(ocw_encode_list_members(&w, OCW_PROTOCOL_VERSION, &lm) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_CHANNEL_VIA_GROUP, &hdr, &p) == 0);
    {
        uint64_t vids[OCW_MAX_MEMBER_LIST]; ocw_channel_via_group cv;
        CHECK(ocw_decode_channel_via_group(&p, &cv, vids, OCW_MAX_MEMBER_LIST) == OCW_OK);
        CHECK(cv.channel_id == ch && cv.count == 1 && cv.user_ids[0] == ub);
    }

    /* He can post there, and alice hears it; an @group reaches him. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send sm; memset(&sm, 0, sizeof sm);
    sm.channel_id = ch; memset(sm.idem, 0x47, OCW_IDEM_SIZE);
    sm.body = ocw_slice_str("in via @wirecrew");
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &sm) == OCW_OK && send_frame(&b, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_BROADCAST, &hdr, &p) == 0);
    ocw_broadcast bc; CHECK(ocw_decode_broadcast(&p, &bc) == OCW_OK && bc.channel_id == ch && bc.author_id == ub);

    /* A group larger than the notice's eight names, none of them in the
     * channel: the notice names eight, and the total follows it (REQ-308). */
    {
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_create_group cb = { ocw_slice_str("wirecrowd"), ocw_slice_str("Crowd"), ocw_slice_str("") };
        CHECK(ocw_encode_create_group(&w, OCW_PROTOCOL_VERSION, &cb) == OCW_OK && send_frame(&a, buf, w.len) == 0);
        uint64_t gb = read_group_info(&a, "wirecrowd", NULL);
        CHECK(gb != 0);
        static ocw_group_members_op bop;
        bop.group_id = gb; bop.count = 10;
        for (int k = 0; k < 10; k++) bop.user_ids[k] = crowd[k];
        uint8_t big[256]; ocw_wbuf bw; ocw_wbuf_init(&bw, big, sizeof big);
        CHECK(ocw_encode_group_members_op(&bw, OCW_PROTOCOL_VERSION, OCW_MSG_GROUP_ADD_MEMBERS, &bop) == OCW_OK);
        CHECK(send_frame(&a, big, bw.len) == 0);
        uint16_t nb = 0;
        CHECK(read_group_info(&a, "wirecrowd", &nb) == gb && nb == 10);
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_send sb; memset(&sb, 0, sizeof sb);
        sb.channel_id = ch; memset(sb.idem, 0x48, OCW_IDEM_SIZE);
        sb.body = ocw_slice_str("heads up @wirecrowd");
        CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &sb) == OCW_OK && send_frame(&a, buf, w.len) == 0);
        CHECK(read_type(&a, OCW_MSG_MENTION_UNRESOLVED, &hdr, &p) == 0);
        ocw_mention_unresolved mu; CHECK(ocw_decode_mention_unresolved(&p, &mu) == OCW_OK && mu.count == 8);
        CHECK(read_frame_raw(&a, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_MENTION_UNRESOLVED_MORE);
        ocw_mention_unresolved_more um;
        CHECK(ocw_decode_mention_unresolved_more(&p, &um) == OCW_OK && um.total == 10 &&
              um.message_id == mu.message_id);
    }

    /* He cannot leave: the group keeps him in. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_channel_ref lc = { ch };
    CHECK(ocw_encode_leave_channel(&w, OCW_PROTOCOL_VERSION, &lc) == OCW_OK && send_frame(&b, buf, w.len) == 0);
    CHECK(read_error(&b, &code) == 0 && code == OCW_ERR_MEMBER_VIA_GROUP);

    /* GET_CHANNEL_INFO: who made it and who manages it, read by someone in it
     * through the group, to that connection alone, and he is still in through
     * the group after; refused to someone who may not read it; a public
     * channel's given to anyone. */
    {
        client b2, x;
        uint64_t ub2 = 0, ux = 0;
        CHECK(seam_open(&b2) == 0 && do_handshake(&b2) == 0 && do_auth(&b2, "carol", "pw", &ub2) == 0);
        while (read_frame_or_quiet(&b2, &hdr, &p) == 1) {}
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_get_channel_info gi = { ch };
        CHECK(ocw_encode_get_channel_info(&w, OCW_PROTOCOL_VERSION, &gi) == OCW_OK && send_frame(&b, buf, w.len) == 0);
        CHECK(read_type(&b, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
        ocw_channel_info gci; CHECK(ocw_decode_channel_info(&p, &gci) == OCW_OK);
        CHECK(gci.channel_id == ch && gci.creator_id == ua && gci.joined == 1);
        CHECK(gci.n_managers == 1 && gci.managers[0] == ua);            /* its creator manages it */
        int other = 0;
        while (read_frame_or_quiet(&b2, &hdr, &p) == 1) if (hdr.msg_type == OCW_MSG_CHANNEL_INFO) other = 1;
        CHECK(!other);                                                   /* his other device: nothing */
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_list_members(&w, OCW_PROTOCOL_VERSION, &lm) == OCW_OK && send_frame(&a, buf, w.len) == 0);
        CHECK(read_type(&a, OCW_MSG_CHANNEL_VIA_GROUP, &hdr, &p) == 0);
        {
            uint64_t vids[OCW_MAX_MEMBER_LIST]; ocw_channel_via_group cv;
            CHECK(ocw_decode_channel_via_group(&p, &cv, vids, OCW_MAX_MEMBER_LIST) == OCW_OK);
            CHECK(cv.count == 1 && cv.user_ids[0] == ub);               /* still through the group */
        }
        CHECK(seam_open(&x) == 0 && do_handshake(&x) == 0 && do_auth(&x, "bob", "pw-bob", &ux) == 0);
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_get_channel_info(&w, OCW_PROTOCOL_VERSION, &gi) == OCW_OK && send_frame(&x, buf, w.len) == 0);
        CHECK(read_error(&x, &code) == 0 && code == OCW_ERR_UNKNOWN_CHANNEL);   /* private, not his */
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_create_channel oc = { ocw_slice_str("openroom"), 1, {0}, {0} };
        CHECK(ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &oc) == OCW_OK && send_frame(&a, buf, w.len) == 0);
        CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
        ocw_channel_info oci; CHECK(ocw_decode_channel_info(&p, &oci) == OCW_OK);
        ocw_get_channel_info go = { oci.channel_id };
        while (read_frame_or_quiet(&x, &hdr, &p) == 1) {}                  /* the channel's own news first */
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_get_channel_info(&w, OCW_PROTOCOL_VERSION, &go) == OCW_OK && send_frame(&x, buf, w.len) == 0);
        ocw_channel_info xci; memset(&xci, 0, sizeof xci);
        int got = 0;
        for (int k = 0; k < 64 && !got; k++) {
            if (read_type(&x, OCW_MSG_CHANNEL_INFO, &hdr, &p) != 0) break;
            if (ocw_decode_channel_info(&p, &xci) == OCW_OK && xci.channel_id == oci.channel_id) got = 1;
        }
        CHECK(got && xci.creator_id == ua && xci.joined == 0);          /* public: his to read */
        CHECK(xci.n_managers == 1 && xci.managers[0] == ua);
        client_close(&x);
        client_close(&b2);
    }

    /* Out of the group: out of the channel, and told. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_group_members_op(&w, OCW_PROTOCOL_VERSION, OCW_MSG_GROUP_REMOVE_MEMBERS, &op) == OCW_OK);
    CHECK(send_frame(&a, buf, w.len) == 0);
    CHECK(read_chinfo_joined(&b, ch) == 0);

    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_group_ref gr = { g };
    CHECK(ocw_encode_delete_group(&w, OCW_PROTOCOL_VERSION, &gr) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_GROUP_DELETED, &hdr, &p) == 0);
    ocw_group_ref gd; CHECK(ocw_decode_group_ref(&p, &gd) == OCW_OK && gd.group_id == g);
    client_close(&b);
    client_close(&a);
    own_end(&own);
}

/* The two states where the specification promises UNEXPECTED_MSG_TYPE and the
 * daemon used to say nothing: a first frame that is not HELLO (socket closed
 * with nothing written) and a post-auth type no branch claims (ignored
 * silently). Our own client can trigger neither; a third-party implementer gets
 * either a bare close or a frame that vanishes with the connection still up,
 * which is the least debuggable outcome available. */
static void test_unexpected_msg_type(void) {
    /* --- first frame is not HELLO ------------------------------------------ */
    {
        client c;
        CHECK(seam_open(&c) == 0);
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_list_channels(&w, OCW_PROTOCOL_VERSION) == OCW_OK);
        CHECK(send_frame(&c, buf, w.len) == 0);

        ocw_header hdr; ocw_rbuf p;
        CHECK(read_frame(&c, &hdr, &p) == 0);
        CHECK(hdr.msg_type == OCW_MSG_REJECT);
        /* REJECT, not ERROR: no version has been negotiated, and REJECT is the
         * frame frozen at 1 that any peer of any era can read. */
        CHECK(hdr.version == 1);
        ocw_reject rej;
        CHECK(ocw_decode_reject(&p, &rej) == OCW_OK);
        CHECK(rej.code == OCW_ERR_UNEXPECTED_MSG_TYPE);
        CHECK(read_frame(&c, &hdr, &p) != 0);      /* and then closed */
        client_close(&c);
    }

    /* --- post-auth type that no branch handles ---------------------------- */
    {
        client c;
        CHECK(seam_open(&c) == 0);
        CHECK(do_handshake(&c) == 0);
        uint64_t uid = 0;
        CHECK(do_auth(&c, "alice", "pw-alice", &uid) == 0);

        /* A well-formed frame whose msg_type is not defined at this version.
         * Built by encoding a real frame and patching the type in place —
         * oc_frame_begin/end are internal to protocol.c, and the point is the
         * dispatcher, not the encoder. msg_type is the u16 at offset 6. */
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_list_channels(&w, OCW_PROTOCOL_VERSION) == OCW_OK);
        buf[6] = 0xEE; buf[7] = 0xEE;
        CHECK(send_frame(&c, buf, w.len) == 0);

        ocw_header hdr; ocw_rbuf p;
        CHECK(read_frame(&c, &hdr, &p) == 0);
        CHECK(hdr.msg_type == OCW_MSG_ERROR);
        ocw_error err;
        CHECK(ocw_decode_error(&p, &err) == OCW_OK);
        CHECK(err.code == OCW_ERR_UNEXPECTED_MSG_TYPE);
        CHECK(err.fatal == 1);
        CHECK(read_frame(&c, &hdr, &p) != 0);      /* fatal means closed */
        client_close(&c);
    }
}

/* The per-address cap (OPENCHIME_DEV_CONNS_PER_IP, 2 here) on the TLS port,
 * through admission (ocd_netloop_seam_connect): two in and the third refused at
 * accept, a close giving its place back, and IPv6 counted by its /64 apart
 * from 127.0.0.1. */
static void throttle_checks(void) {
    client a, b;
    CHECK(seam_connect(&a, "127.0.0.1", NULL, 0) == 0);
    CHECK(seam_connect(&b, "127.0.0.1", NULL, 0) == 0);
    /* The third is refused at accept -- its handshake never begins. */
    client c;
    int rc = seam_connect(&c, "127.0.0.1", NULL, 0);
    CHECK(rc != 0);
    if (rc == 0) client_close(&c);

    /* A close gives its place back: once the daemon has seen one go, the next
     * connection from the same address is let in, and the one after it is not. */
    client_close(&a);
    int back = seam_connect(&c, "127.0.0.1", NULL, 0);
    CHECK(back == 0);
    client d;
    int over = seam_connect(&d, "127.0.0.1", NULL, 0);
    CHECK(over != 0);
    if (over == 0) client_close(&d);

    /* Over IPv6 the source is the /64, and ::1 is counted like any other
     * address: two are in, the third is not -- while the two IPv4 connections
     * still held count against 127.0.0.1, not against it. */
    client e, f, g;
    CHECK(seam_connect(&e, "::1", NULL, 0) == 0);
    CHECK(seam_connect(&f, "::1", NULL, 0) == 0);
    int third = seam_connect(&g, "::1", NULL, 0);
    CHECK(third != 0);
    if (third == 0) client_close(&g);
    client_close(&e);
    client_close(&f);

    client_close(&b);
    if (back == 0) client_close(&c);
}

/* `req` on a fresh connection of the health port's site, its answer read to the
 * close: the answer's length. */
static size_t health_exchange(const char *req, char *buf, size_t cap) {
    (void)seam_http_from("127.0.0.1", 1, req, strlen(req), buf, cap);
    return strlen(buf);
}

/* The HTTP stack through the seam (ARCH-32, ARCH-25), on a loop of its own
 * with a cap of two connections per address:
 *   - /healthz answers OK and every other path the landing page, on the health
 *     port's site, in plaintext;
 *   - on the TLS port an HTTP client gets 404 for a path nothing names and 405
 *     for the webhook under the wrong method (the post itself is
 *     test_webhook_vertical, unchanged);
 *   - the health port counts against the same per-address cap as the TLS port.
 * The WebSocket transport is the I/O threads': the ioloop suite's
 * test_ioloop_websocket. */
static void test_http_stack(void) {
    setenv("OPENCHIME_DEV_CONNS_PER_IP", "2", 1);

    /* The web client the daemon serves (webapp.h): the page and the loader
     * are compiled in, the wasm beside the binary -- stood in for by a small
     * file -- is read once, and its routes join both sites; without one the
     * sites are as they were. */
    {
        char werr[256] = "";
        CHECK(!ocd_webapp_load(tpath("no-such-dir"), werr, sizeof werr) && werr[0]);
        CHECK(!ocd_webapp_is_redirect("http://x/app/", 13, "x"));
        ocs_mkdir(tpath("itest_webapp"));
        ocs_mkdir(tpath("itest_webapp/web"));
        FILE *f;
        f = fopen(tpath("itest_webapp/web/openchime.wasm"), "wb"); CHECK(f); if (f) { fwrite("\0asm", 1, 4, f); fclose(f); }
        /* Its gzip copy, as the web client's build writes it: sent to a browser that takes
         * gzip, when its trailer says it is of this wasm and no other. */
        static const unsigned char GZ[] = { 0x1f,0x8b,0x08,0x00,0x00,0x00,0x00,0x00,0x02,0x03,0x63,0x48,
                                            0x2c,0xce,0x05,0x00,0xdb,0x49,0x40,0x5f,0x04,0x00,0x00,0x00 };
        CHECK(ocd_webapp_gzip_matches(GZ, sizeof GZ, "\0asm", 4));
        CHECK(!ocd_webapp_gzip_matches(GZ, sizeof GZ, "\0asn", 4));     /* another wasm's copy */
        CHECK(!ocd_webapp_gzip_matches(GZ, sizeof GZ, "\0asm!", 5));
        CHECK(!ocd_webapp_gzip_matches(GZ + 1, sizeof GZ - 1, "\0asm", 4));   /* not gzip */
        CHECK(!ocd_webapp_gzip_matches(GZ, 10, "\0asm", 4));
        f = fopen(tpath("itest_webapp/web/openchime.wasm.gz"), "wb"); CHECK(f); if (f) { fwrite(GZ, 1, sizeof GZ, f); fclose(f); }
        /* A daemon built without the client (WEB=0) refuses to serve it and
         * says why; one built with it loads. The route assertions below
         * follow the same split. */
        if (ocd_webapp_built()) {
            CHECK(ocd_webapp_load(tpath("itest_webapp"), werr, sizeof werr));
            CHECK(ocd_webapp_loaded());
        } else {
            werr[0] = '\0';
            CHECK(!ocd_webapp_load(tpath("itest_webapp"), werr, sizeof werr));
            CHECK(!ocd_webapp_loaded() && werr[0]);   /* and says why */
        }
        /* The redirect a browser sign-in may name: the page's own origin at
         * /app/ exactly, for the Host its connection was upgraded with. */
        CHECK(ocd_webapp_is_redirect("https://chat.example:8443/app/", 30, "chat.example:8443") == ocd_webapp_built());
        CHECK(!ocd_webapp_is_redirect("http://127.0.0.1:8080/app/", 26, "127.0.0.1:8080"));   /* https only */
        CHECK(!ocd_webapp_is_redirect("https://chat.example:8443/app/x", 31, "chat.example:8443"));
        CHECK(!ocd_webapp_is_redirect("https://chat.example:8443/app/", 30, "other.example"));
        CHECK(!ocd_webapp_is_redirect("https://chat.example:8443/app/", 30, ""));
    }

    /* The daemon, started once the web client is loaded: its routes join the
     * sites when the loop starts. With SCIM on as well, its route beside them:
     * neither takes the other's place. */
    setenv("OPENCHIME_SCIM_TOKEN", SCIM_TOKEN, 1);
    daemon_t own;
    CHECK(own_seam(&own) == 0);
    {
        static char sr[4096];
        CHECK(scim_call("GET", "/scim/v2/ServiceProviderConfig", SCIM_TOKEN, NULL, sr, sizeof sr) == 200);
    }


    static char resp[8192];
    CHECK(health_exchange("GET /healthz HTTP/1.1\r\nHost: x\r\n\r\n", resp, sizeof resp) > 0);
    CHECK(strncmp(resp, "HTTP/1.1 200 OK\r\n", 17) == 0 && strstr(resp, "\r\n\r\nOK") &&
          strstr(resp, "Content-Type: text/plain\r\n"));   /* contract: HTTP */
    CHECK(health_exchange("GET /healthz?probe=1 HTTP/1.0\r\n\r\n", resp, sizeof resp) > 0);
    CHECK(strncmp(resp, "HTTP/1.1 200 OK\r\n", 17) == 0 && strstr(resp, "\r\n\r\nOK"));
    /* The web client is the TLS port's (below): in the clear the landing page
     * stands, app or no app. */
    CHECK(health_exchange("GET / HTTP/1.1\r\n\r\n", resp, sizeof resp) > 0);
    CHECK(strncmp(resp, "HTTP/1.1 200 OK\r\n", 17) == 0 &&
          strstr(resp, "text/html") && strstr(resp, "data-oc-page=\"landing\""));
    CHECK(health_exchange("GET /app/ HTTP/1.1\r\n\r\n", resp, sizeof resp) > 0);
    CHECK(strncmp(resp, "HTTP/1.1 200 OK\r\n", 17) == 0 && strstr(resp, "data-oc-page=\"landing\""));
    /* With a web client beside the daemon, the page says where it is. */
    CHECK(strstr(resp, "&mdash;") == NULL && (!ocd_webapp_loaded() || strstr(resp, "/app/") != NULL));
    /* At the name adopted from central, from the next request on, and not once it is dropped. */
    CHECK(strstr(resp, "https://acme.example.net") == NULL);
    ocd_netloop_set_adopted_address("acme.example.net");
    CHECK(health_exchange("GET / HTTP/1.1\r\n\r\n", resp, sizeof resp) > 0);
    CHECK(strncmp(resp, "HTTP/1.1 200 OK\r\n", 17) == 0 && strstr(resp, "data-oc-page=\"landing\""));
    CHECK(!ocd_webapp_loaded() || strstr(resp, "https://acme.example.net") != NULL);
    ocd_netloop_set_adopted_address(NULL);
    CHECK(health_exchange("GET / HTTP/1.1\r\n\r\n", resp, sizeof resp) > 0);
    CHECK(strstr(resp, "data-oc-page=\"landing\"") && strstr(resp, "https://acme.example.net") == NULL);
    CHECK(health_exchange("POST /anything/else HTTP/1.1\r\nContent-Length: 2\r\n\r\nhi",
                         resp, sizeof resp) > 0);
    CHECK(strncmp(resp, "HTTP/1.1 200 OK\r\n", 17) == 0 && strstr(resp, "data-oc-page=\"landing\""));
    CHECK(health_exchange("NOT HTTP\r\n\r\n", resp, sizeof resp) > 0);
    CHECK(strncmp(resp, "HTTP/1.1 400 ", 13) == 0);

    /* The TLS port's HTTP side: what it does not serve, it refuses there. */
    client h;
    CHECK(http_seam_open(&h) == 0);
    /* ...but with the web client served (webapp.h) its front door is the
     * client: "/" sends a browser to /app/, which comes with the isolation
     * headers wasm threads need, the loader and the wasm under it. */
    const char *r0 = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
    CHECK(send_frame(&h, (const uint8_t *)r0, strlen(r0)) == 0);
    http_read_response(&h, resp, sizeof resp);
    if (ocd_webapp_built()) {
        CHECK(strncmp(resp, "HTTP/1.1 302 ", 13) == 0 && strstr(resp, "Location: /app/\r\n"));   /* contract: HTTP */
        client_close(&h);
        CHECK(http_seam_open(&h) == 0);
        const char *ra = "GET /app/ HTTP/1.1\r\nHost: x\r\n\r\n";
        CHECK(send_frame(&h, (const uint8_t *)ra, strlen(ra)) == 0);
        http_read_response(&h, resp, sizeof resp);
        CHECK(strncmp(resp, "HTTP/1.1 200 OK\r\n", 17) == 0 && strstr(resp, "text/html") &&
              strstr(resp, "Cross-Origin-Opener-Policy: same-origin\r\n") &&   /* contract: HTTP */
              strstr(resp, "Cross-Origin-Embedder-Policy: require-corp\r\n") &&   /* contract: HTTP */
              strstr(resp, "<canvas id=\"canvas\""));   /* contract: the page's markup */
        client_close(&h);
        CHECK(http_seam_open(&h) == 0);
        const char *rw = "GET /app/openchime.wasm HTTP/1.1\r\nHost: x\r\n\r\n";
        CHECK(send_frame(&h, (const uint8_t *)rw, strlen(rw)) == 0);
        http_read_response(&h, resp, sizeof resp);
        CHECK(strncmp(resp, "HTTP/1.1 200 OK\r\n", 17) == 0 && strstr(resp, "Content-Type: application/wasm\r\n") &&   /* contract: HTTP */
              strstr(resp, "X-OC-Size: 4\r\n") && strstr(resp, "Content-Length: 4\r\n") &&   /* contract: HTTP */
              !strstr(resp, "Content-Encoding"));
        /* A browser that takes gzip gets the copy, its size beside it, and an
         * ETag; asking again with that ETag downloads nothing. */
        client_close(&h);
        CHECK(http_seam_open(&h) == 0);
        const char *rg = "GET /app/openchime.wasm HTTP/1.1\r\nHost: x\r\nAccept-Encoding: gzip, br\r\n\r\n";
        CHECK(send_frame(&h, (const uint8_t *)rg, strlen(rg)) == 0);
        http_read_response(&h, resp, sizeof resp);
        char etag[64] = "";
        const char *et = strstr(resp, "ETag: ");   /* contract: HTTP */
        if (et) sscanf(et + 6, "%63[^\r]", etag);
        CHECK(strncmp(resp, "HTTP/1.1 200 OK\r\n", 17) == 0 && strstr(resp, "Content-Encoding: gzip\r\n") &&   /* contract: HTTP */
              strstr(resp, "Content-Length: 24\r\n") && strstr(resp, "X-OC-Size: 4\r\n") &&   /* contract: HTTP */
              strstr(resp, "Vary: Accept-Encoding\r\n") && strstr(etag, "-gz\""));   /* contract: HTTP */
        client_close(&h);
        CHECK(http_seam_open(&h) == 0);
        char rn[256];
        snprintf(rn, sizeof rn, "GET /app/openchime.wasm HTTP/1.1\r\nHost: x\r\nAccept-Encoding: gzip\r\n"
                                "If-None-Match: %s\r\n\r\n", etag);
        CHECK(send_frame(&h, (const uint8_t *)rn, strlen(rn)) == 0);
        http_read_response(&h, resp, sizeof resp);
        CHECK(strncmp(resp, "HTTP/1.1 304 Not Modified\r\n", 27) == 0 && strstr(resp, etag) &&   /* contract: HTTP */
              !strstr(resp, "Content-Length"));
        /* The loader, compiled in gzipped as well. */
        client_close(&h);
        CHECK(http_seam_open(&h) == 0);
        const char *rj = "GET /app/openchime.js HTTP/1.1\r\nHost: x\r\nAccept-Encoding: gzip\r\n\r\n";
        CHECK(send_frame(&h, (const uint8_t *)rj, strlen(rj)) == 0);
        http_read_response(&h, resp, sizeof resp);
        CHECK(strncmp(resp, "HTTP/1.1 200 OK\r\n", 17) == 0 && strstr(resp, "Content-Encoding: gzip\r\n") &&   /* contract: HTTP */
              strstr(resp, "ETag: \""));   /* contract: HTTP */
    } else {
        /* No client in this daemon: the TLS port has no front door, and
         * refuses "/" as it does anything else it does not serve. */
        CHECK(strncmp(resp, "HTTP/1.1 404 ", 13) == 0);
    }
    client_close(&h);
    CHECK(http_seam_open(&h) == 0);
    const char *r1 = "GET /nothing-here HTTP/1.1\r\nHost: x\r\n\r\n";
    CHECK(send_frame(&h, (const uint8_t *)r1, strlen(r1)) == 0);
    http_read_response(&h, resp, sizeof resp);
    CHECK(strncmp(resp, "HTTP/1.1 404 ", 13) == 0);
    client_close(&h);
    CHECK(http_seam_open(&h) == 0);
    const char *r2 = "GET /webhook/00 HTTP/1.1\r\nHost: x\r\n\r\n";
    CHECK(send_frame(&h, (const uint8_t *)r2, strlen(r2)) == 0);
    http_read_response(&h, resp, sizeof resp);
    CHECK(strncmp(resp, "HTTP/1.1 405 ", 13) == 0);
    client_close(&h);

    /* A stalled request's 408 is test_ioloop's, on both kinds of socket. */

    /* One cap for both ports: two idle health connections from loopback fill
     * it, so a third on either port is closed at accept, unanswered. */
    uint64_t h1 = ocd_netloop_seam_open_http(own.t, "127.0.0.1", 1);
    uint64_t h2 = ocd_netloop_seam_open_http(own.t, "127.0.0.1", 1);
    CHECK(h1 != 0 && h2 != 0);
    CHECK(ocd_netloop_seam_open_http(own.t, "127.0.0.1", 1) == 0);
    client t;
    int over = seam_connect(&t, "127.0.0.1", NULL, 0);
    CHECK(over != 0);
    if (over == 0) client_close(&t);
    ocd_netloop_seam_hangup(own.t, h1);
    ocd_netloop_seam_hangup(own.t, h2);
    throttle_checks();

    unsetenv("OPENCHIME_DEV_CONNS_PER_IP");
    own_end(&own);
    unsetenv("OPENCHIME_SCIM_TOKEN");
}

/* Send AUTH_BEGIN; on AUTH_REDIRECT copy the URL out and return 0, on ERROR
 * return its code, else -1. */
static int auth_begin(client *c, const char *source, const char *redirect, const char *challenge,
                      char *url, size_t cap) {
    uint8_t buf[1024]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_auth_begin b = { ocw_slice_str(source), ocw_slice_str(redirect), ocw_slice_str(challenge) };
    if (ocw_encode_auth_begin(&w, OCW_PROTOCOL_VERSION, &b) != OCW_OK) return -1;
    if (send_frame(c, buf, w.len) != 0) return -1;
    ocw_header hdr; ocw_rbuf p;
    if (read_frame(c, &hdr, &p) != 0) return -1;
    if (hdr.msg_type == OCW_MSG_ERROR) {
        ocw_error e;
        return ocw_decode_error(&p, &e) == OCW_OK ? (int)e.code : -1;
    }
    if (hdr.msg_type != OCW_MSG_AUTH_REDIRECT) return -1;
    ocw_auth_redirect ar;
    if (ocw_decode_auth_redirect(&p, &ar) != OCW_OK || ar.authorize_url.len >= cap) return -1;
    memcpy(url, ar.authorize_url.ptr, ar.authorize_url.len);
    url[ar.authorize_url.len] = '\0';
    return 0;
}

/* A browser sign-in starts with the daemon building the relay's authorize URL
 * (AUTH.md §8.1). A daemon of its own, because it needs the relay source switched on. */
static void test_auth_begin(void) {
    daemon_t own;
    /* No call relay: the suite's call socket is set aside while this daemon runs. */
    shared_pause();
    ocd_netloop_set_audio(-1, 0);
    CHECK(own_begin(&own, "itest_begin.db") == 0);
    ocd_dbwriter *dbw2 = own.dbw;
    /* Any P-256 public key will do: nothing here presents a token. */
    static const char PEM[] =
        "-----BEGIN PUBLIC KEY-----\n"
        "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEDqHKx+q7OAQmDqj5y9NaFRRyMFoH\n"
        "tdCjHSfxAGUIA9+4UU024HTVfwxlAyEJ/AZuJbyJG5DrtbEcEXSVdX1U1A==\n"
        "-----END PUBLIC KEY-----\n";
    CHECK(ocd_dbwriter_configure_oidc(dbw2, "https://central.example", "ws_7f3a 9c/21", PEM,
                                     "https://central.example") == 0);
    CHECK(ocd_dbwriter_register_local(dbw2, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB) != 0);


    static const char CH[] = "JBbiqONGWPaAmwXk_8bT6UnlPfrn65D32eZlJS-zGG0";
    client c;
    CHECK(seam_open(&c) == 0);
    /* Both sources are offered: enabling the relay did not switch passwords off. */
    {
        CHECK(send_hello(&c, OCW_PROTOCOL_VERSION, OCW_PROTOCOL_VERSION) == 0);
        ocw_header hdr; ocw_rbuf p;
        CHECK(read_frame(&c, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_WELCOME);
        CHECK(read_frame(&c, &hdr, &p) == 0 && hdr.msg_type == OCW_MSG_AUTH_CHALLENGE);
        ocw_auth_challenge ch;
        CHECK(ocw_decode_auth_challenge(&p, &ch) == OCW_OK);
        CHECK(ch.n_sources == 2);
        CHECK(ch.sources[0].kind == OCW_SOURCE_LOCAL && ch.sources[1].kind == OCW_SOURCE_RELAY);
        CHECK(ch.sources[1].id.len == 5 && memcmp(ch.sources[1].id.ptr, "relay", 5) == 0);
    }
    char url[2048];
    /* The whole URL is the daemon's, with everything it was given escaped. */
    CHECK(auth_begin(&c, "relay", "http://127.0.0.1:53111/cb?x=1&y=2", CH, url, sizeof url) == 0);
    CHECK(strcmp(url, "https://central.example/v1/workspace/oidc/authorize?workspace=ws_7f3a%209c%2F21"
                      "&redirect_uri=http%3A%2F%2F127.0.0.1%3A53111%2Fcb%3Fx%3D1%26y%3D2"
                      "&nonce=JBbiqONGWPaAmwXk_8bT6UnlPfrn65D32eZlJS-zGG0") == 0);
    CHECK(auth_begin(&c, "relay", "http://localhost/cb", CH, url, sizeof url) == 0);
    CHECK(auth_begin(&c, "relay", "http://[::1]:9/", CH, url, sizeof url) == 0);
    /* Anything that is not loopback is refused, however much it looks like it. */
    static const char *const BAD[] = {
        "https://127.0.0.1/cb", "http://127.0.0.1.evil.example/cb", "http://127.0.0.1@evil.example/",
        "http://evil.example/127.0.0.1", "http://localhost.evil.example/", "http://127.0.0.1:99999999/",
        "http://127.0.0.1:/cb", "http://127.0.0.1/cb#frag", "http://127.0.0.1/c b", "app://callback", "",
    };
    for (size_t i = 0; i < sizeof BAD / sizeof BAD[0]; i++)
        CHECK(auth_begin(&c, "relay", BAD[i], CH, url, sizeof url) == OCW_ERR_AUTH_INVALID_TOKEN);
    /* A challenge that cannot be a SHA-256, and a source nobody offered. */
    CHECK(auth_begin(&c, "relay", "http://127.0.0.1/cb", "short", url, sizeof url) == OCW_ERR_AUTH_INVALID_TOKEN);
    CHECK(auth_begin(&c, "acme-sso", "http://127.0.0.1/cb", CH, url, sizeof url) == OCW_ERR_AUTH_SOURCE_UNAVAILABLE);
    /* The local source signs in on the daemon's own pages (AUTH.md §8.10): the
     * answer is a path, and the client picks the origin. */
    CHECK(auth_begin(&c, "local", "http://127.0.0.1/cb", CH, url, sizeof url) == 0);
    CHECK(strcmp(url, "/signin?redirect_uri=http%3A%2F%2F127.0.0.1%2Fcb"
                      "&nonce=JBbiqONGWPaAmwXk_8bT6UnlPfrn65D32eZlJS-zGG0") == 0);
    CHECK(auth_begin(&c, "local", "https://evil.example/cb", CH, url, sizeof url) == OCW_ERR_AUTH_INVALID_TOKEN);
    client_close(&c);

    /* A daemon with no call relay answers a call with CALL_UNAVAILABLE. */
    {
        client a;
        CHECK(seam_open(&a) == 0); CHECK(do_handshake(&a) == 0);
        uint64_t ua = 0;
        CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
        ocw_header hdr; ocw_rbuf p; uint8_t buf[128]; ocw_wbuf w;
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_call_start cs = { 0, ocw_slice_str("standup"), {0}, OCW_CALL_CODEC_VP9, 0, NULL, 0 };
        CHECK(ocw_encode_call_start(&w, OCW_PROTOCOL_VERSION, &cs) == OCW_OK && send_frame(&a, buf, w.len) == 0);
        CHECK(read_type(&a, OCW_MSG_ERROR, &hdr, &p) == 0);
        ocw_error er; CHECK(ocw_decode_error(&p, &er) == OCW_OK && er.code == OCW_ERR_CALL_UNAVAILABLE);
        client_close(&a);
    }

    db_unlink("itest_begin.db");
    own_end(&own);
}

/* Behind a forwarder (proxyproto.h): the address the limits key on is the one the
 * forwarder's header names, believed only because the forwarder is trusted. A
 * loop of its own, with loopback as the trusted forwarder and a per-address cap
 * of two. */
static void test_proxy_header(void) {
    setenv("OPENCHIME_TRUSTED_PROXIES", "127.0.0.0/8", 1);
    setenv("OPENCHIME_DEV_CONNS_PER_IP", "2", 1);
    daemon_t own;
    CHECK(own_seam(&own) == 0);

    static const uint8_t SIG[12] = { 0x0D,0x0A,0x0D,0x0A,0x00,0x0D,0x0A,0x51,0x55,0x49,0x54,0x0A };
    uint8_t from7[28], from8[28];
    memcpy(from7, SIG, 12); from7[12] = 0x21; from7[13] = 0x11; from7[14] = 0; from7[15] = 12;
    memset(from7 + 16, 0, 12);
    from7[16] = 203; from7[17] = 0; from7[18] = 113; from7[19] = 7;
    memcpy(from8, from7, sizeof from8); from8[19] = 8;

    /* The session begins on the byte after the header, and is an ordinary one. */
    client a, b, c, d, e;
    CHECK(seam_connect(&a, "127.0.0.1", from7, sizeof from7) == 0);
    CHECK(do_handshake(&a) == 0);
    /* The cap counts the CLIENT the header names: two from .7, and the third is
     * refused — while .8, through the same forwarder, is somebody else. With the
     * forwarder's own address counted, all of these would be one client. */
    CHECK(seam_connect(&b, "127.0.0.1", from7, sizeof from7) == 0);
    int third = seam_connect(&c, "127.0.0.1", from7, sizeof from7);
    CHECK(third != 0);
    CHECK(seam_connect(&d, "127.0.0.1", from8, sizeof from8) == 0);
    /* A trusted forwarder that sends no header is misconfigured, and is closed
     * rather than guessed about. */
    int bare = seam_connect(&e, "127.0.0.1", NULL, 0);
    CHECK(bare != 0);

    client_close(&a); client_close(&b); client_close(&d);
    if (third == 0) client_close(&c);
    if (bare == 0) client_close(&e);
    unsetenv("OPENCHIME_TRUSTED_PROXIES");
    unsetenv("OPENCHIME_DEV_CONNS_PER_IP");
    own_end(&own);
}

/* The allowed networks (REQ-192): a client outside OPENCHIME_ALLOWED_NETWORKS is
 * closed before its handshake, whether it reaches the port directly or through
 * a trusted forwarder, and counted; the health port answers everyone. Each case
 * is a loop of its own, started with the setting it is about, and each client
 * comes through admission from the address it connects from. */
static int allowed_begin(daemon_t *d, const char *nets, const char *trusted) {
    if (nets) setenv("OPENCHIME_ALLOWED_NETWORKS", nets, 1); else unsetenv("OPENCHIME_ALLOWED_NETWORKS");
    if (trusted) setenv("OPENCHIME_TRUSTED_PROXIES", trusted, 1); else unsetenv("OPENCHIME_TRUSTED_PROXIES");
    return own_seam(d);
}

static void allowed_end(daemon_t *d) {
    unsetenv("OPENCHIME_ALLOWED_NETWORKS");
    unsetenv("OPENCHIME_TRUSTED_PROXIES");
    own_end(d);
}

static void test_allowed_networks(void) {
    daemon_t own;
    client a;

    /* Loopback outside the list: the TLS port closes it, counted; the health
     * port, which is never restricted, still answers it. */
    uint64_t before = ocd_netloop_refused_networks();
    CHECK(allowed_begin(&own, "203.0.113.0/24, 2001:db8::/32", NULL) == 0);
    int refused = seam_connect(&a, "127.0.0.1", NULL, 0);
    CHECK(refused != 0);
    if (refused == 0) client_close(&a);
    CHECK(ocd_netloop_refused_networks() == before + 1);
    static char resp[4096];
    CHECK(health_exchange("GET /healthz HTTP/1.1\r\nHost: x\r\n\r\n", resp, sizeof resp) > 0 &&
          strncmp(resp, "HTTP/1.1 200 OK\r\n", 17) == 0);
    allowed_end(&own);

    /* Loopback inside the list: served as ever. */
    CHECK(allowed_begin(&own, "127.0.0.0/8,::1", NULL) == 0);
    CHECK(seam_connect(&a, "127.0.0.1", NULL, 0) == 0 && do_handshake(&a) == 0);
    client_close(&a);
    allowed_end(&own);

    /* Through a trusted forwarder the client its header names is judged, still
     * before the handshake: 203.0.113.7 is in, 198.51.100.7 is out, and a LOCAL
     * header (the forwarder's own probe) is judged by the forwarder, here
     * outside. */
    static const uint8_t SIG[12] = { 0x0D,0x0A,0x0D,0x0A,0x00,0x0D,0x0A,0x51,0x55,0x49,0x54,0x0A };
    uint8_t in[28], out[28], local[16];
    memcpy(in, SIG, 12); in[12] = 0x21; in[13] = 0x11; in[14] = 0; in[15] = 12;
    memset(in + 16, 0, 12);
    in[16] = 203; in[17] = 0; in[18] = 113; in[19] = 7;
    memcpy(out, in, sizeof out); out[16] = 198; out[17] = 51; out[18] = 100;
    memcpy(local, SIG, 12); local[12] = 0x20; local[13] = 0x00; local[14] = 0; local[15] = 0;
    before = ocd_netloop_refused_networks();
    CHECK(allowed_begin(&own, "203.0.113.0/24", "127.0.0.0/8") == 0);
    CHECK(seam_connect(&a, "127.0.0.1", in, sizeof in) == 0 && do_handshake(&a) == 0);
    client_close(&a);
    refused = seam_connect(&a, "127.0.0.1", out, sizeof out);
    CHECK(refused != 0);
    if (refused == 0) client_close(&a);
    refused = seam_connect(&a, "127.0.0.1", local, sizeof local);
    CHECK(refused != 0);
    if (refused == 0) client_close(&a);
    CHECK(ocd_netloop_refused_networks() == before + 2);
    allowed_end(&own);

    /* Unset: everyone, as every other test here already shows; once more, so the
     * case is named. */
    CHECK(allowed_begin(&own, NULL, NULL) == 0);
    CHECK(seam_connect(&a, "127.0.0.1", NULL, 0) == 0 && do_handshake(&a) == 0);
    client_close(&a);
    allowed_end(&own);
}

/* A stand-in for central's release notes: answers one request with a 200 and
 * `body`. */
/* With no loop running, setting and taking away a release-notes worker
 * returns at once: there is no loop to wait for. */
static void test_release_notes_no_loop(void) {
    char pk[1024], aud[128];
    CHECK(ocd_enroll_generate(pk, sizeof pk, aud, sizeof aud) == 0);
    ocd_release_notes_worker *rn = ocd_release_notes_new("http://127.0.0.1:9", aud, pk, NULL, NULL);
    CHECK(rn != NULL);
    ocd_netloop_set_release_notes(rn);
    CHECK(ocd_netloop_release_notes_holders() == 0);
    ocd_netloop_set_release_notes(NULL);
    CHECK(ocd_netloop_release_notes_holders() == 0);
    ocd_release_notes_stop(rn);
}

static int rn_get(client *c, const char *id) {
    uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_release_notes_get g = { ocw_slice_str(id) };
    if (ocw_encode_release_notes_get(&w, OCW_PROTOCOL_VERSION, &g) == OCW_OK) return send_frame(c, buf, w.len);
    /* A malformed id: the frame written by hand, as a client that does not
     * check would -- length, version, type, then the string. */
    size_t n = strlen(id);
    uint32_t len = (uint32_t)(4 + 2 + n);
    uint8_t f[128] = { (uint8_t)(len >> 24), (uint8_t)(len >> 16), (uint8_t)(len >> 8), (uint8_t)len,
                       (uint8_t)(OCW_PROTOCOL_VERSION >> 8), (uint8_t)OCW_PROTOCOL_VERSION,
                       (uint8_t)(OCW_MSG_RELEASE_NOTES_GET >> 8), (uint8_t)OCW_MSG_RELEASE_NOTES_GET,
                       (uint8_t)(n >> 8), (uint8_t)n };
    if (n > sizeof f - 10) return -1;
    memcpy(f + 10, id, n);
    return send_frame(c, f, 10 + n);
}

/* Release notes over the wire (PROTOCOL.md §5.16r): refused before sign-in;
 * after it, RELEASE_NOTES_UNAVAILABLE on a box with no connection to central, a
 * malformed build id refused, and the notes central gives, through the worker. */
static void test_release_notes_wire(void) {
    ocw_header hdr; ocw_rbuf p; ocw_error e;
    {
        client a;
        CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0);
        CHECK(rn_get(&a, "rel9") == 0);
        int rc = read_frame_raw(&a, &hdr, &p);
        CHECK(rc != 0 || hdr.msg_type != OCW_MSG_RELEASE_NOTES);
        client_close(&a);
    }
    client a;
    CHECK(seam_signed_in(&a, "alice", "pw-alice") == 0);
    CHECK(rn_get(&a, "rel9") == 0 && read_type(&a, OCW_MSG_ERROR, &hdr, &p) == 0 &&
          ocw_decode_error(&p, &e) == OCW_OK && e.code == OCW_ERR_RELEASE_NOTES_UNAVAILABLE);
    CHECK(rn_get(&a, "../x") == 0 && read_type(&a, OCW_MSG_ERROR, &hdr, &p) == 0 &&
          ocw_decode_error(&p, &e) == OCW_OK && e.code == OCW_ERR_MALFORMED_FRAME);

    /* Central, answered in place by the outgoing-request hook: each build's
     * notes in turn. */
    static fake_http central;
    const fake_http_answer notes[2] = { { 200, NULL, "{\"release\":9}" }, { 200, NULL, "{\"release\":10}" } };
    fake_http_install(&central, notes, 2, (fake_http_answer){ 0, NULL, NULL });
    const char *url = "http://127.0.0.1:9";
    char pk[1024], aud[128];
    CHECK(ocd_enroll_generate(pk, sizeof pk, aud, sizeof aud) == 0);
    ocd_release_notes_worker *rn = ocd_release_notes_new(url, aud, pk, NULL, NULL);
    CHECK(rn != NULL);
    ocd_netloop_set_release_notes(rn);
    g_rn_wk = rn;                              /* it fetches when a read finds nothing */
    /* Asked once the worker is there: fetched from central and answered. */
    CHECK(rn_get(&a, "rel9") == 0);
    ocw_release_notes m;
    CHECK(read_type(&a, OCW_MSG_RELEASE_NOTES, &hdr, &p) == 0 && ocw_decode_release_notes(&p, &m) == OCW_OK &&
          m.status == 200 && m.body.len == 13 && !memcmp(m.body.ptr, "{\"release\":9}", 13));
    CHECK(central.seen == 1 && strstr(central.path[0], "rel9") != NULL);
    /* Handed over with the loop running: once the setter returns, no loop
     * holds the worker, so it is stopped at once; and the loop, still
     * serving, takes up the next one. */
    CHECK(ocd_netloop_release_notes_holders() >= 1);
    ocd_netloop_set_release_notes(NULL);
    g_rn_wk = NULL;
    CHECK(ocd_netloop_release_notes_holders() == 0);   /* contract: none holds the worker it replaced */
    ocd_release_notes_stop(rn);
    ocd_release_notes_worker *rn2 = ocd_release_notes_new(url, aud, pk, NULL, NULL);
    CHECK(rn2 != NULL);
    ocd_netloop_set_release_notes(rn2);
    g_rn_wk = rn2;
    CHECK(rn_get(&a, "rel10") == 0);
    CHECK(read_type(&a, OCW_MSG_RELEASE_NOTES, &hdr, &p) == 0 && ocw_decode_release_notes(&p, &m) == OCW_OK &&
          m.status == 200 && m.body.len == 14 && !memcmp(m.body.ptr, "{\"release\":10}", 14));
    CHECK(central.seen == 2 && strstr(central.path[1], "rel10") != NULL);
    ocd_netloop_set_release_notes(NULL);
    g_rn_wk = NULL;
    CHECK(ocd_netloop_release_notes_holders() == 0);
    ocd_release_notes_stop(rn2);
    fake_http_remove();
    client_close(&a);
}

static int export_wire_tests(void);

/* The accounts a daemon's tests sign in as, made before they run. 0, or -1. */
static int register_accounts(ocd_dbwriter *dbw, int crowd) {
    int ok = 1;
    ok &= ocd_dbwriter_register_local(dbw, "alice",     "pw-alice", OCW_ROLE_OWNER,  2048) != 0;
    ok &= ocd_dbwriter_register_local(dbw, "bob",       "pw-bob",   OCW_ROLE_MEMBER, PW_KIB) != 0;
    ok &= ocd_dbwriter_register_local(dbw, "bf-sender", "pw",       OCW_ROLE_MEMBER, PW_KIB) != 0;
    ok &= ocd_dbwriter_register_local(dbw, "bf-reader", "pw",       OCW_ROLE_MEMBER, PW_KIB) != 0;
    ok &= ocd_dbwriter_register_local(dbw, "carol",     "pw",       OCW_ROLE_MEMBER, PW_KIB) != 0;
    ok &= ocd_dbwriter_register_local(dbw, "roy",       "pw-roy",   OCW_ROLE_MEMBER, PW_KIB) != 0;
    ok &= ocd_dbwriter_register_local(dbw, "sid",       "pw-sid",   OCW_ROLE_MEMBER, PW_KIB) != 0;
    /* In the workspace and out of every channel test_thread_meta_vertical makes. */
    ok &= ocd_dbwriter_register_local(dbw, "tm-outsider", "pw-tmo", OCW_ROLE_MEMBER, PW_KIB) != 0;
    g_flooder = ocd_dbwriter_register_local(dbw, "flooder", "pw", OCW_ROLE_MEMBER, PW_KIB);
    ok &= g_flooder != 0;
    for (int i = 0; crowd && i < 10; i++) {   /* a crowd, for test_login_bound */
        char un[16]; snprintf(un, sizeof un, "u%03d", i);
        ok &= ocd_dbwriter_register_local(dbw, un, "pw", OCW_ROLE_MEMBER, PW_KIB) != 0;
    }
    return ok ? 0 : -1;
}

/* An environment variable set for the suite, and put back after. */
typedef struct { const char *name; char was[600]; int had; } env_saved;
static void env_set(env_saved *e, const char *name, const char *value) {
    const char *old = getenv(name);
    e->name = name;
    e->had = old != NULL;
    snprintf(e->was, sizeof e->was, "%s", old ? old : "");
    if (value) setenv(name, value, 1); else unsetenv(name);
}
static void env_put_back(const env_saved *e) {
    if (e->had) setenv(e->name, e->was, 1); else unsetenv(e->name);
}

/* ---- send-time data-loss prevention (REQ-277, docs/details/DLP.md) -----------
 * The daemon end to end against the stand-in endpoint (dlp_endpoint.h): each
 * way content is stored, allowed, replaced and blocked; every failure under
 * either policy; the order of a connection's messages; encrypted DMs; uploads. */

static dlp_endpoint g_dlpe;

#define DLP_SECRET "a-secret-of-at-least-16"

/* The stand-in in place of the daemon's connections to the endpoint, and a
 * daemon of the test's own with DLP on: `failure` and `e2e` as
 * OPENCHIME_DLP_FAILURE and OPENCHIME_DLP_E2E say, a message given
 * `timeout_ms` of the held clock. 0, or -1. */
static int dlp_up(daemon_t *own, const char *db, const char *failure, const char *e2e, int timeout_ms) {
    if (dlpe_start(&g_dlpe, "/scan", DLP_SECRET, NULL, NULL) != 0) return -1;
    char t[16];
    snprintf(t, sizeof t, "%d", timeout_ms);
    setenv("OPENCHIME_DLP_URL", "https://dlp.test/scan", 1);
    setenv("OPENCHIME_DLP_SECRET", DLP_SECRET, 1);
    setenv("OPENCHIME_DLP_FAILURE", failure, 1);
    setenv("OPENCHIME_DLP_E2E", e2e, 1);
    setenv("OPENCHIME_DLP_TIMEOUT_MS", t, 1);
    setenv("OPENCHIME_DLP_FILE_TIMEOUT_MS", "2000", 1);
    setenv("OPENCHIME_DLP_MAX_FILE_MB", "1", 1);
    if (g_audio_udp >= 0) ocd_netloop_set_audio(g_audio_udp, g_audio_port);
    return own_fresh(own, db);
}

static void dlp_down(daemon_t *own) {
    static const char *names[] = { "OPENCHIME_DLP_URL", "OPENCHIME_DLP_SECRET", "OPENCHIME_DLP_FAILURE", "OPENCHIME_DLP_E2E",
                                   "OPENCHIME_DLP_TIMEOUT_MS", "OPENCHIME_DLP_FILE_TIMEOUT_MS", "OPENCHIME_DLP_MAX_FILE_MB",
                                   "OPENCHIME_WIDGET", "OPENCHIME_WIDGET_ORIGINS", "OPENCHIME_WIDGET_CHANNEL" };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) unsetenv(names[i]);
    own_end(own);
    CHECK(dlpe_violations(&g_dlpe) == 0);          /* every request kept the contract */
    dlpe_stop(&g_dlpe);
}

static int dlp_send(client *c, uint64_t ch, uint64_t parent, const char *body, uint8_t fill) {
    uint8_t buf[2048]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    if (parent) {
        ocw_send_reply s; memset(&s, 0, sizeof s);
        s.channel_id = ch; s.parent_id = parent; memset(s.idem, fill, sizeof s.idem); s.body = ocw_slice_str(body);
        if (ocw_encode_send_reply(&w, OCW_PROTOCOL_VERSION, &s) != OCW_OK) return -1;
    } else {
        ocw_send s; memset(&s, 0, sizeof s);
        s.channel_id = ch; memset(s.idem, fill, sizeof s.idem); s.body = ocw_slice_str(body);
        if (ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &s) != OCW_OK) return -1;
    }
    return send_frame(c, buf, w.len);
}

/* The sender's answer: its SEND_ACK's message id, or 0 and the ERROR's code,
 * words and context. */
static uint64_t dlp_answer(client *c, uint16_t *code, char *msg, size_t cap, uint8_t *ctx, size_t *ctxlen) {
    ocw_header hdr; ocw_rbuf p;
    *code = 0;
    if (msg && cap) msg[0] = '\0';
    for (int i = 0; i < 16; i++) {
        if (read_frame(c, &hdr, &p) != 0) return 0;
        if (hdr.msg_type == OCW_MSG_SEND_ACK) {
            ocw_send_ack ack;
            return ocw_decode_send_ack(&p, &ack) == OCW_OK ? ack.message_id : 0;
        }
        if (hdr.msg_type == OCW_MSG_ERROR) {
            ocw_error er;
            if (ocw_decode_error(&p, &er) != OCW_OK) return 0;
            *code = er.code;
            if (msg && cap) snprintf(msg, cap, "%.*s", (int)er.message.len, (const char *)er.message.ptr);
            if (ctx && ctxlen) { *ctxlen = er.context.len; memcpy(ctx, er.context.ptr, er.context.len < 32 ? er.context.len : 32); }
            return 0;
        }
    }
    return 0;
}

/* The next BROADCAST `c` is sent: its body, and its id. */
static uint64_t dlp_heard(client *c, char *out, size_t cap) {
    ocw_header hdr; ocw_rbuf p; ocw_broadcast b;
    out[0] = '\0';
    if (read_type(c, OCW_MSG_BROADCAST, &hdr, &p) != 0 || ocw_decode_broadcast(&p, &b) != OCW_OK) return 0;
    snprintf(out, cap, "%.*s", (int)b.body.len, (const char *)b.body.ptr);
    return b.message_id;
}

/* How many audit rows of the DLP family name `action`; with `stored` >= 0,
 * only those of that outcome. And none of them carries the SSN. */
static int dlp_audits(const char *action, int stored) {
    char q[300];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM audit_log WHERE family=6 AND action='%s'%s%s;", action,
             stored >= 0 ? " AND outcome=" : "", stored >= 0 ? (stored ? "1" : "0") : "");
    CHECK(main_db_int("SELECT COUNT(*) FROM audit_log WHERE instr(COALESCE(detail,''),'45-6789') OR "
                      "instr(COALESCE(target,''),'45-6789');") == 0);
    return main_db_int(q);
}

/* Whether `needle` is anywhere in the daemon's database: every table's every
 * text or blob value, the search index's own tables among them. */
static int dlp_db_holds(const char *needle) {
    if (g_d && g_d->t) ocd_netloop_seam_pump(g_d->t);
    sqlite3 *db = NULL;
    int found = 0;
    if (sqlite3_open_v2(tpath(g_d->db), &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) { sqlite3_close(db); return -1; }
    sqlite3_busy_timeout(db, 5000);
    sqlite3_stmt *tl = NULL;
    sqlite3_prepare_v2(db, "SELECT name FROM sqlite_master WHERE type='table';", -1, &tl, NULL);
    while (tl && sqlite3_step(tl) == SQLITE_ROW && !found) {
        char q[300];
        snprintf(q, sizeof q, "SELECT * FROM \"%s\";", (const char *)sqlite3_column_text(tl, 0));
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, q, -1, &st, NULL) != SQLITE_OK) { sqlite3_finalize(st); continue; }
        while (sqlite3_step(st) == SQLITE_ROW && !found)
            for (int i = 0; i < sqlite3_column_count(st); i++) {
                int ty = sqlite3_column_type(st, i);
                if (ty != SQLITE_TEXT && ty != SQLITE_BLOB) continue;
                const void *v = sqlite3_column_blob(st, i);
                int n = sqlite3_column_bytes(st, i);
                if (v && n && memmem(v, (size_t)n, needle, strlen(needle))) { found = 1; break; }
            }
        sqlite3_finalize(st);
    }
    sqlite3_finalize(tl);
    sqlite3_close(db);
    return found;
}

/* The latest request the endpoint was sent holds `piece`. */
static int dlp_asked(const char *piece) {
    seam_work(g_d);                                /* what waits for a verdict, asked */
    char *b = dlpe_last_body(&g_dlpe);
    int ok = b && strstr(b, piece) != NULL;
    if (!ok) printf("    the last request: %s\n", b ? b : "(none)");
    free(b);
    return ok;
}

static void dlp_script(const char *body) { dlpe_script s = { .body = body }; dlpe_script_add(&g_dlpe, s); }

#define DLP_SSN "123-45-6789"
#define BLOCK_NO "{\"version\":1,\"verdict\":\"block\",\"reason\":\"that is not allowed here\"}"

/* The posting and changing methods over the wire: each through the wire's own
 * job, so the members of the channel hear it as from a client; a post under an
 * Idempotency-Key once, and the same key with other text refused; the agent's
 * own messages changed and nobody else's; reactions, pins, bookmarks, the
 * channel's topic and members; groups by the rule the wire applies. */
static void test_api_writes(void) {
    daemon_t own;
    CHECK(own_begin(&own, "itest_api_writes.db") == 0);
    ocd_dbwriter *dbw2 = own.dbw;
    if (!dbw2) return;
    uint64_t alice = ocd_dbwriter_register_local(dbw2, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB);
    uint64_t bob = ocd_dbwriter_register_local(dbw2, "bob", "pw-bob", OCW_ROLE_MEMBER, PW_KIB);
    CHECK(alice != 0 && bob != 0);
    static char resp[65536];
    char ts[OCD_WEBAPI_TS_MAX], ts2[OCD_WEBAPI_TS_MAX], body[1024], q[300], heard[512];
    client a;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    uint64_t agent = 0;
    char tok[96], ro[96];
    api_token(&a, &agent, "Writer", "chat:write channels:manage groups:write reactions:write pins:write"
              " bookmarks:write usergroups:write", tok, sizeof tok, NULL);
    api_token(&a, &agent, "reads", "channels:read", ro, sizeof ro, NULL);
    ocw_header hdr; ocw_rbuf p; uint8_t buf[512]; ocw_wbuf w;
    uint64_t out = 0;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_channel cc = { ocw_slice_str("api-out"), 0, {0}, {0} };
    CHECK(ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &cc) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    {
        static ocw_channel_info ci;
        CHECK(ocw_decode_channel_info(&p, &ci) == OCW_OK);
        out = ci.channel_id;
    }
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_channel_member_op inv = { OCD_DEFAULT_CHANNEL, agent };
    CHECK(ocw_encode_invite_to_channel(&w, OCW_PROTOCOL_VERSION, &inv) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    sqlite3 *db = NULL;
    CHECK(sqlite3_open_v2(tpath("itest_api_writes.db"), &db, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK);
    sqlite3_busy_timeout(db, 5000);

    /* A post: answered with its ts and the message, and heard by the channel. */
    snprintf(body, sizeof body, "channel=C1&text=hello%%20%%3C%%40U%llu%%3E", (unsigned long long)alice);
    CHECK(api_call("POST", "chat.postMessage", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"ok\":true,\"channel\":\"C1\",\"ts\":\"") != NULL);
    api_str(resp, "ts", ts, sizeof ts);
    uint64_t m1 = dlp_heard(&a, heard, sizeof heard);
    snprintf(body, sizeof body, "hello <@U%llu>", (unsigned long long)alice);
    CHECK(m1 != 0 && !strcmp(heard, body));
    char want[OCD_WEBAPI_TS_MAX];
    api_ts_of(db, m1, want);
    CHECK(!strcmp(ts, want));
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM mentions WHERE message_id=%llu AND user_id=%llu;",
             (unsigned long long)m1, (unsigned long long)alice);
    CHECK(mcp_scalar(db, q) == 1);                    /* <@U42> is a mention */
    snprintf(q, sizeof q, "SELECT author_id FROM messages WHERE id=%llu;", (unsigned long long)m1);
    CHECK((uint64_t)mcp_scalar(db, q) == agent);

    /* Under an Idempotency-Key: once, however often; the key with other text refused. */
    const char *key = "Idempotency-Key: k-1\r\n";
    CHECK(api_call("POST", "chat.postMessage", tok, API_FORM, "channel=C1&text=just-once", key, resp, sizeof resp) == 200);
    api_str(resp, "ts", ts2, sizeof ts2);
    CHECK(ts2[0] != '\0');
    CHECK(api_call("POST", "chat.postMessage", tok, API_FORM, "channel=C1&text=just-once", key, resp, sizeof resp) == 200);
    CHECK(strstr(resp, ts2) != NULL);
    CHECK(api_call("POST", "chat.postMessage", tok, API_FORM, "channel=C1&text=another", key, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":false,\"error\":\"idempotency_conflict\"}") != NULL);
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='just-once';") == 1);
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='another';") == 0);

    /* A reply by thread_ts, and the refusals: a channel it is not in, no text,
     * a token without chat:write. */
    snprintf(body, sizeof body, "channel=C1&text=in-thread&thread_ts=%s", ts);
    CHECK(api_call("POST", "chat.postMessage", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"ok\":true") && strstr(resp, "\"thread_ts\":\""));
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE parent_id=%llu AND CAST(body AS TEXT)='in-thread';",
             (unsigned long long)m1);
    CHECK(mcp_scalar(db, q) == 1);
    snprintf(body, sizeof body, "channel=C%llu&text=x", (unsigned long long)out);
    CHECK(api_call("POST", "chat.postMessage", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"channel_not_found\"") != NULL);
    CHECK(api_call("POST", "chat.postMessage", tok, API_FORM, "channel=C1", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"no_text\"") != NULL);
    CHECK(api_call("POST", "chat.postMessage", ro, API_FORM, "channel=C1&text=x", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"missing_scope\",\"needed\":\"chat:write\"") != NULL);

    /* Its own message changed and deleted; alice's not. */
    snprintf(body, sizeof body, "channel=C1&ts=%s&text=hello%%20again", ts);
    CHECK(api_call("POST", "chat.update", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"ok\":true") && strstr(resp, "\"text\":\"hello again\""));
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE id=%llu AND CAST(body AS TEXT)='hello again';", (unsigned long long)m1);
    CHECK(mcp_scalar(db, q) == 1);
    uint64_t am = sc_post(&a, OCD_DEFAULT_CHANNEL, "alice-says", 0x71);
    CHECK(am != 0);
    char ats[OCD_WEBAPI_TS_MAX];
    api_ts_of(db, am, ats);
    snprintf(body, sizeof body, "channel=C1&ts=%s&text=mine-now", ats);
    CHECK(api_call("POST", "chat.update", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"cant_update_message\"") != NULL);
    snprintf(body, sizeof body, "channel=C1&ts=%s", ats);
    CHECK(api_call("POST", "chat.delete", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"cant_delete_message\"") != NULL);
    snprintf(body, sizeof body, "channel=C1&ts=%s", ts2);
    CHECK(api_call("POST", "chat.delete", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"ok\":true") != NULL);
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='just-once' AND deleted_at_ms IS NULL;") == 0);

    /* Scheduled, listed, cancelled. */
    snprintf(body, sizeof body, "channel=C1&text=later&post_at=%llu", (unsigned long long)(ocs_clock_wall_s() + 3600));
    CHECK(api_call("POST", "chat.scheduleMessage", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    char sid[32];
    api_str(resp, "scheduled_message_id", sid, sizeof sid);
    CHECK(sid[0] == 'Q');
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM scheduled_messages WHERE CAST(body AS TEXT)='later';") == 1);
    CHECK(api_call("POST", "chat.scheduleMessage", tok, API_FORM, "channel=C1&text=past&post_at=1000", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"time_in_past\"") != NULL);
    snprintf(body, sizeof body, "channel=C1&scheduled_message_id=%s", sid);
    CHECK(api_call("POST", "chat.deleteScheduledMessage", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":true}") != NULL);
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM scheduled_messages WHERE CAST(body AS TEXT)='later';") == 0);
    CHECK(api_call("POST", "chat.deleteScheduledMessage", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"invalid_scheduled_message_id\"") != NULL);

    /* Reactions and pins on alice's message, each once. */
    snprintf(body, sizeof body, "channel=C1&timestamp=%s&name=thumbsup", ats);
    CHECK(api_call("POST", "reactions.add", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":true}") != NULL);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM reactions WHERE message_id=%llu AND user_id=%llu AND emoji='thumbsup';",
             (unsigned long long)am, (unsigned long long)agent);
    CHECK(mcp_scalar(db, q) == 1);
    CHECK(api_call("POST", "reactions.add", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"already_reacted\"") != NULL);
    CHECK(api_call("POST", "reactions.remove", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":true}") != NULL && mcp_scalar(db, q) == 0);
    CHECK(api_call("POST", "reactions.remove", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"no_reaction\"") != NULL);
    snprintf(body, sizeof body, "channel=C1&timestamp=%s", ats);
    CHECK(api_call("POST", "pins.add", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":true}") != NULL);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM pins WHERE message_id=%llu;", (unsigned long long)am);
    CHECK(mcp_scalar(db, q) == 1);
    CHECK(api_call("POST", "pins.add", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"already_pinned\"") != NULL);
    CHECK(api_call("POST", "pins.remove", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":true}") != NULL && mcp_scalar(db, q) == 0);

    /* Bookmarks are a moderator's or the channel's managers' (as on the wire). */
    CHECK(api_call("POST", "bookmarks.add", tok, API_FORM, "channel_id=C1&title=Docs&link=https%3A%2F%2Fexample.com%2F",
                   NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"permission_denied\"") != NULL);

    /* The channel: its topic and purpose by any member; renamed only by an
     * owner or admin, people put in by people only and taken out by any
     * member, as on the wire; the agent leaves a channel it was added to; and
     * marks read. */
    CHECK(api_call("POST", "conversations.setTopic", tok, API_FORM, "channel=C1&topic=launch%20week", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"topic\":{\"value\":\"launch week\"") != NULL);
    CHECK(api_call("POST", "conversations.setPurpose", tok, API_FORM, "channel=C1&purpose=all%20hands", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"purpose\":{\"value\":\"all hands\"") != NULL);
    CHECK(api_call("POST", "conversations.rename", tok, API_FORM, "channel=C1&name=renamed", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"permission_denied\"") != NULL);
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM channels WHERE id=1 AND name='renamed';") == 0);
    snprintf(body, sizeof body, "channel=C1&ts=%s", ats);
    CHECK(api_call("POST", "conversations.mark", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":true}") != NULL);
    snprintf(q, sizeof q, "SELECT message_id FROM delivery_cursors WHERE user_id=%llu AND channel_id=1;", (unsigned long long)agent);
    CHECK((uint64_t)mcp_scalar(db, q) == am);
    uint64_t side = 0;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_channel cs = { ocw_slice_str("api-side"), 0, {0}, {0} };
    CHECK(ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &cs) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    for (int k = 0; k < 8 && !side; k++) {              /* past #general's own, the topic's */
        static ocw_channel_info ci;
        if (read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) != 0 || ocw_decode_channel_info(&p, &ci) != OCW_OK) break;
        if (ci.name.len == 8 && !memcmp(ci.name.ptr, "api-side", 8)) side = ci.channel_id;
    }
    CHECK(side != 0);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_channel_member_op inv2 = { side, agent };
    CHECK(ocw_encode_invite_to_channel(&w, OCW_PROTOCOL_VERSION, &inv2) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    snprintf(body, sizeof body, "channel=C%llu&users=U%llu", (unsigned long long)side, (unsigned long long)bob);
    CHECK(api_call("POST", "conversations.invite", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"permission_denied\"") != NULL);     /* only people put people in channels */
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM channel_members WHERE channel_id=%llu AND user_id=%llu;",
             (unsigned long long)side, (unsigned long long)bob);
    CHECK(mcp_scalar(db, q) == 0);
    snprintf(body, sizeof body, "channel=C1&users=U%llu", (unsigned long long)bob);
    CHECK(api_call("POST", "conversations.invite", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"already_in_channel\"") != NULL);
    snprintf(body, sizeof body, "channel=C1&user=U%llu", (unsigned long long)bob);
    CHECK(api_call("POST", "conversations.kick", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":true}") != NULL);                          /* any member's, as on the wire */
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM channel_members WHERE channel_id=1 AND user_id=%llu;", (unsigned long long)bob);
    CHECK(mcp_scalar(db, q) == 0);
    CHECK(api_call("POST", "conversations.kick", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"not_in_channel\"") != NULL);
    snprintf(body, sizeof body, "channel=C%llu", (unsigned long long)side);
    CHECK(api_call("POST", "conversations.leave", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":true}") != NULL);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM channel_members WHERE channel_id=%llu AND user_id=%llu;",
             (unsigned long long)side, (unsigned long long)agent);
    CHECK(mcp_scalar(db, q) == 0);
    CHECK(api_call("POST", "conversations.leave", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"channel_not_found\"") != NULL);

    /* Groups: managed by owners and admins (REQ-307), so refused to the agent
     * as a member; as an admin, made, its people set, disabled -- no longer
     * mentionable -- and enabled again. */
    CHECK(api_call("POST", "usergroups.create", tok, API_FORM, "name=Oncall&handle=oncall", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"error\":\"permission_denied\"") != NULL);
    snprintf(q, sizeof q, "UPDATE users SET role='admin' WHERE id=%llu;", (unsigned long long)agent);
    CHECK(sqlite3_exec(db, q, NULL, NULL, NULL) == SQLITE_OK);
    CHECK(api_call("POST", "usergroups.create", tok, API_FORM, "name=Oncall&handle=oncall", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"ok\":true,\"usergroup\":{\"id\":\"S") && strstr(resp, "\"handle\":\"oncall\""));
    char sg[32];
    api_str(resp, "id", sg, sizeof sg);
    /* A webhook told of its people changing: one event for each update, as Slack's. */
    snprintf(q, sizeof q, "INSERT INTO outgoing_webhooks(url,events,secret_sealed,created_by,created_at_ms)"
                          " VALUES('https://hooks.example/in','subteam_members_changed',x'00',%llu,1);", (unsigned long long)alice);
    CHECK(sqlite3_exec(db, q, NULL, NULL, NULL) == SQLITE_OK);
    snprintf(body, sizeof body, "usergroup=%s&users=U%llu,U%llu", sg, (unsigned long long)alice, (unsigned long long)bob);
    CHECK(api_call("POST", "usergroups.users.update", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"user_count\":2") != NULL);
    snprintf(body, sizeof body, "usergroup=%s&users=U%llu", sg, (unsigned long long)bob);
    CHECK(api_call("POST", "usergroups.users.update", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    snprintf(want, sizeof want, "\"users\":[\"U%llu\"]", (unsigned long long)bob);
    CHECK(strstr(resp, "\"user_count\":1") && strstr(resp, want));
    /* Bob out and Alice in, in one update: one event naming both. */
    snprintf(body, sizeof body, "usergroup=%s&users=U%llu", sg, (unsigned long long)alice);
    CHECK(api_call("POST", "usergroups.users.update", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    snprintf(want, sizeof want, "\"users\":[\"U%llu\"]", (unsigned long long)alice);
    CHECK(strstr(resp, "\"user_count\":1") && strstr(resp, want));
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM webhook_deliveries WHERE instr(payload,'\"type\":\"subteam_members_changed\"')>0;") == 3);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM webhook_deliveries WHERE instr(payload,"
                          "'\"added_users\":[\"U%llu\"],\"added_users_count\":\"1\",\"removed_users\":[\"U%llu\"],\"removed_users_count\":\"1\"')>0;",
             (unsigned long long)alice, (unsigned long long)bob);
    CHECK(mcp_scalar(db, q) == 1);
    snprintf(body, sizeof body, "usergroup=%s&description=pager", sg);
    CHECK(api_call("POST", "usergroups.update", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"description\":\"pager\"") && strstr(resp, "\"handle\":\"oncall\""));
    snprintf(body, sizeof body, "usergroup=%s", sg);
    CHECK(api_call("POST", "usergroups.disable", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"ok\":true") && !strstr(resp, "\"date_delete\":0"));
    CHECK(api_call("POST", "chat.postMessage", tok, API_FORM, "channel=C1&text=paging%20%40oncall", NULL, resp, sizeof resp) == 200);
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM mentions WHERE group_id IS NOT NULL;") == 0);
    CHECK(api_call("POST", "usergroups.enable", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"date_delete\":0") != NULL);
    CHECK(api_call("POST", "chat.postMessage", tok, API_FORM, "channel=C1&text=paging%20%40oncall%20again", NULL, resp, sizeof resp) == 200);
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM mentions WHERE group_id IS NOT NULL;") == 1);

    /* As an admin: bookmarks added, edited, removed. */
    CHECK(api_call("POST", "bookmarks.add", tok, API_FORM, "channel_id=C1&title=Docs&type=link&link=https%3A%2F%2Fexample.com%2F",
                   NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"ok\":true,\"bookmark\":{\"id\":\"Bk") && strstr(resp, "\"title\":\"Docs\""));
    char bk[32];
    api_str(resp, "id", bk, sizeof bk);
    snprintf(body, sizeof body, "channel_id=C1&bookmark_id=%s&title=Handbook", bk);
    CHECK(api_call("POST", "bookmarks.edit", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"title\":\"Handbook\"") && strstr(resp, "\"link\":\"https://example.com/\""));
    CHECK(api_call("POST", "bookmarks.remove", tok, API_FORM, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":true}") != NULL);
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM channel_bookmarks WHERE channel_id=1;") == 0);

    /* Every call one audit row: what was posted named by its id, never its text. */
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE action='api.chat.postMessage' AND outcome=1"
                         " AND detail LIKE '% message=%';") == 6);
    CHECK(mcp_scalar(db, "SELECT COUNT(*) FROM audit_log WHERE action LIKE 'api.%' AND (detail LIKE '%hello%'"
                         " OR detail LIKE '%once%' OR detail LIKE '%paging%' OR target LIKE '%hello%');") == 0);

    /* An encrypted conversation is never reached, even one the agent were in:
     * not listed, not read, not posted to. */
    char seer[96];
    api_token(&a, &agent, "seer", "channels:read groups:read channels:history groups:history chat:write", seer, sizeof seer, NULL);
    snprintf(q, sizeof q, "INSERT INTO channels(id,kind,is_public,created_at_ms,dm_key,e2e) VALUES(9301,'dm',0,1,'e2e-api',1);"
             "INSERT INTO channel_members(channel_id,user_id,joined_at_ms) VALUES(9301,%llu,1),(9301,%llu,1);",
             (unsigned long long)alice, (unsigned long long)agent);
    CHECK(sqlite3_exec(db, q, NULL, NULL, NULL) == SQLITE_OK);
    CHECK(api_call("POST", "conversations.list", seer, API_FORM, "types=public_channel,private_channel", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"ok\":true") && !strstr(resp, "C9301"));
    CHECK(api_call("POST", "conversations.history", seer, API_FORM, "channel=C9301", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":false,\"error\":\"channel_not_found\"}") != NULL);
    CHECK(api_call("POST", "chat.postMessage", seer, API_FORM, "channel=C9301&text=x", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":false,\"error\":\"channel_not_found\"}") != NULL);

    /* Taken out of #general by alice: its next call there finds nothing. */
    CHECK(api_call("POST", "conversations.history", seer, API_FORM, "channel=C1&limit=1", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"ok\":true") != NULL);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_channel_member_op rm = { OCD_DEFAULT_CHANNEL, agent };
    CHECK(ocw_encode_remove_from_channel(&w, OCW_PROTOCOL_VERSION, &rm) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    CHECK(api_call("POST", "conversations.history", seer, API_FORM, "channel=C1&limit=1", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":false,\"error\":\"channel_not_found\"}") != NULL);
    CHECK(api_call("POST", "chat.postMessage", seer, API_FORM, "channel=C1&text=still%20here%3F", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":false,\"error\":\"channel_not_found\"}") != NULL);

    sqlite3_close(db);
    client_close(&a);
    db_unlink("itest_api_writes.db");
    own_end(&own);
}

/* An upload to the address files.getUploadURLExternal gave: the head, then the
 * body in pieces of `piece`, each run before the next is sent, as a client
 * streams one. `declared` is the Content-Length sent. The status, and the
 * response in `resp`. */
static int api_upload(const char *path, const uint8_t *data, size_t len, size_t declared, size_t piece, char *resp,
                      size_t cap) {
    client h;
    if (http_seam_open(&h) != 0) return -1;
    char head[400];
    int hl = snprintf(head, sizeof head, "POST %s HTTP/1.1\r\nHost: x\r\nContent-Type: application/octet-stream\r\n"
                      "Content-Length: %zu\r\nConnection: close\r\n\r\n", path, declared);
    int st = -1;
    resp[0] = '\0';
    if (send_frame(&h, (const uint8_t *)head, (size_t)hl) == 0) {
        for (size_t o = 0; o < len; o += piece) {
            size_t n = len - o < piece ? len - o : piece;
            if (send_frame(&h, data + o, n) != 0) break;
            seam_work(g_d);
        }
        seam_work(g_d);
        http_read_response(&h, resp, cap);
        if (strncmp(resp, "HTTP/1.1 ", 9) == 0) st = atoi(resp + 9);
    }
    client_close(&h);
    return st;
}

/* The path of an upload address the API gave, from its answer. */
static void api_upload_path(const char *resp, char *out, size_t cap) {
    char url[400];
    api_str(resp, "upload_url", url, sizeof url);
    const char *p = strstr(url, OCD_WEBAPI_UPLOAD_PATH);
    snprintf(out, cap, "%s", p ? p : "/nowhere");
}

/* A file fetched with `token`: the status; its body in `body` (its length in *blen). */
static int api_download(const char *file, const char *token, uint8_t *body, size_t cap, size_t *blen) {
    static char resp[1u << 21];
    char path[64];
    snprintf(path, sizeof path, "file/%s", file);
    int st = api_call("GET", path, token, NULL, NULL, NULL, resp, sizeof resp);
    *blen = 0;
    const char *b = strstr(resp, "\r\n\r\n");
    if (b) {
        b += 4;
        size_t n = 0;
        const uint8_t *all = NULL;
        (void)all;
        /* The body may hold NULs: its length is the Content-Length. */
        const char *cl = strstr(resp, "Content-Length: ");
        n = cl ? (size_t)strtoull(cl + 16, NULL, 10) : strlen(b);
        if (n > cap) n = cap;
        memcpy(body, b, n);
        *blen = n;
    }
    return st;
}

/* Files over the API (API.md §9): an upload's address, given once and good
 * once, its bytes streamed in pieces through the attachment path and held to
 * the length given; shared into a channel as the agent's message, seen there
 * by any agent in it and by no other, fetched whole with a token; listed;
 * deleted only by its uploader, as a client deletes the message it is on. */
static void test_api_files(void) {
    daemon_t own;
    CHECK(own_begin(&own, "itest_api_files.db") == 0);
    if (!own.dbw) return;
    uint64_t alice = ocd_dbwriter_register_local(own.dbw, "alice", "pw-alice", OCW_ROLE_OWNER, PW_KIB);
    CHECK(alice != 0);
    static char resp[1u << 21];
    static uint8_t data[3u * OCW_ATTACH_CHUNK_SIZE + 17], got[sizeof data + 16];
    for (size_t i = 0; i < sizeof data; i++) data[i] = (uint8_t)(i * 13 + (i >> 8));
    client a;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    uint64_t agent = 0, other = 0, out = 0;
    char tok[96], otok[96], ro[96], outtok[96], path[200], fid[32], q[300];
    api_token(&a, &agent, "Files", "files:write files:read chat:write", tok, sizeof tok, NULL);
    api_token(&a, &other, "Reader", "files:read files:write", otok, sizeof otok, NULL);
    api_token(&a, &other, "noscope", "channels:read", ro, sizeof ro, NULL);
    api_token(&a, &out, "Outsider", "files:read", outtok, sizeof outtok, NULL);
    ocw_header hdr; ocw_rbuf p; uint8_t buf[512]; ocw_wbuf w;
    for (int i = 0; i < 2; i++) {
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_channel_member_op inv = { OCD_DEFAULT_CHANNEL, i ? other : agent };
        CHECK(ocw_encode_invite_to_channel(&w, OCW_PROTOCOL_VERSION, &inv) == OCW_OK && send_frame(&a, buf, w.len) == 0);
        CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    }

    /* An address: an upload of a length, held to the attachment limits. */
    CHECK(api_call("POST", "files.getUploadURLExternal", tok, API_FORM, "filename=notes.txt", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":false,\"error\":\"invalid_arguments\"}") != NULL);
    snprintf(q, sizeof q, "filename=big.bin&length=%llu", (unsigned long long)OCW_MAX_ATTACHMENT_SIZE + 1);
    CHECK(api_call("POST", "files.getUploadURLExternal", tok, API_FORM, q, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":false,\"error\":\"file_too_large\"}") != NULL);
    snprintf(q, sizeof q, "filename=notes.txt&length=%zu", sizeof data);
    CHECK(api_call("POST", "files.getUploadURLExternal", tok, API_FORM, q, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"ok\":true") && strstr(resp, "\"upload_url\":\"https://x" OCD_WEBAPI_UPLOAD_PATH));
    api_str(resp, "file_id", fid, sizeof fid);
    api_upload_path(resp, path, sizeof path);
    CHECK(fid[0] == 'F' && strlen(path) == sizeof OCD_WEBAPI_UPLOAD_PATH - 1 + OCD_WEBAPI_TICKET_LEN);
    uint64_t file = strtoull(fid + 1, NULL, 10);
    snprintf(q, sizeof q, "file=%s", fid);
    CHECK(api_call("POST", "files.info", tok, API_FORM, q, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":false,\"error\":\"file_not_found\"}") != NULL);   /* nothing sent yet */

    /* Its bytes, streamed in pieces smaller and larger than a chunk. */
    CHECK(api_upload(path, data, sizeof data, sizeof data, 40000, resp, sizeof resp) == 200);
    snprintf(q, sizeof q, "OK - %zu", sizeof data);
    CHECK(strstr(resp, q) != NULL);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM attachments WHERE id=%llu AND size=%zu AND length(sha256)=32"
             " AND mime='text/plain' AND message_id IS NULL;", (unsigned long long)file, sizeof data);
    CHECK(main_db_int(q) == 1);
    /* Good once. */
    CHECK(api_upload(path, data, 10, 10, 10, resp, sizeof resp) == 404);
    CHECK(strstr(resp, "invalid upload address") != NULL);
    /* Held to the length given. */
    CHECK(api_call("POST", "files.getUploadURLExternal", tok, API_FORM, "filename=short.txt&length=5", NULL, resp, sizeof resp) == 200);
    char path2[200];
    api_upload_path(resp, path2, sizeof path2);
    CHECK(api_upload(path2, data, 4, 4, 4, resp, sizeof resp) == 400);
    CHECK(api_upload("/api/file/upload/0123", data, 4, 4, 4, resp, sizeof resp) == 404);

    /* The agent's own, before it is shared; nobody else's. */
    snprintf(q, sizeof q, "file=%s", fid);
    CHECK(api_call("POST", "files.info", tok, API_FORM, q, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"ok\":true") && strstr(resp, "\"channels\":[]") && strstr(resp, "\"name\":\"notes.txt\""));
    CHECK(api_call("POST", "files.info", otok, API_FORM, q, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":false,\"error\":\"file_not_found\"}") != NULL);

    /* Shared into #general, with a comment: the agent's message, carrying it. */
    CHECK(api_call("POST", "files.completeUploadExternal", tok, API_FORM, "files=%5B%7B%22id%22%3A%22F999999%22%7D%5D&channel_id=C1",
                   NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":false,\"error\":\"file_not_found\"}") != NULL);
    char body[300];
    snprintf(body, sizeof body, "{\"files\":[{\"id\":\"%s\",\"title\":\"Notes\"}],\"channel_id\":\"C1\",\"initial_comment\":\"the notes\"}", fid);
    CHECK(api_call("POST", "files.completeUploadExternal", tok, API_JSON, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"ok\":true") && strstr(resp, "\"channels\":[\"C1\"]"));
    CHECK(read_type(&a, OCW_MSG_BROADCAST, &hdr, &p) == 0);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM attachments a JOIN messages m ON m.id=a.message_id WHERE a.id=%llu"
             " AND m.author_id=%llu AND m.channel_id=1 AND CAST(m.body AS TEXT)='the notes';",
             (unsigned long long)file, (unsigned long long)agent);
    CHECK(main_db_int(q) == 1);
    CHECK(api_call("POST", "files.completeUploadExternal", tok, API_JSON, body, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":false,\"error\":\"file_not_found\"}") != NULL);   /* shared once */

    /* Seen by an agent in the channel, with where to fetch it; not by one outside. */
    snprintf(q, sizeof q, "file=%s", fid);
    CHECK(api_call("POST", "files.info", otok, API_FORM, q, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"ok\":true") && strstr(resp, "\"url_private\":\"https://x" OCD_WEBAPI_FILE_PATH));
    CHECK(api_call("POST", "files.info", outtok, API_FORM, q, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":false,\"error\":\"file_not_found\"}") != NULL);
    CHECK(api_call("POST", "files.list", otok, API_FORM, "channel=C1", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, fid) && strstr(resp, "\"paging\":{\"count\":100,\"total\":1,\"page\":1,\"pages\":1}"));
    CHECK(api_call("POST", "files.list", outtok, API_FORM, "", NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"files\":[]") != NULL);

    /* Fetched whole with a token that may read files, and by no other. */
    size_t gl = 0;
    CHECK(api_download(fid, otok, got, sizeof got, &gl) == 200);
    CHECK(gl == sizeof data && memcmp(got, data, sizeof data) == 0);
    CHECK(api_download(fid, outtok, got, sizeof got, &gl) == 404);
    CHECK(api_download(fid, ro, got, sizeof got, &gl) == 200);
    CHECK(gl > 0 && strstr((const char *)got, "\"error\":\"missing_scope\"") != NULL);
    CHECK(api_download(fid, NULL, got, sizeof got, &gl) == 200);
    CHECK(gl > 0 && strstr((const char *)got, "\"error\":\"invalid_auth\"") != NULL);
    CHECK(api_download("F0", otok, got, sizeof got, &gl) == 404);

    /* Deleted only by its uploader: its message goes, as a client deletes it. */
    snprintf(q, sizeof q, "file=%s", fid);
    CHECK(api_call("POST", "files.delete", otok, API_FORM, q, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":false,\"error\":\"cant_delete_file\"}") != NULL);
    CHECK(api_call("POST", "files.delete", tok, API_FORM, q, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "\"ok\":true") != NULL);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE author_id=%llu AND deleted_at_ms IS NOT NULL;", (unsigned long long)agent);
    CHECK(main_db_int(q) == 1);
    snprintf(q, sizeof q, "file=%s", fid);
    CHECK(api_call("POST", "files.info", otok, API_FORM, q, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":false,\"error\":\"file_not_found\"}") != NULL);

    /* Audited, without a name, a byte or a ticket. */
    CHECK(main_db_int("SELECT COUNT(*) FROM audit_log WHERE action='api.files.upload' AND outcome=1 AND detail LIKE '%file=%';") == 1);
    CHECK(main_db_int("SELECT COUNT(*) FROM audit_log WHERE action='api.files.download' AND outcome=1;") == 1);
    CHECK(main_db_int("SELECT COUNT(*) FROM audit_log WHERE action LIKE 'api.files.%' AND (detail LIKE '%notes%'"
                      " OR detail LIKE '%upload/%');") == 0);
    client_close(&a);
    db_unlink("itest_api_files.db");
    own_end(&own);
}

/* An API post is checked as a client's is: replaced where the check replaces,
 * refused where it blocks, answered either way. */
static void test_api_dlp(void) {
    daemon_t own;
    if (dlp_up(&own, "itest_api_dlp.db", "closed", "allow", 2000) != 0) { CHECK(0); return; }
    client a;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0);
    uint64_t ua = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
    uint64_t agent = 0;
    char tok[96], heard[512];
    static char resp[16384];
    api_token(&a, &agent, "Poster", "chat:write", tok, sizeof tok, NULL);
    ocw_header hdr; ocw_rbuf p; uint8_t buf[512]; ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_channel_member_op inv = { OCD_DEFAULT_CHANNEL, agent };
    CHECK(ocw_encode_invite_to_channel(&w, OCW_PROTOCOL_VERSION, &inv) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
    for (int k = 0; k < 2; k++) {
        if (k) dlp_script(BLOCK_NO);
        client h;
        CHECK(http_seam_open(&h) == 0);
        const char *hb = k ? "channel=C1&text=the%20merger%20is%20on" : "channel=C1&text=my%20SSN%20is%20" DLP_SSN;
        char req[1024];
        int rn = snprintf(req, sizeof req, "POST /api/chat.postMessage HTTP/1.1\r\nHost: x\r\nContent-Type: " API_FORM "\r\n"
                          "Authorization: Bearer %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s", tok, strlen(hb), hb);
        CHECK(send_frame(&h, (const uint8_t *)req, (size_t)rn) == 0);
        if (!k) {
            CHECK(dlp_heard(&a, heard, sizeof heard) != 0 && !strcmp(heard, "my SSN is [redacted SSN]"));
            CHECK(dlp_asked("\"event\":\"send\""));
        }
        seam_work(g_d);                                 /* its verdict */
        http_read_response(&h, resp, sizeof resp);
        client_close(&h);
        if (!k) CHECK(strstr(resp, "\"ok\":true") && strstr(resp, "[redacted SSN]") && !strstr(resp, DLP_SSN));
        else CHECK(strstr(resp, "{\"ok\":false,\"error\":\"content_blocked\",\"reason\":\"that is not allowed here\"}") != NULL);
    }
    CHECK(main_db_int("SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT) LIKE '%merger%';") == 0);
    CHECK(main_db_int("SELECT COUNT(*) FROM audit_log WHERE action='api.chat.postMessage' AND outcome=0"
                      " AND detail LIKE '%error=content_blocked';") == 1);

    /* An upload is checked as a client's is, before it is kept: blocked, it
     * is refused, and its bytes go. */
    char ftok[96], path[200], fid[32], q[200];
    api_token(&a, &agent, "Files", "files:write files:read", ftok, sizeof ftok, NULL);
    CHECK(api_call("POST", "files.getUploadURLExternal", ftok, API_FORM, "filename=plan.txt&length=12", NULL, resp, sizeof resp) == 200);
    api_str(resp, "file_id", fid, sizeof fid);
    api_upload_path(resp, path, sizeof path);
    dlp_script(BLOCK_NO);
    CHECK(api_upload(path, (const uint8_t *)"the merger!!", 12, 12, 5, resp, sizeof resp) == 403);
    CHECK(strstr(resp, "content_blocked: that is not allowed here") != NULL);
    CHECK(dlp_asked("\"kind\":\"file\"") && dlp_asked("\"name\":\"plan.txt\""));
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM attachments WHERE id=%llu AND sha256 IS NULL;", (unsigned long long)strtoull(fid + 1, NULL, 10));
    CHECK(main_db_int(q) == 1);
    snprintf(q, sizeof q, "file=%s", fid);
    CHECK(api_call("POST", "files.info", ftok, API_FORM, q, NULL, resp, sizeof resp) == 200);
    CHECK(strstr(resp, "{\"ok\":false,\"error\":\"file_not_found\"}") != NULL);
    CHECK(main_db_int("SELECT COUNT(*) FROM audit_log WHERE action='api.files.upload' AND outcome=0"
                       " AND detail LIKE '%error=content_blocked';") == 1);
    client_close(&a);
    dlp_down(&own);
}

/* An agent's post over MCP is checked as a client's is: allowed as written,
 * replaced, blocked with its reason, and a failed check refused when closed
 * and posted when open. Each answer is the tool's own result. */
static void test_mcp_dlp(void) {
    for (int open = 0; open < 2; open++) {
        setenv("OPENCHIME_MCP", "on", 1);
        daemon_t own;
        if (dlp_up(&own, open ? "itest_mcp_dlp_open.db" : "itest_mcp_dlp.db", open ? "open" : "closed", "allow", 2000) != 0) {
            CHECK(0); unsetenv("OPENCHIME_MCP"); return;
        }
        client a;
        CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0);
        uint64_t ua = 0, agent = 0;
        CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0);
        char tok[96], heard[512], q[256];
        static char resp[16384];
        api_token(&a, &agent, "Poster", "chat:write", tok, sizeof tok, NULL);
        ocw_header hdr; ocw_rbuf p; uint8_t buf[512]; ocw_wbuf w;
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_channel_member_op inv = { OCD_DEFAULT_CHANNEL, agent };
        CHECK(ocw_encode_invite_to_channel(&w, OCW_PROTOCOL_VERSION, &inv) == OCW_OK && send_frame(&a, buf, w.len) == 0);
        CHECK(read_type(&a, OCW_MSG_CHANNEL_INFO, &hdr, &p) == 0);
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE author_id=%llu;", (unsigned long long)agent);

        /* Replaced: only the endpoint's text is posted, heard and kept. */
        if (!open) {
            CHECK(mcp_call_ex("POST", tok, "tools/call", "post",
                           "\"name\":\"post\",\"arguments\":{\"channel\":1,\"text\":\"my SSN is " DLP_SSN "\"}",
                           resp, sizeof resp, 1) == 200);
            CHECK(strstr(resp, "\"isError\":false") != NULL);
            CHECK(dlp_heard(&a, heard, sizeof heard) != 0 && !strcmp(heard, "my SSN is [redacted SSN]"));
            CHECK(dlp_asked("\"event\":\"send\""));
            CHECK(dlp_db_holds(DLP_SSN) == 0);
            CHECK(dlp_audits("dlp.replace", 1) == 1);

            /* Blocked: the reason, as a tool error, and nothing kept. */
            dlp_script(BLOCK_NO);
            CHECK(mcp_call_ex("POST", tok, "tools/call", "post",
                           "\"name\":\"post\",\"arguments\":{\"channel\":1,\"text\":\"the merger is on\"}",
                           resp, sizeof resp, 1) == 200);
            CHECK(strstr(resp, "\"isError\":true") && strstr(resp, "blocked: that is not allowed here"));
            CHECK(main_db_int("SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT) LIKE '%merger%';") == 0);
            CHECK(dlp_audits("dlp.block", 0) == 1);
            CHECK(main_db_int(q) == 1);
        }

        /* The check fails, and again on its retry: refused when closed, posted when open. */
        dlpe_script f = { .status = 500, .body = "oops" };
        dlpe_script_add(&g_dlpe, f);
        dlpe_script_add(&g_dlpe, f);
        CHECK(mcp_call_ex("POST", tok, "tools/call", "post",
                       "\"name\":\"post\",\"arguments\":{\"channel\":1,\"text\":\"the plan for monday\"}",
                       resp, sizeof resp, 1) == 200);
        if (open) {
            CHECK(strstr(resp, "\"isError\":false") != NULL);
            CHECK(dlp_heard(&a, heard, sizeof heard) != 0 && !strcmp(heard, "the plan for monday"));
            CHECK(main_db_int(q) == 1);
        } else {
            CHECK(strstr(resp, "\"isError\":true") && strstr(resp, "content checking is unavailable, try again"));
            CHECK(main_db_int("SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='the plan for monday';") == 0);
            CHECK(main_db_int(q) == 1);
        }
        CHECK(dlp_audits("dlp.failure", open) == 1);
        client_close(&a);
        dlp_down(&own);
        unsetenv("OPENCHIME_MCP");
    }
}

/* Every way someone's words are stored, each allowed, replaced and blocked. */
/* A replaced text's links are what is previewed: the replacement's page is
 * fetched, stored and sent on, and the original's is never asked for. A push
 * carries nothing of a message (it is contentless, AUTH.md §3.6), so what
 * it takes from one is whom it notifies: the mentions, which test_dlp_paths
 * shows come from the replacement. The unfurler is stepped here, its fetch
 * answered by the outgoing-request hook once the endpoint has spoken. */
static void test_dlp_unfurl(void) {
    daemon_t own;
    if (dlp_up(&own, "itest_dlp_unfurl.db", "closed", "allow", 2000) != 0) { CHECK(0); return; }
    ocd_unfurler *u = ocd_unfurler_new(g_d->dbw);
    CHECK(u != NULL);
    ocd_netloop_set_unfurler(u);
    client a, b;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && seam_open(&b) == 0 && do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0 && do_auth(&b, "bob", "pw-bob", &ub) == 0);
    const uint64_t ch = OCD_DEFAULT_CHANNEL;
    char heard[512], q[256];
    uint16_t code = 0;
    dlp_script("{\"version\":1,\"verdict\":\"replace\",\"text\":\"the plan: http://kept.test/kept\"}");
    CHECK(dlp_send(&a, ch, 0, "the plan: http://original.test/secret", 0x51) == 0);
    uint64_t m = dlp_answer(&a, &code, NULL, 0, NULL, NULL);
    CHECK(m != 0 && dlp_heard(&b, heard, sizeof heard) == m && !strcmp(heard, "the plan: http://kept.test/kept"));
    static fake_http web;
    fake_http_answer page = { 200, "Content-Type: text/html\r\n", "<html><head><title>The kept page</title></head><body>x</body></html>" };
    fake_http_install(&web, &page, 1, (fake_http_answer){ 0, NULL, NULL });
    CHECK(ocd_unfurler_step(u) == 1);
    fake_http_remove();
    seam_work(g_d);
    CHECK(web.seen == 1 && !strcmp(web.url[0], "http://kept.test/kept"));
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM unfurls WHERE message_id=%llu AND url='http://kept.test/kept' AND title='The kept page';",
             (unsigned long long)m);
    CHECK(main_db_int(q) == 1 && main_db_int("SELECT COUNT(*) FROM unfurls WHERE url LIKE '%original%';") == 0);
    ocw_header hdr; ocw_rbuf p; ocw_unfurl uf;
    CHECK(read_type(&b, OCW_MSG_UNFURL, &hdr, &p) == 0 && ocw_decode_unfurl(&p, &uf) == OCW_OK && uf.message_id == m &&
          uf.url.len == 21 && !memcmp(uf.url.ptr, "http://kept.test/kept", 21));
    client_close(&a);
    client_close(&b);
    ocd_netloop_set_unfurler(NULL);
    ocd_unfurler_stop(u);
    dlp_down(&own);
}

static void test_dlp_paths(void) {
    daemon_t own;
    setenv("OPENCHIME_WIDGET", "on", 1);
    setenv("OPENCHIME_WIDGET_ORIGINS", "https://dlp-shop.test", 1);
    setenv("OPENCHIME_WIDGET_CHANNEL", "general", 1);
    if (dlp_up(&own, "itest_dlp_paths.db", "closed", "allow", 2000) != 0) { CHECK(0); return; }
    client a, b;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && seam_open(&b) == 0 && do_handshake(&b) == 0);
    uint64_t ua = 0, ub = 0;
    CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0 && do_auth(&b, "bob", "pw-bob", &ub) == 0);
    const uint64_t ch = OCD_DEFAULT_CHANNEL;
    char heard[2048], msg[512], q[512];
    uint16_t code = 0;
    uint8_t ctx[32]; size_t ctxlen = 0;
    ocw_header hdr; ocw_rbuf p; uint8_t buf[2048]; ocw_wbuf w;

    /* A send allowed: as written, everywhere; asked about once, as the contract says. */
    CHECK(dlp_send(&a, ch, 0, "lunch at noon?", 0x01) == 0);
    uint64_t m1 = dlp_answer(&a, &code, NULL, 0, NULL, NULL);
    CHECK(m1 != 0 && dlp_heard(&b, heard, sizeof heard) == m1 && !strcmp(heard, "lunch at noon?"));
    CHECK(dlpe_requests(&g_dlpe) == 1 && dlp_asked("\"event\":\"send\"") && dlp_asked("\"text\":\"lunch at noon?\"") &&
          dlp_asked("\"kind\":\"public\"") && dlp_asked("\"workspace\":"));

    /* Replaced: the endpoint's text is the message, its mention is bob's, and
     * the original is in no table, no frame and no index. */
    CHECK(dlp_send(&a, ch, 0, "my SSN is " DLP_SSN ", @bob", 0x02) == 0);
    uint64_t m2 = dlp_answer(&a, &code, NULL, 0, NULL, NULL);
    CHECK(m2 != 0 && dlp_heard(&b, heard, sizeof heard) == m2 && !strcmp(heard, "my SSN is [redacted SSN], @bob"));
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM mentions WHERE message_id=%llu AND user_id=%llu;",
             (unsigned long long)m2, (unsigned long long)ub);
    CHECK(main_db_int(q) == 1);
    CHECK(main_db_int("SELECT COUNT(*) FROM messages_fts WHERE messages_fts MATCH '\"6789\"';") == 0);
    CHECK(main_db_int("SELECT COUNT(*) FROM messages_fts WHERE messages_fts MATCH 'redacted';") == 1);
    CHECK(dlp_db_holds(DLP_SSN) == 0);
    CHECK(dlp_audits("dlp.replace", 1) == 1);

    /* Blocked: the sender told why, with its token; nothing stored, nothing sent on. */
    dlp_script(BLOCK_NO);
    CHECK(dlp_send(&a, ch, 0, "the merger is on", 0x03) == 0);
    CHECK(dlp_answer(&a, &code, msg, sizeof msg, ctx, &ctxlen) == 0 && code == OCW_ERR_DLP_BLOCKED);
    CHECK(!strcmp(msg, "that is not allowed here") && ctxlen == OCW_IDEM_SIZE && ctx[0] == 0x03);
    CHECK(main_db_int("SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT) LIKE '%merger%';") == 0);
    CHECK(dlp_audits("dlp.block", 0) == 1);
    CHECK(dlp_send(&a, ch, 0, "never mind", 0x04) == 0);
    CHECK(dlp_answer(&a, &code, NULL, 0, NULL, NULL) != 0);
    CHECK(dlp_heard(&b, heard, sizeof heard) && !strcmp(heard, "never mind"));    /* the blocked one never reached bob */

    /* A reply: its thread named, replaced the same way. */
    CHECK(dlp_send(&a, ch, m1, "reply " DLP_SSN, 0x05) == 0);
    uint64_t r1 = dlp_answer(&a, &code, NULL, 0, NULL, NULL);
    CHECK(r1 != 0 && dlp_asked("\"thread_root\":"));
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE id=%llu AND parent_id=%llu AND CAST(body AS TEXT)='reply [redacted SSN]';",
             (unsigned long long)r1, (unsigned long long)m1);
    CHECK(main_db_int(q) == 1);
    dlp_script(BLOCK_NO);
    CHECK(dlp_send(&a, ch, m1, "blocked reply", 0x06) == 0);
    CHECK(dlp_answer(&a, &code, NULL, 0, NULL, NULL) == 0 && code == OCW_ERR_DLP_BLOCKED);

    /* An edit: the new body replaced; blocked, the old body stays. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_edit e = { ch, m1, ocw_slice_str("edited " DLP_SSN) };
    CHECK(ocw_encode_edit(&w, OCW_PROTOCOL_VERSION, &e) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_MSG_EDITED, &hdr, &p) == 0);
    { ocw_msg_edited me; CHECK(ocw_decode_msg_edited(&p, &me) == OCW_OK && me.body.len == 21 && !memcmp(me.body.ptr, "edited [redacted SSN]", 21)); }
    CHECK(dlp_asked("\"event\":\"edit\""));
    dlp_script(BLOCK_NO);
    ocw_edit e2 = { ch, m1, ocw_slice_str("edited again") };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_edit(&w, OCW_PROTOCOL_VERSION, &e2) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_error(&a, &code) == 0 && code == OCW_ERR_DLP_BLOCKED);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE id=%llu AND CAST(body AS TEXT) LIKE 'edited [redacted SSN]%%';", (unsigned long long)m1);
    CHECK(main_db_int(q) == 1);

    /* A poll: its question and its options scanned together. */
    ocw_post_poll pp; memset(&pp, 0, sizeof pp);
    pp.channel_id = ch; memset(pp.idem, 0x07, sizeof pp.idem);
    pp.question = ocw_slice_str("Whose SSN is " DLP_SSN "?"); pp.n_options = 2;
    pp.options[0] = ocw_slice_str(DLP_SSN " is mine"); pp.options[1] = ocw_slice_str("not mine");
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_post_poll(&w, OCW_PROTOCOL_VERSION, &pp) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    uint64_t poll = dlp_answer(&a, &code, NULL, 0, NULL, NULL);
    CHECK(poll != 0);
    CHECK(dlp_heard(&b, heard, sizeof heard) == poll && !strcmp(heard, "Whose SSN is [redacted SSN]?"));
    CHECK(read_type(&b, OCW_MSG_POLL, &hdr, &p) == 0);
    { static ocw_poll_msg pm; CHECK(ocw_decode_poll(&p, &pm) == OCW_OK && pm.n_options == 2 &&
        pm.options[0].label.len == 22 && !memcmp(pm.options[0].label.ptr, "[redacted SSN] is mine", 22)); }
    /* ...and its options edited. */
    ocw_edit_poll ep; memset(&ep, 0, sizeof ep);
    ep.channel_id = ch; ep.message_id = poll; ep.n_options = 2;
    ep.options[0] = ocw_slice_str("yes"); ep.options[1] = ocw_slice_str("no, " DLP_SSN);
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_edit_poll(&w, OCW_PROTOCOL_VERSION, &ep) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&b, OCW_MSG_POLL, &hdr, &p) == 0);
    { static ocw_poll_msg pm; CHECK(ocw_decode_poll(&p, &pm) == OCW_OK && pm.n_options == 2 &&
        pm.options[1].label.len == 18 && !memcmp(pm.options[1].label.ptr, "no, [redacted SSN]", 18)); }
    CHECK(dlp_asked("\"text\":\"\"") && dlp_asked("\"event\":\"edit\""));
    /* Blocked, a poll is not posted, and an edit leaves its options as they were. */
    dlp_script(BLOCK_NO);
    memset(pp.idem, 0x17, sizeof pp.idem);
    pp.question = ocw_slice_str("Which merger?"); pp.options[0] = ocw_slice_str("ours"); pp.options[1] = ocw_slice_str("theirs");
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_post_poll(&w, OCW_PROTOCOL_VERSION, &pp) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(dlp_answer(&a, &code, NULL, 0, NULL, NULL) == 0 && code == OCW_ERR_DLP_BLOCKED);
    CHECK(main_db_int("SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT) LIKE '%merger%';") == 0);
    dlp_script(BLOCK_NO);
    ep.options[0] = ocw_slice_str("ours"); ep.options[1] = ocw_slice_str("theirs");
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_edit_poll(&w, OCW_PROTOCOL_VERSION, &ep) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_error(&a, &code) == 0 && code == OCW_ERR_DLP_BLOCKED);
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM poll_options WHERE message_id=%llu AND label IN ('yes','no, [redacted SSN]');", (unsigned long long)poll);
    CHECK(main_db_int(q) == 2 && main_db_int("SELECT COUNT(*) FROM poll_options WHERE label='theirs';") == 0);
    CHECK(dlp_audits("dlp.block", 0) == 5);

    /* A to-do list's task and its title. */
    CHECK(dlp_send(&a, ch, 0, "/todo Payroll\n- Check the forms", 0x08) == 0);
    uint64_t list = dlp_answer(&a, &code, NULL, 0, NULL, NULL);
    CHECK(list != 0 && dlp_heard(&b, heard, sizeof heard) == list);
    ocw_todo_add ta = { ch, list, ocw_slice_str("File " DLP_SSN), ocw_slice_str("for " DLP_SSN " too") };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_todo_add(&w, OCW_PROTOCOL_VERSION, &ta) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(dlp_asked("\"extra_text\":[\"for " DLP_SSN " too\"]"));
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM todo_tasks WHERE message_id=%llu AND name='File [redacted SSN]' AND "
                          "description='for [redacted SSN] too';", (unsigned long long)list);
    CHECK(main_db_int(q) == 1);
    ocw_todo_rename tr = { ch, list, ocw_slice_str("Payroll " DLP_SSN) };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_todo_rename(&w, OCW_PROTOCOL_VERSION, &tr) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(dlp_asked("\"text\":\"Payroll " DLP_SSN "\""));
    CHECK(dlp_db_holds(DLP_SSN) == 0);
    /* Blocked, a task is not added, and the title stays. */
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM todo_tasks WHERE message_id=%llu;", (unsigned long long)list);
    int tasks = main_db_int(q);
    dlp_script(BLOCK_NO);
    ocw_todo_add tb = { ch, list, ocw_slice_str("Wire the merger money"), ocw_slice_str("") };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_todo_add(&w, OCW_PROTOCOL_VERSION, &tb) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_error(&a, &code) == 0 && code == OCW_ERR_DLP_BLOCKED);
    dlp_script(BLOCK_NO);
    ocw_todo_rename tr2 = { ch, list, ocw_slice_str("Merger") };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_todo_rename(&w, OCW_PROTOCOL_VERSION, &tr2) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_error(&a, &code) == 0 && code == OCW_ERR_DLP_BLOCKED);
    CHECK(tasks > 0 && main_db_int(q) == tasks && main_db_int("SELECT COUNT(*) FROM todo_tasks WHERE name LIKE '%merger%';") == 0);
    CHECK(main_db_int("SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT) LIKE '%Merger%';") == 0);

    /* A scheduled message: scanned when scheduled and when changed, as that is
     * when its text is stored. */
    ocw_schedule_message sm = { ch, 0, OC_TEST_WALL_MS + 3600000ull, ocw_slice_str("later: " DLP_SSN) };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_schedule_message(&w, OCW_PROTOCOL_VERSION, &sm) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_SCHEDULED, &hdr, &p) == 0);
    CHECK(dlp_asked("\"event\":\"schedule\""));
    CHECK(main_db_int("SELECT COUNT(*) FROM scheduled_messages WHERE body='later: [redacted SSN]';") == 1);
    int sid = main_db_int("SELECT id FROM scheduled_messages WHERE body='later: [redacted SSN]';");
    ocw_update_scheduled us = { (uint64_t)sid, OC_TEST_WALL_MS + 7200000ull, ocw_slice_str("even later: " DLP_SSN) };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_update_scheduled(&w, OCW_PROTOCOL_VERSION, &us) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_SCHEDULED, &hdr, &p) == 0);
    CHECK(main_db_int("SELECT COUNT(*) FROM scheduled_messages WHERE body='even later: [redacted SSN]';") == 1);
    dlp_script(BLOCK_NO);
    ocw_schedule_message sm2 = { ch, 0, OC_TEST_WALL_MS + 3600000ull, ocw_slice_str("never stored") };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_schedule_message(&w, OCW_PROTOCOL_VERSION, &sm2) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_error(&a, &code) == 0 && code == OCW_ERR_DLP_BLOCKED);
    CHECK(main_db_int("SELECT COUNT(*) FROM scheduled_messages WHERE body='never stored';") == 0);

    /* A webhook's post: its channel and label from its token; blocked, 403 and why. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_webhook cw = { ch, ocw_slice_str("ci") };
    CHECK(ocw_encode_create_webhook(&w, OCW_PROTOCOL_VERSION, &cw) == OCW_OK && send_frame(&a, buf, w.len) == 0);
    CHECK(read_type(&a, OCW_MSG_WEBHOOK_INFO, &hdr, &p) == 0);
    ocw_webhook_info wi; CHECK(ocw_decode_webhook_info(&p, &wi) == OCW_OK && wi.token.len == 64);
    char hex[65]; memcpy(hex, wi.token.ptr, 64); hex[64] = '\0';
    for (int k = 0; k < 2; k++) {
        if (k) dlp_script(BLOCK_NO);
        client h;
        CHECK(http_seam_open(&h) == 0);
        const char *hb = k ? "{\"text\":\"the deploy key\"}" : "{\"text\":\"build for " DLP_SSN "\"}";
        char req[512], resp[512];
        int rn = snprintf(req, sizeof req, "POST /webhook/%s HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
                          "Content-Length: %zu\r\nConnection: close\r\n\r\n%s", hex, strlen(hb), hb);
        CHECK(send_frame(&h, (const uint8_t *)req, (size_t)rn) == 0);
        if (!k) {
            CHECK(dlp_heard(&b, heard, sizeof heard) && !strcmp(heard, "build for [redacted SSN]"));
            CHECK(dlp_asked("\"event\":\"webhook\"") && dlp_asked("\"name\":\"ci\""));
        }
        seam_work(g_d);                                 /* its verdict */
        http_read_response(&h, resp, sizeof resp);
        CHECK(!strncmp(resp, k ? "HTTP/1.1 403" : "HTTP/1.1 200", 12));
        if (k) CHECK(strstr(resp, "blocked: that is not allowed here") != NULL);
        if (strncmp(resp, k ? "HTTP/1.1 403" : "HTTP/1.1 200", 12)) printf("    webhook answered: %.200s\n", resp);
        client_close(&h);
    }
    CHECK(main_db_int("SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT) LIKE '%deploy key%';") == 0);

    /* Voice input's free talk: the words posted are the endpoint's, and the
     * speaker is told back what was posted; blocked, the segment is refused. */
    dlp_script("{\"version\":1,\"verdict\":\"replace\",\"text\":\"[spoken words removed]\"}");
    stt_send(&a, 31, OCW_STT_MODE_FREE, ch, 0, 0x31, 8000, 1, 7);
    char said[256]; uint64_t vm = 0;
    CHECK(stt_await(&a, 31, said, sizeof said, &vm, &code, NULL, 0) == 1 && vm != 0 && !strcmp(said, "[spoken words removed]"));
    CHECK(dlp_heard(&b, heard, sizeof heard) == vm && !strcmp(heard, "[spoken words removed]"));
    dlp_script(BLOCK_NO);
    stt_send(&a, 32, OCW_STT_MODE_FREE, ch, 0, 0x32, 8000, 1, 8);
    CHECK(stt_await(&a, 32, NULL, 0, NULL, &code, NULL, 0) == 0 && code == OCW_ERR_DLP_BLOCKED);

    /* A call's transcript: its lines are what was said, checked before they
     * are stored; the post that tells them follows them. */
    ocw_call_part parts[32]; ocw_call_joined jd; ocw_call_transcription t; uint64_t who[8];
    uint64_t one[1] = { ub };
    const uint64_t call = start_call(&a, 0, 0xA1, one, 1, &jd, parts);
    CHECK(call != 0 && join_call(&b, call, 0xB2, &jd, parts) == 0);
    CHECK(call_transcribe(&a, call, OCW_TRANSCRIBE_START) == 0);
    CHECK(read_transcription(&a, &t, who) == 0 && t.on == 1);
    stt_send(&a, 41, OCW_STT_MODE_CALL, call, 0, 0x41, 16000, 1, 7);
    CHECK(stt_await(&a, 41, NULL, 0, NULL, NULL, NULL, 0) == 1);
    dlp_script("{\"version\":1,\"verdict\":\"replace\",\"text\":\"\",\"extra_text\":[\"[line removed]\"]}");
    CHECK(call_transcribe(&a, call, OCW_TRANSCRIBE_STOP) == 0);
    char bodies[2048] = "";
    read_broadcasts(&b, 1, bodies, sizeof bodies);
    CHECK(strstr(bodies, "alice: [line removed]") != NULL && strstr(bodies, "segment 7") == NULL);
    CHECK(dlp_asked("\"event\":\"transcript\"") && dlp_asked("\"extra_text\":[\"segment 7 at bob\"]"));
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM call_transcript_lines WHERE text='segment 7 at bob';");
    CHECK(main_db_int(q) == 0);
    /* Blocked: no line stored, and so nothing told. */
    CHECK(read_transcription(&a, &t, who) == 0 && t.on == 0);   /* the first run's end */
    CHECK(call_transcribe(&a, call, OCW_TRANSCRIBE_START) == 0);
    CHECK(read_transcription(&a, &t, who) == 0 && t.on == 1);
    stt_send(&a, 42, OCW_STT_MODE_CALL, call, 0, 0x42, 16000, 1, 9);
    CHECK(stt_await(&a, 42, NULL, 0, NULL, NULL, NULL, 0) == 1);
    dlp_script(BLOCK_NO);
    int told = main_db_int("SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT) LIKE '**Notes and transcript%';");
    CHECK(call_transcribe(&a, call, OCW_TRANSCRIBE_STOP) == 0);
    seam_work(g_d);
    CHECK(main_db_int("SELECT COUNT(*) FROM call_transcript_lines WHERE text LIKE 'segment 9%';") == 0);
    CHECK(main_db_int("SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT) LIKE '**Notes and transcript%';") == told);
    /* A third run, allowed, stores every line the call keeps: the first run's
     * as replaced, never its original, and the second's refused lines not at all. */
    CHECK(read_transcription(&a, &t, who) == 0 && t.on == 0);
    CHECK(call_transcribe(&a, call, OCW_TRANSCRIBE_START) == 0);
    CHECK(read_transcription(&a, &t, who) == 0 && t.on == 1);
    stt_send(&a, 43, OCW_STT_MODE_CALL, call, 0, 0x43, 16000, 1, 11);
    CHECK(stt_await(&a, 43, NULL, 0, NULL, NULL, NULL, 0) == 1);
    CHECK(call_transcribe(&a, call, OCW_TRANSCRIBE_STOP) == 0);
    seam_work(g_d);
    CHECK(dlp_asked("\"extra_text\":[\"segment 11 at bob\"]"));       /* the first run's line passed already */
    CHECK(main_db_int("SELECT COUNT(*) FROM call_transcript_lines WHERE text='segment 11 at bob';") == 1);
    CHECK(main_db_int("SELECT COUNT(*) FROM call_transcript_lines WHERE text='[line removed]';") == 1);
    CHECK(main_db_int("SELECT COUNT(*) FROM call_transcript_lines WHERE text LIKE 'segment 7%' OR text LIKE 'segment 9%';") == 0);
    CHECK(call_simple(&a, OCW_MSG_CALL_END, call) == 0);
    /* A widget visitor's message: scanned; the chat's opening, the widget's own words, not. */
    pass_ms(61000);                                     /* the widget's minute limits, past */
    char tok[65] = ""; uint64_t vis = 0;
    {   /* A site of its own: the suite's other site has spent its allowance under the held clock. */
        static char sr[4096];
        CHECK(wg_call("10.9.0.1", "POST", "/widget/v1/session", "https://dlp-shop.test", NULL, "{}", sr, sizeof sr) == 201);
        const char *tp = strstr(sr, "\"token\":\""), *vp = strstr(sr, "\"visitor\":");
        if (tp && vp) { snprintf(tok, sizeof tok, "%.64s", tp + 9); vis = strtoull(vp + 10, NULL, 10); }
    }
    int before = dlpe_requests(&g_dlpe);
    char resp[4096];
    int wst = wg_call("10.9.0.2", "POST", "/widget/v1/send", "https://dlp-shop.test", tok,
                      "{\"type\":\"message\",\"text\":\"my order, SSN " DLP_SSN "\"}", resp, sizeof resp);
    CHECK(wst == 202);
    if (wst != 202) printf("    widget answered %d: %.200s\n", wst, resp);
    seam_work(g_d);
    CHECK(dlpe_requests(&g_dlpe) == before + 1 && dlp_asked("\"event\":\"widget\""));
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE author_id=%llu AND CAST(body AS TEXT)='my order, SSN [redacted SSN]';",
             (unsigned long long)vis);
    CHECK(main_db_int(q) == 1);
    /* One blocked is not stored, and its visitor is told. */
    {
        static const char UP[] = "GET /widget/v1/ws HTTP/1.1\r\nHost: chat.test\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                 "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\nOrigin: https://dlp-shop.test\r\n\r\n";
        static const char BLOCKED[] = "{\"type\":\"message\",\"text\":\"not for here\"}";
        client wsc;
        char au[200];
        int an = snprintf(au, sizeof au, "{\"type\":\"auth\",\"token\":\"%s\"}", tok);
        CHECK(http_seam_open(&wsc) == 0 && send_frame(&wsc, (const uint8_t *)UP, sizeof UP - 1) == 0);
        CHECK(send_frame(&wsc, (const uint8_t *)au, (size_t)an) == 0);
        seam_work(g_d);
        dlpe_script_add(&g_dlpe, (dlpe_script){ .body = BLOCK_NO });
        CHECK(send_frame(&wsc, (const uint8_t *)BLOCKED, sizeof BLOCKED - 1) == 0);
        seam_work(g_d);
        CHECK(http_read_response(&wsc, resp, sizeof resp) > 0 && strstr(resp, "{\"type\":\"error\",\"error\":\"not sent\"}\n"));
        CHECK(main_db_int("SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='not for here';") == 0);
    }

    CHECK(dlp_audits("dlp.block", 0) >= 6);
    client_close(&b);
    client_close(&a);
    dlp_down(&own);
}

/* The failure policy, every way: closed refuses and stores nothing; open posts
 * unscanned; both log and audit. A resend after a refusal is one message; a
 * connection's messages keep their order; stopping refuses what waits. */
static void test_dlp_failures(void) {
    for (int open = 0; open < 2; open++) {
        daemon_t own;
        if (dlp_up(&own, open ? "itest_dlp_open.db" : "itest_dlp_closed.db", open ? "open" : "closed", "allow", 300) != 0) {
            CHECK(0); return;
        }
        client a, b;
        CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && seam_open(&b) == 0 && do_handshake(&b) == 0);
        uint64_t ua = 0, ub = 0;
        CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0 && do_auth(&b, "bob", "pw-bob", &ub) == 0);
        const uint64_t ch = OCD_DEFAULT_CHANNEL;
        char heard[512], msg[256];
        uint16_t code = 0;
        /* Each failure, twice (the call and its retry), under this policy. */
        struct { dlpe_script s; const char *cause; } f[] = {
            { { .status = 500, .body = "oops" }, "status" },
            { { .status = 429, .body = "slow down", .headers = "Retry-After: 5\r\n" }, "status" },
            { { .body = "{\"verdict\":\"maybe\"}" }, "malformed" },
            { { .body = "{\"verdict\":\"block\"}" }, "malformed" },             /* a block with no reason is no verdict */
            { { .body = "{\"verdict\":\"replace\",\"text\":\"\"}" }, "malformed" },
            { { .body = "{\"version\":7,\"verdict\":\"allow\"}" }, "malformed" },
            { { .no_answer = 1 }, "io" },
            { { .reset = 1 }, "io" },
            { { .delay_ms = 400 }, "timeout" },
        };
        for (size_t i = 0; i < sizeof f / sizeof f[0]; i++) {
            dlpe_reset_seen(&g_dlpe);                    /* a retry not made leaves no answer behind */
            dlpe_script_add(&g_dlpe, f[i].s);
            dlpe_script_add(&g_dlpe, f[i].s);
            char body[64];
            snprintf(body, sizeof body, "message %zu", i);
            CHECK(dlp_send(&a, ch, 0, body, (uint8_t)(0x40 + i)) == 0);
            uint64_t mid = dlp_answer(&a, &code, msg, sizeof msg, NULL, NULL);
            char q[200];
            snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='%s';", body);
            if (open) {
                CHECK(mid != 0 && dlp_heard(&b, heard, sizeof heard) == mid && !strcmp(heard, body));
                CHECK(main_db_int(q) == 1);
            } else {
                CHECK(mid == 0 && code == OCW_ERR_DLP_UNAVAILABLE);
                CHECK(!strcmp(msg, "Not sent: content checking is unavailable, try again"));
                CHECK(main_db_int(q) == 0);
            }
            snprintf(q, sizeof q, "SELECT COUNT(*) FROM audit_log WHERE family=6 AND action='dlp.failure' AND outcome=%d AND "
                                  "instr(detail,'cause=%s');", open, f[i].cause);
            CHECK(main_db_int(q) >= 1);
            if (main_db_int(q) < 1) printf("    failure %zu (%s) not audited\n", i, f[i].cause);
        }
        if (!open) {
            /* A resend with the same token once the endpoint answers: one message. */
            dlpe_reset_seen(&g_dlpe);
            dlpe_script bad = { .status = 503, .body = "down" };
            dlpe_script_add(&g_dlpe, bad); dlpe_script_add(&g_dlpe, bad);
            CHECK(dlp_send(&a, ch, 0, "try me again", 0x77) == 0);
            CHECK(dlp_answer(&a, &code, NULL, 0, NULL, NULL) == 0 && code == OCW_ERR_DLP_UNAVAILABLE);
            CHECK(dlp_send(&a, ch, 0, "try me again", 0x77) == 0);
            CHECK(dlp_answer(&a, &code, NULL, 0, NULL, NULL) != 0);
            CHECK(dlp_heard(&b, heard, sizeof heard) && !strcmp(heard, "try me again"));
            CHECK(dlp_send(&a, ch, 0, "try me again", 0x77) == 0);   /* and once more: deduplicated */
            dlp_answer(&a, &code, NULL, 0, NULL, NULL);
            CHECK(main_db_int("SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='try me again';") == 1);

            /* Order: the second is asked about only once the first is answered, and stored after it. */
            dlpe_reset_seen(&g_dlpe);
            dlpe_script slow = { .delay_ms = 150 };
            dlpe_script_add(&g_dlpe, slow);
            CHECK(dlp_send(&a, ch, 0, "first in line", 0x81) == 0 && dlp_send(&a, ch, 0, "second in line", 0x82) == 0);
            uint64_t o1 = dlp_answer(&a, &code, NULL, 0, NULL, NULL), o2 = dlp_answer(&a, &code, NULL, 0, NULL, NULL);
            CHECK(o1 != 0 && o2 > o1);
            CHECK(dlp_heard(&b, heard, sizeof heard) == o1 && !strcmp(heard, "first in line"));
            CHECK(dlp_heard(&b, heard, sizeof heard) == o2 && !strcmp(heard, "second in line"));
            int ordered = g_dlpe.n_bodies == 2 && strstr(g_dlpe.bodies[0], "first in line") && strstr(g_dlpe.bodies[1], "second in line");
            CHECK(ordered);

            /* One check in flight per connection: its second waits for its first,
             * while another person's goes to the workers beside it. */
            g_workers_held = 1;
            CHECK(dlp_send(&a, ch, 0, "lane one", 0x84) == 0 && dlp_send(&a, ch, 0, "lane two", 0x85) == 0);
            CHECK(dlp_send(&b, ch, 0, "other lane", 0x86) == 0);
            ocd_netloop_seam_pump(own.t);
            CHECK(ocd_netloop_seam_dlp_queued(own.t) == 2);
            g_workers_held = 0;
            CHECK(dlp_answer(&a, &code, NULL, 0, NULL, NULL) != 0 && dlp_answer(&a, &code, NULL, 0, NULL, NULL) != 0);
            CHECK(dlp_answer(&b, &code, NULL, 0, NULL, NULL) != 0);
            for (int k = 0; k < 3; k++) dlp_heard(&b, heard, sizeof heard);

            /* Stopping with a message waiting: refused, nothing stored half-way. */
            g_workers_held = 1;
            CHECK(dlp_send(&a, ch, 0, "caught at the stop", 0x83) == 0);
            ocd_netloop_seam_pump(own.t);
            ocd_netloop_seam_stop(own.t);
            own.t = NULL;
            g_workers_held = 0;
            sqlite3 *db = NULL;
            int stored = -1, audited = -1;
            if (sqlite3_open_v2(tpath(own.db), &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK) {
                sqlite3_stmt *st = NULL;
                if (sqlite3_prepare_v2(db, "SELECT (SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='caught at the stop'), "
                                           "(SELECT COUNT(*) FROM audit_log WHERE family=6 AND instr(detail,'cause=stopped'));",
                                       -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) {
                    stored = sqlite3_column_int(st, 0);
                    audited = sqlite3_column_int(st, 1);
                }
                sqlite3_finalize(st);
            }
            sqlite3_close(db);
            CHECK(stored == 0 && audited == 1);
        }
        client_close(&b);
        client_close(&a);
        dlp_down(&own);
    }
}

/* Encrypted DMs: nothing the daemon can read, so sent unscanned and audited
 * (allow) or refused (refuse); the endpoint is never asked. */
static void test_dlp_e2e(void) {
    for (int refuse = 0; refuse < 2; refuse++) {
        daemon_t own;
        if (dlp_up(&own, refuse ? "itest_dlp_e2e_r.db" : "itest_dlp_e2e_a.db", "closed", refuse ? "refuse" : "allow", 1000) != 0) {
            CHECK(0); return;
        }
        client a, b;
        CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && seam_open(&b) == 0 && do_handshake(&b) == 0);
        uint64_t ua = 0, ub = 0;
        CHECK(do_auth(&a, "alice", "pw-alice", &ua) == 0 && do_auth(&b, "bob", "pw-bob", &ub) == 0);
        ocw_header hdr; ocw_rbuf p;
        CHECK(pdm_frame_send(&a, OCW_MSG_PDM_OPEN, ub, 0x11, 32) == 0);
        CHECK(read_type(&a, OCW_MSG_PDM_OPENED, &hdr, &p) == 0);
        ocw_pdm_opened op; CHECK(ocw_decode_pdm_opened(&p, &op) == OCW_OK);
        uint64_t id = op.pdm_id;
        CHECK(read_type(&b, OCW_MSG_PDM_INVITE, &hdr, &p) == 0);
        CHECK(pdm_frame_send(&b, OCW_MSG_PDM_HS, id, 0x22, 96) == 0);
        CHECK(read_type(&a, OCW_MSG_PDM_HS_FOR, &hdr, &p) == 0);
        int before = dlpe_requests(&g_dlpe);
        CHECK(pdm_say(&a, id, "oc-e2e:1:c2VhbGVk", 0x51) == 0);
        char said[256];
        uint16_t code = 0;
        if (refuse) {
            CHECK(read_error(&a, &code) == 0 && code == OCW_ERR_DLP_UNAVAILABLE);
            CHECK(main_db_int("SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='oc-e2e:1:c2VhbGVk';") == 0);
        } else {
            CHECK(pdm_heard(&b, said, sizeof said) == 0 && !strcmp(said, "oc-e2e:1:c2VhbGVk"));
        }
        CHECK(dlpe_requests(&g_dlpe) == before);
        CHECK(dlp_audits("dlp.unscanned_e2e", refuse ? 0 : 1) == 1);
        client_close(&b);
        client_close(&a);
        dlp_down(&own);
    }
}

/* An upload, checked after its bytes are in and before UPLOAD_OK: allowed, it
 * is finalized and its preview made; blocked, its bytes go and the uploader is
 * told, no preview ever begun; too large, the failure policy. */
static int dlp_upload(client *c, const char *name, const char *mime, const uint8_t *data, size_t n, uint64_t *aid,
                      uint16_t *code, char *msg, size_t cap) {
    uint8_t *fbuf = malloc(OCW_MAX_FRAME_SIZE);
    if (!fbuf) return -1;
    ocw_header hdr; ocw_rbuf p; ocw_wbuf w;
    ocw_upload_begin ub = { OCD_DEFAULT_CHANNEL, {0}, ocw_slice_str(name), ocw_slice_str(mime), n, 0, {0} };
    memset(ub.idem, (int)(n & 0xFF), OCW_IDEM_SIZE);
    ub.idem[0] = (uint8_t)name[0];
    ocw_wbuf_init(&w, fbuf, OCW_MAX_FRAME_SIZE);
    int rc = -1;
    *code = 0;
    if (ocw_encode_upload_begin(&w, OCW_PROTOCOL_VERSION, &ub) != OCW_OK || send_frame(c, fbuf, w.len) != 0) goto out;
    if (read_frame(c, &hdr, &p) != 0 || hdr.msg_type != OCW_MSG_UPLOAD_READY) goto out;
    ocw_upload_ready rd; memset(&rd, 0, sizeof rd);
    if (ocw_decode_upload_ready(&p, &rd) != OCW_OK) goto out;
    *aid = rd.attachment_id;
    size_t step = rd.chunk_size ? rd.chunk_size : 65536;
    for (size_t off = 0, seq = 0; off < n; off += step, seq++) {
        size_t len = n - off < step ? n - off : step;
        ocw_upload_chunk uc = { rd.attachment_id, (uint32_t)seq, { data + off, len } };
        ocw_wbuf_init(&w, fbuf, OCW_MAX_FRAME_SIZE);
        if (ocw_encode_upload_chunk(&w, OCW_PROTOCOL_VERSION, &uc) != OCW_OK || send_frame(c, fbuf, w.len) != 0) goto out;
        if (read_frame(c, &hdr, &p) != 0 || hdr.msg_type != OCW_MSG_UPLOAD_ACK) goto out;
    }
    ocw_upload_end ue = { rd.attachment_id };
    ocw_wbuf_init(&w, fbuf, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_upload_end(&w, OCW_PROTOCOL_VERSION, &ue) != OCW_OK || send_frame(c, fbuf, w.len) != 0) goto out;
    if (read_frame(c, &hdr, &p) != 0) goto out;
    if (hdr.msg_type == OCW_MSG_UPLOAD_OK) rc = 0;
    else if (hdr.msg_type == OCW_MSG_ERROR) {
        ocw_error er;
        if (ocw_decode_error(&p, &er) == OCW_OK) {
            *code = er.code;
            if (msg) snprintf(msg, cap, "%.*s", (int)er.message.len, (const char *)er.message.ptr);
            uint64_t ctx = 0;
            for (size_t i = 0; i < er.context.len && i < 8; i++) ctx = (ctx << 8) | er.context.ptr[i];
            rc = er.context.len == 8 && ctx == rd.attachment_id ? 1 : -1;
        }
    }
out:
    free(fbuf);
    return rc;
}

/* Whether attachment `aid`'s bytes are in the blob store. */
static int dlp_blob_there(uint64_t aid) {
    char q[200];
    snprintf(q, sizeof q, "SELECT storage_key FROM attachments WHERE id=%llu;", (unsigned long long)aid);
    sqlite3 *db = NULL;
    char key[200] = "";
    if (sqlite3_open_v2(tpath(g_d->db), &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, q, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW && sqlite3_column_text(st, 0))
            snprintf(key, sizeof key, "%s", (const char *)sqlite3_column_text(st, 0));
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    if (!key[0]) return 0;
    char path[1600];
    snprintf(path, sizeof path, "%s/%s", ocd_config_get()->blob_dir, key);
    return access(path, F_OK) == 0;
}

static void test_dlp_uploads(void) {
    daemon_t own;
    if (dlp_up(&own, "itest_dlp_files.db", "closed", "allow", 1000) != 0) { CHECK(0); return; }
    client a;
    uint64_t ua = 0;
    CHECK(seam_open(&a) == 0 && do_handshake(&a) == 0 && do_auth(&a, "alice", "pw-alice", &ua) == 0);
    uint64_t aid = 0;
    uint16_t code = 0;
    char msg[256], q[256];
    /* Allowed: finalized; the request carried its name, type, size and bytes. */
    const char *clean = "the quarterly numbers";
    CHECK(dlp_upload(&a, "q.txt", "text/plain", (const uint8_t *)clean, strlen(clean), &aid, &code, msg, sizeof msg) == 0);
    CHECK(dlp_asked("\"kind\":\"file\"") && dlp_asked("\"name\":\"q.txt\"") && dlp_asked("\"content_base64\":\"dGhlIHF1YXJ0ZXJseSBudW1iZXJz\""));
    CHECK(dlp_blob_there(aid) == 1);
    /* Blocked: told why, with the upload's id; its bytes gone. */
    const char *dirty = "employee " DLP_SSN " payroll";
    CHECK(dlp_upload(&a, "p.txt", "text/plain", (const uint8_t *)dirty, strlen(dirty), &aid, &code, msg, sizeof msg) == 1);
    CHECK(code == OCW_ERR_DLP_BLOCKED && strstr(msg, "Social Security") != NULL);
    seam_work(g_d);
    CHECK(dlp_blob_there(aid) == 0);
    CHECK(dlp_audits("dlp.block", 0) == 1);
    /* An image: its preview is made only once it is allowed. */
    size_t pn = 0;
    uint8_t *png = sample_png(640, 480, 0, &pn);
    CHECK(png != NULL);
    if (png) {
        dlpe_script blk = { .body = BLOCK_NO };
        dlpe_script_add(&g_dlpe, blk);
        CHECK(dlp_upload(&a, "x.png", "image/png", png, pn, &aid, &code, msg, sizeof msg) == 1 && code == OCW_ERR_DLP_BLOCKED);
        seam_work(g_d);
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM attachment_previews WHERE attachment_id=%llu;", (unsigned long long)aid);
        CHECK(main_db_int(q) == 0);
        CHECK(dlp_upload(&a, "y.png", "image/png", png, pn, &aid, &code, msg, sizeof msg) == 0);
        seam_work(g_d);
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM attachment_previews WHERE attachment_id=%llu;", (unsigned long long)aid);
        CHECK(main_db_int(q) > 0);
        free(png);
    }
    /* Over OPENCHIME_DLP_MAX_FILE_MB (1 MB here): the failure policy, the endpoint never asked. */
    size_t big = 1024 * 1024 + 1;
    uint8_t *bb = calloc(1, big);
    int before = dlpe_requests(&g_dlpe);
    CHECK(bb && dlp_upload(&a, "big.bin", "application/octet-stream", bb, big, &aid, &code, msg, sizeof msg) == 1);
    CHECK(code == OCW_ERR_DLP_UNAVAILABLE && dlpe_requests(&g_dlpe) == before);
    CHECK(main_db_int("SELECT COUNT(*) FROM audit_log WHERE family=6 AND instr(detail,'cause=file_too_large');") == 1);
    free(bb);
    client_close(&a);
    dlp_down(&own);
}

int run_netloop_tests(void) {
    printf("test_netloop: the loop through its seam -- sign-in, the message verticals, channels, threads, calls, "
           "presence, rate limits, the output cap, admission, the pages and HTTP routes -- on a held clock\n");

    /* Everything the suite writes -- its databases, its blobs -- goes in a
     * directory of its own, so nothing another suite, run or checkout does can
     * meet it. Attachment blobs (REQ-140): the daemon defaults to /data, which
     * isn't writable in the test sandbox. */
    if (oc_test_mkdtemp("netloop", g_dir, sizeof g_dir) != 0) {
        printf("  FAIL test_netloop: no directory of its own under $TMPDIR\n");
        return 1;
    }
    char data_dir[600];
    snprintf(data_dir, sizeof data_dir, "%s", tpath("data"));
    mkdir(data_dir, 0700);
    env_saved data_env, cap_env, hooks_env;
    env_set(&data_env, "OPENCHIME_DATA_DIR", data_dir);
    /* A small call cap, so the call test can fill one (REQ-305). */
    env_set(&cap_env, "OPENCHIME_DEV_CALL_MAX", "3");
    /* The seam's condition: the writer counts each connection's work. */
    env_set(&hooks_env, "OPENCHIME_DEV_TEST_HOOKS", "on");
    char cfgerr[128];
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);

    /* A UDP socket for the relay, so CALL_JOINED carries a real port and token
     * and the call tests can relay. */
    int audio_udp = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in ua; memset(&ua, 0, sizeof ua);
    ua.sin_family = AF_INET; ua.sin_addr.s_addr = htonl(INADDR_LOOPBACK); ua.sin_port = 0;
    CHECK(bind(audio_udp, (struct sockaddr *)&ua, sizeof ua) == 0);
    socklen_t ual = sizeof ua; getsockname(audio_udp, (struct sockaddr *)&ua, &ual);
    uint16_t audio_port = ntohs(ua.sin_port);
    ocd_netloop_set_audio(audio_udp, audio_port);   /* the relay runs on it */
    g_audio_udp = audio_udp;
    g_audio_port = audio_port;
    /* Read-aloud and voice input with stub engines (ARCH-111, ARCH-112): the
     * wire, the cache and the gate are the daemon's, and no model is needed. */
    ocd_netloop_set_tts(&STUB_TTS);
    ocd_netloop_set_stt(&STUB_STT);

    /* The clock, held: it moves only when a test moves it. */
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);

    int up = daemon_start(&g_shared, "itest_netloop.db") == 0;
    CHECK(up);
    g_d = up ? &g_shared : NULL;
    if (up) CHECK(register_accounts(g_shared.dbw, 1) == 0);

    /* Only setup gates what follows: a failure in one test is that test's,
     * and the next still runs and says what it finds. */
    if (!up || failures) printf("  FAIL test_netloop: the shared daemon did not come up; its tests are not run\n");
    else {
        test_version_reject();
        test_unexpected_msg_type();
        test_edit_delete_vertical();
        test_channels_vertical();
        test_channel_managers_vertical();
        test_bookmarks_fanout();
        test_channel_feed_vertical();
        test_threads_vertical();
        test_thread_meta_vertical();
        test_action_vertical();
        test_poll_vertical();
        test_todo_vertical();
        test_dm_vertical();
        test_block_vertical();
        test_drafts_vertical();
        test_file_folders_vertical();
        test_presence_typing();
        test_fanout_limits();
        test_presence_dnd();
        test_read_receipts();
        test_read_cursor_at_signin();
        test_adopted_address();
        test_voice_input_rate();
        test_voice_input_waiting();
        test_upload_restarted();
        test_upload_meanwhile();
        test_pdf_pages();
        test_snippet_upload_cap();
        test_webhook_vertical();
        test_hookfwd_vertical();
        test_agent_vertical();
        test_app_vertical();
        test_mcp_off();
        test_mcp_wire();
        test_api_off();
        test_api_wire();
        test_api_reads();
        test_api_writes();
        test_api_dlp();
        test_mcp_dlp();
        test_api_files();
        test_search_channels();
        test_widget_off();
        test_widget_wire();
        test_widget_channels();
        test_widget_identity();
        test_scim_off();
        test_scim_wire();
        test_oauth_wire();
        test_app_oauth_wire();
        test_app_user_tokens_wire();
        test_app_commands_wire();
        test_inws_app_wire();
        test_address_proof_route();
        test_notify_prefs_vertical();
        /* The call group: a held seat goes quickly for every one of them, and
         * the knob is put back after the group, whatever it found. */
        ocd_netloop_set_call_grace_ms(300);
        test_call_vertical();
        test_call_message();
        test_call_policy_vertical();
        test_call_from_thread();
        test_call_chat();
        test_search_conversation_scope_vertical();
        test_sync_barrier();
        test_call_history();
        test_pdm_relay();
        test_call_start_overtaken();
        test_alerts_wire();
        test_restore_wire();
        test_display_name_limits();
        test_call_state_audience();
        test_call_share();
        test_call_transcript();
        test_dlp_paths();
        test_dlp_unfurl();
        test_dlp_failures();
        test_dlp_e2e();
        test_dlp_uploads();
        test_call_share_relay();
        test_call_share_cap();
        test_call_camera();
        test_relay_traffic();
        test_call_udp_vertical();
        test_call_rejoin_grace();
        ocd_netloop_set_call_grace_ms(300);   /* rejoin_grace sets its own */
        test_call_routed();
        ocd_netloop_set_call_grace_ms(0);
        test_login_bound();
        test_send_rate_limit();
        test_send_body_limit();
        test_send_rate_unlimited();
        test_deactivate_self_wire();
        test_out_buffer_cap();
        test_admin_vertical();
        test_revoke_other_devices();
        test_device_token_wire();
        test_unauthed_closed();
        test_reset_frame();
        test_revoke_one_session();
        test_activity_counts();
        test_get_profile();
        test_collapsed_sync();
        test_move_message_live();
        test_groups_vertical();
        test_groups_unasked();
        test_http_stack();
        test_auth_begin();
        test_proxy_header();
        test_allowed_networks();
        test_voice_input_absent();
        test_web_signin();
        test_demo_signup();
        test_call_recording_demo();
        test_device_signin();
    }
    if (g_shared.t) daemon_stop(&g_shared);
    g_d = NULL;
    ocs_clock_release();

    /* The seam on its own, as the fuzzing harness stands on it. */
    test_netloop_seam();

    env_put_back(&hooks_env);
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    /* With no loop running, a release-notes worker set and taken away. */
    test_release_notes_no_loop();
    /* The tests about the workers -- read-aloud, voice input, release notes,
     * call recording, summaries, a direct connection's relying party -- and
     * the call transports, on a daemon of their own over a database of its own
     * (in g_shared's place, so a test's own daemon can stand in for it), the
     * clock held again. */
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    int up2 = daemon_start(&g_shared, "itest_workers.db") == 0;
    CHECK(up2);
    if (up2) CHECK(register_accounts(g_shared.dbw, 0) == 0);
    g_d = up2 ? &g_shared : NULL;
    if (up2) {
        test_read_aloud_vertical();
        test_read_aloud_store_window();
        test_voice_input_vertical();
        test_release_notes_wire();
        ocd_netloop_set_call_grace_ms(300);
        test_call_recording();
        test_call_transports();
        ocd_netloop_set_call_grace_ms(0);
        test_summaries();
        test_daily_recap();
        test_summary_file();
        test_direct_signin();
    }
    if (g_shared.t) daemon_stop(&g_shared);
    g_d = NULL;
    ocs_clock_release();
    test_calls_closed_at_start();
    env_put_back(&cap_env);

    ocd_netloop_set_audio(-1, 0);
    close(audio_udp);
    env_put_back(&data_env);
    oc_test_rmtree(g_dir);
    g_dir[0] = '\0';

    (void)export_wire_tests();   /* counts into failures itself */
    return failures;
}

/* The export of a video message over the wire (ARCH-135): three daemons of
 * its own, in a directory of its own; the last part of this suite. */
static int export_wire_tests(void) {
    printf("test_netloop (export): export off, on without codecs, and on -- capability, refusal by name, the copy streamed byte for byte, the cache\n");
    int before = failures;
    if (oc_test_mkdtemp("export-wire", g_dir, sizeof g_dir) != 0) {
        printf("  FAIL test_netloop (export): no directory of its own under $TMPDIR\n");
        return 1;
    }
    char data_dir[600];
    snprintf(data_dir, sizeof data_dir, "%s", tpath("data"));
    mkdir(data_dir, 0700);
    const char *old_data = getenv("OPENCHIME_DATA_DIR");
    char saved_data[600] = "";
    int had_data = old_data != NULL;
    if (old_data) snprintf(saved_data, sizeof saved_data, "%s", old_data);
    setenv("OPENCHIME_DATA_DIR", data_dir, 1);
    test_export_off();
    test_export_no_codecs();
    test_export_stub();
    test_heavy_budget_wire();
    if (had_data) setenv("OPENCHIME_DATA_DIR", saved_data, 1); else unsetenv("OPENCHIME_DATA_DIR");
    oc_test_rmtree(g_dir);
    g_dir[0] = '\0';
    return failures - before;
}
